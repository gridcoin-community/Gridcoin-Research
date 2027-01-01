// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "transactionhistorytests.h"

#include "historyfakes.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <amount.h>
#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_filter.h>
#include <interfaces/wallet_tx_record.h>
#include <qt/bitcoinunits.h>
#include <qt/csvmodelwriter.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/transactionhistory.h>
#include <qt/test/modelfakes.h>
#include <qt/transactiondesc.h>
#include <qt/transactiontablemodel.h>
#include <qt/walletmodel.h>

#include <QAbstractTableModel>
#include <QByteArray>
#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QList>
#include <QLocale>
#include <QMetaType>
#include <QModelIndex>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QTranslator>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef WIN32
#include <test/file_size_limit_guard.h>
#endif

namespace {

using namespace std::chrono_literals;

using qml_test::HashOf;
using qml_test::MakeRecord;

//! The time of a test's oldest transaction.
constexpr int64_t T0 = 1700000000;

//! The sort columns by their index on the page.
constexpr int BY_DATE = 1;
constexpr int BY_AMOUNT = 4;

//! A disconnect policy for a runner a test builds itself: it matches nothing,
//! so it notifies nothing.
QmlCallRunner::DisconnectPolicy TestPolicy()
{
    return QmlCallRunner::DisconnectPolicy{
        [](const std::string&) { return false; },
        [](const std::string&) {},
        qml_test::RecordFailure};
}

//! Posts a no-op on the serial lane and pumps until it is delivered, so every
//! serial call posted before it has been delivered too.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
}

//! Processes events until a timer of `span`, started now, has fired. PumpFor
//! goes by the clock: when the event loop stands still meanwhile, it can end
//! before a shorter timer that is overdue has fired.
bool PumpPast(std::chrono::milliseconds span)
{
    auto fired = std::make_shared<bool>(false);
    QTimer::singleShot(span, Qt::PreciseTimer, qApp, [fired] { *fired = true; });
    return qml_test::PumpUntil([fired] { return *fired; }, qml_test::WAIT_BOUND);
}

//! The adapter over the models and the store-backed source. A test fills the
//! source and the node's settings, then calls attach().
class Bench
{
public:
    explicit Bench(std::unique_ptr<qt_test::QmlFakeWallet> wallet = std::make_unique<qt_test::QmlFakeWallet>())
        : harness(std::move(wallet), &source), runner(TestPolicy())
    {
        // No case may pass because the periodic drain came at the right time.
        const auto timers = harness.wallet_model.findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly);
        for (QTimer* timer : timers) timer->stop();
    }
    ~Bench()
    {
        runner.drain();
        history.detach();
    }
    Bench(const Bench&) = delete;
    Bench& operator=(const Bench&) = delete;

    void attach(bool folder_only = false)
    {
        (void)source.drainEvents(source.pending());
        history.attach(harness.wallet_model, &harness.options, runner, folder_only);
        source.clearCalls();
    }

    //! Stores `count` transactions, the transaction i at T0 + i with an amount
    //! of (7 i mod count) + 1 coins: every amount from 1 to `count` once, if 7
    //! does not divide `count`. By date, newest first, i is at row
    //! count - 1 - i; by amount, highest first, at row
    //! count - 1 - (7 i mod count).
    bool fill(int count)
    {
        for (int i = 0; i < count; ++i) {
            if (!source.insert({MakeRecord(i, T0 + i, (i * 7 % count + 1) * COIN)})) return false;
        }
        return true;
    }

    //! Applies every queued wallet event.
    void drain()
    {
        for (int i = 0; i < 64 && source.pending() > 0; ++i) harness.wallet_model.drainEventQueue();
    }
    //! Pumps until no view change and no lookup is on its way. The adapter
    //! knows of one of each: the probe also waits for any other call on the
    //! serial lane, so that a count read afterwards is the last one.
    bool settle()
    {
        return qml_test::PumpUntil([this] { return !history.busy(); }, qml_test::WAIT_BOUND) && SerialProbe(runner) && !history.busy();
    }

    QVariant value(int row, int role) const { return history.data(history.index(row, 0), role); }
    QString address(int row) const { return value(row, TransactionHistory::AddressTextRole).toString(); }
    bool loaded(int row) const { return value(row, TransactionHistory::LoadedRole).toBool(); }
    //! The address of the current row, "" for none.
    QString current() const { return history.currentRow() < 0 ? QString() : address(history.currentRow()); }
    //! The addresses the store's view holds, in its order.
    QStringList ids()
    {
        QStringList out;
        for (const TransactionRecord& record : source.getAllRows(GRC::VIEW_DETAILED).records) {
            out << QString::fromStdString(record.address);
        }
        return out;
    }
    //! The addresses the list shows, in its order.
    QStringList shown() const
    {
        QStringList out;
        for (int row = 0; row < history.rowCount(); ++row) out << address(row);
        return out;
    }

    qml_test::StoreTxSource source;
    qml_test::ModelHarness harness;
    QmlCallRunner runner;
    TransactionHistory history{1};
};

//! The transaction `n`, stored as `count` parts of one transaction at `time`,
//! which the store takes in one step. Part i has the address "part<i>" and an
//! amount of 10 (i + 1).
std::vector<TransactionRecord> Parts(int n, int count, int64_t time)
{
    std::vector<TransactionRecord> parts;
    parts.reserve(count);
    for (int i = 0; i < count; ++i) {
        TransactionRecord record = MakeRecord(n, time, 10 * (int64_t{i} + 1));
        record.address = (QStringLiteral("part") + QString::number(i)).toStdString();
        record.idx = i;
        parts.push_back(std::move(record));
    }
    return parts;
}

QString TxId(int n)
{
    return QString::fromStdString(HashOf(n).GetHex());
}

//! A wallet whose address book has labels, for the Widgets page's formatter.
class LabelWallet : public qt_test::QmlFakeWallet
{
public:
    explicit LabelWallet(std::map<std::string, std::string> labels) : m_labels(std::move(labels)) {}
    bool getAddressLabel(const std::string& address, std::string& label_out) override
    {
        ++m_address_label_calls;
        const auto it = m_labels.find(address);
        if (it == m_labels.end()) return false;
        label_out = it->second;
        return true;
    }

private:
    const std::map<std::string, std::string> m_labels;
};

//! The rows the Widgets page gives to CSVModelWriter.
class WidgetsRows : public QAbstractTableModel
{
public:
    WidgetsRows(std::vector<TransactionRecord> rows, const TransactionTableModel& table)
        : m_rows(std::move(rows)), m_table(table) {}
    int rowCount(const QModelIndex& = QModelIndex()) const override { return static_cast<int>(m_rows.size()); }
    int columnCount(const QModelIndex& = QModelIndex()) const override { return m_table.columnCount(QModelIndex()); }
    QVariant data(const QModelIndex& index, int role) const override
    {
        return m_table.formatRole(&m_rows.at(index.row()), index.column(), role);
    }

private:
    const std::vector<TransactionRecord> m_rows;
    const TransactionTableModel& m_table;
};

QByteArray Bytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<not readable>");
}

bool Put(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

//! Every file in a folder, also a hidden one.
QStringList Files(const QString& folder)
{
    return QDir(folder).entryList(QDir::Files | QDir::Hidden | QDir::System);
}

//! The addresses in an exported file, in its order.
QStringList ExportedAddresses(const QString& path)
{
    QStringList out;
    const QStringList lines = QString::fromUtf8(Bytes(path)).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (int i = 1; i < lines.size(); ++i) out << lines.at(i).section(QStringLiteral("\",\""), 4, 4);
    return out;
}

//! Holds an export at its first header text, on the pool's thread: the file is
//! open by then and not written yet.
class HeldHeader : public QTranslator
{
public:
    mutable std::atomic<bool> entered{false};
    mutable qt_test::FakeLatch latch;

    bool isEmpty() const override { return false; }
    QString translate(const char* context, const char* source, const char*, int) const override
    {
        if (QThread::currentThread() != qApp->thread() && qstrcmp(context, "TransactionView") == 0 &&
            qstrcmp(source, "Confirmed") == 0) {
            entered = true;
            latch.wait();
        }
        return QString();
    }
};

//! Occupies every thread of the global pool until it goes out of scope or
//! release() is called.
class BusyPool
{
public:
    BusyPool()
    {
        QThreadPool* pool = QThreadPool::globalInstance();
        for (int i = pool->maxThreadCount(); i > 0; --i) {
            const std::shared_ptr<qt_test::FakeLatch> latch = m_latch;
            pool->start([latch] { latch->wait(); });
        }
    }
    ~BusyPool() { release(); }
    BusyPool(const BusyPool&) = delete;
    BusyPool& operator=(const BusyPool&) = delete;
    void release()
    {
        m_latch->open = true;
        QThreadPool::globalInstance()->waitForDone();
    }

private:
    const std::shared_ptr<qt_test::FakeLatch> m_latch{std::make_shared<qt_test::FakeLatch>()};
};

//! The dataChanged signals that start in column 0, the one QML reads.
QList<QList<QVariant>> ColumnZero(const QSignalSpy& changed)
{
    QList<QList<QVariant>> out;
    for (const QList<QVariant>& arguments : changed) {
        if (arguments.at(0).toModelIndex().column() == 0) out << arguments;
    }
    return out;
}

} // namespace

void QmlTransactionHistoryTests::historyRoles()
{
    Bench bench;
    const std::vector<TransactionRecord::Type> types{
        TransactionRecord::Other, TransactionRecord::Generated, TransactionRecord::SendToAddress,
        TransactionRecord::SendToOther, TransactionRecord::RecvWithAddress, TransactionRecord::RecvFromOther,
        TransactionRecord::SendToSelf, TransactionRecord::BeaconAdvertisement, TransactionRecord::Poll,
        TransactionRecord::Vote, TransactionRecord::Message, TransactionRecord::MRC};
    const int count = static_cast<int>(types.size());
    // The newest first, so that row i is of types[i].
    for (int i = 0; i < count; ++i) {
        TransactionRecord record = MakeRecord(i, T0 - i, COIN);
        record.type = types[i];
        if (types[i] == TransactionRecord::Generated) record.status.generated_type = GRC::MinedType::POS;
        record.label = "Label";
        QVERIFY(bench.source.insert({record}));
    }
    bench.attach();
    TransactionHistory& history = bench.history;
    QCOMPARE(history.rowCount(), count);

    QStringList names;
    for (const QByteArray& name : history.roleNames()) names << QString::fromLatin1(name);
    names.sort();
    QCOMPARE(names, (QStringList{QStringLiteral("accessibleText"), QStringLiteral("addressText"),
                                 QStringLiteral("amountText"), QStringLiteral("counted"), QStringLiteral("date"),
                                 QStringLiteral("loaded"), QStringLiteral("negative"), QStringLiteral("statusIcon"),
                                 QStringLiteral("statusText"), QStringLiteral("toolTipText"),
                                 QStringLiteral("typeIcon"), QStringLiteral("typeText")}));

    for (int row = 0; row < count; ++row) {
        for (const int role : history.roleNames().keys()) {
            QVERIFY2(bench.value(row, role).isValid(), history.roleNames().value(role).constData());
        }
        QVERIFY(bench.loaded(row));
        const QString icon = bench.value(row, TransactionHistory::TypeIconRole).toString();
        QVERIFY2(QFile::exists(QStringLiteral(":") + icon.mid(4)), qPrintable(icon));
    }
    const QStringList icons{QStringLiteral("green_red"), QStringLiteral("yellow"), QStringLiteral("red"),
                            QStringLiteral("red"),       QStringLiteral("green"),  QStringLiteral("green"),
                            QStringLiteral("green_red"), QStringLiteral("beacon"), QStringLiteral("voting"),
                            QStringLiteral("voting"),    QStringLiteral("message"), QStringLiteral("mrc")};
    for (int row = 0; row < count; ++row) {
        QCOMPARE(bench.value(row, TransactionHistory::TypeIconRole).toString(),
                 QStringLiteral("qrc:/icons/events/ic_event_%1.svg").arg(icons.at(row)));
    }
    QCOMPARE(bench.value(1, TransactionHistory::TypeTextRole).toString(), QStringLiteral("Mined - PoS"));
    // No role looked up an address-book label.
    QCOMPARE(bench.harness.wallet().m_address_label_calls.load(), 0);

    // The labelled receive with address.
    QCOMPARE(bench.address(4), QStringLiteral("Label "));
    QCOMPARE(bench.value(4, TransactionHistory::TypeTextRole).toString(), QStringLiteral("Received with"));
    QCOMPARE(bench.value(4, TransactionHistory::DateRole).toDateTime(), QDateTime::fromSecsSinceEpoch(T0 - 4));
    QCOMPARE(bench.value(4, TransactionHistory::AmountTextRole).toString(),
             BitcoinUnits::format(BitcoinUnits::BTC, COIN));
    QVERIFY(bench.value(4, TransactionHistory::CountedRole).toBool());
    QVERIFY(!bench.value(4, TransactionHistory::NegativeRole).toBool());
    QCOMPARE(bench.value(4, TransactionHistory::ToolTipTextRole).toString(),
             QStringLiteral("Confirmed (0 confirmations)\nReceived with Label addr4: Funds received."));
    QVERIFY(bench.value(4, TransactionHistory::AccessibleTextRole).toString().endsWith(QStringLiteral(", confirmed")));

    // Any other role gives nothing: Qt's own roles would ask the wallet.
    QVERIFY(!bench.value(4, Qt::DisplayRole).isValid());
    QVERIFY(!bench.value(4, Qt::ToolTipRole).isValid());

    // A spend that does not count yet: negative, and in brackets.
    TransactionRecord spend = MakeRecord(50, T0 + 1, -2 * COIN);
    spend.status.status = TransactionStatus::Unconfirmed;
    spend.status.countsForBalance = false;
    QVERIFY(bench.source.insert({spend}));
    bench.drain();
    QCOMPARE(bench.value(0, TransactionHistory::AmountTextRole).toString(),
             QStringLiteral("[") + BitcoinUnits::format(BitcoinUnits::BTC, -2 * COIN) + QStringLiteral("]"));
    QVERIFY(!bench.value(0, TransactionHistory::CountedRole).toBool());
    QVERIFY(bench.value(0, TransactionHistory::NegativeRole).toBool());
    QVERIFY(bench.value(0, TransactionHistory::AccessibleTextRole).toString().endsWith(QStringLiteral(", unconfirmed")));

    // An amount of zero is not negative.
    QVERIFY(bench.source.insert({MakeRecord(51, T0 + 2, 0)}));
    bench.drain();
    QCOMPARE(bench.address(0), QStringLiteral("addr51"));
    QVERIFY(!bench.value(0, TransactionHistory::NegativeRole).toBool());
}

void QmlTransactionHistoryTests::placeholderRows()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 1000, T0)));
    bench.attach();
    QCOMPARE(bench.history.rowCount(), 1000);
    QVERIFY(bench.loaded(0));
    QVERIFY(!bench.loaded(900));

    struct Expected {
        int role;
        QMetaType::Type type;
    };
    const std::vector<Expected> expected{
        {TransactionHistory::LoadedRole, QMetaType::Bool},
        {TransactionHistory::StatusIconRole, QMetaType::QString},
        {TransactionHistory::StatusTextRole, QMetaType::QString},
        {TransactionHistory::DateRole, QMetaType::QDateTime},
        {TransactionHistory::TypeTextRole, QMetaType::QString},
        {TransactionHistory::TypeIconRole, QMetaType::QString},
        {TransactionHistory::AddressTextRole, QMetaType::QString},
        {TransactionHistory::AmountTextRole, QMetaType::QString},
        {TransactionHistory::NegativeRole, QMetaType::Bool},
        {TransactionHistory::CountedRole, QMetaType::Bool},
        {TransactionHistory::ToolTipTextRole, QMetaType::QString},
        {TransactionHistory::AccessibleTextRole, QMetaType::QString},
    };
    QCOMPARE(static_cast<int>(expected.size()), static_cast<int>(bench.history.roleNames().size()));
    for (const Expected& entry : expected) {
        const QByteArray name = bench.history.roleNames().value(entry.role);
        const QVariant empty = bench.value(900, entry.role);
        QVERIFY2(empty.typeId() == static_cast<int>(entry.type), name.constData());
        if (entry.type == QMetaType::QString) QVERIFY2(empty.toString().isEmpty(), name.constData());
        if (entry.type == QMetaType::Bool) QVERIFY2(!empty.toBool(), name.constData());
        if (entry.type == QMetaType::QDateTime) QVERIFY2(!empty.toDateTime().isValid(), name.constData());
        // A loaded row's value has the same type.
        QVERIFY2(bench.value(0, entry.role).typeId() == static_cast<int>(entry.type), name.constData());
    }
}

void QmlTransactionHistoryTests::filterRoundTrip()
{
    Bench bench;
    const int64_t today = GUIUtil::StartOfDay(QDate::currentDate()).toSecsSinceEpoch();
    TransactionRecord first = MakeRecord(1, today + 2, 5 * COIN);
    first.address = "alphaX";
    TransactionRecord second = MakeRecord(2, T0 + 2, -3 * COIN);
    second.type = TransactionRecord::SendToAddress;
    second.address = "beta";
    second.label = "Xylo";
    TransactionRecord third = MakeRecord(3, T0 + 1, 1 * COIN);
    third.address = "gamma";
    TransactionRecord fourth = MakeRecord(4, today + 1, 0);
    fourth.type = TransactionRecord::Poll;
    fourth.address = "delta";
    for (const TransactionRecord& record : {first, second, third, fourth}) QVERIFY(bench.source.insert({record}));
    bench.attach();
    TransactionHistory& history = bench.history;

    const QString alpha = QStringLiteral("alphaX");
    const QString beta = QStringLiteral("beta");
    const QString gamma = QStringLiteral("gamma");
    const QString delta = QStringLiteral("delta");
    const QStringList everything{alpha, delta, beta, gamma};
    QCOMPARE(bench.ids(), everything);

    // The type choice of the receives with address.
    int receives = 0;
    for (int i = 1; i < history.typeChoices().size(); ++i) {
        if (TransactionHistory::typeMask(i) == GRC::TypeBit(TransactionRecord::RecvWithAddress)) receives = i;
    }
    QVERIFY(receives > 0);

    // The search matches the first one's address and the second one's label.
    history.setSearchText(QStringLiteral("x"));
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), (QStringList{alpha, beta}));
    QCOMPARE(history.rowCount(), 2);
    history.setSearchText(QString());
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), everything);

    // The minimum amount takes no notice of the sign.
    history.setMinAmountText(QStringLiteral("2"));
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), (QStringList{alpha, beta}));
    history.setMinAmountText(QString());
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), everything);

    history.setTypeIndex(receives);
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), (QStringList{alpha, gamma}));
    history.setTypeIndex(0);
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), everything);

    // Today.
    history.setDateIndex(1);
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), (QStringList{alpha, delta}));
    history.setDateIndex(0);
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), everything);

    history.setSearchText(QStringLiteral("x"));
    history.setMinAmountText(QStringLiteral("2"));
    history.setTypeIndex(receives);
    history.setDateIndex(1);
    QVERIFY(bench.settle());
    QCOMPARE(bench.ids(), QStringList{alpha});
    QCOMPARE(bench.shown(), QStringList{alpha});

    // An index out of range changes nothing.
    bench.source.clearCalls();
    QSignalSpy dates(&history, &TransactionHistory::dateIndexChanged);
    QSignalSpy chosen_types(&history, &TransactionHistory::typeIndexChanged);
    QSignalSpy sorted(&history, &TransactionHistory::sortChanged);
    history.setDateIndex(7);
    history.setDateIndex(-1);
    history.setTypeIndex(static_cast<int>(history.typeChoices().size()));
    history.setTypeIndex(-1);
    history.setSort(5, true);
    history.setSort(-1, true);
    QVERIFY(!history.busy());
    QCOMPARE(history.dateIndex(), 1);
    QCOMPARE(history.typeIndex(), receives);
    QCOMPARE(history.sortIndex(), BY_DATE);
    QVERIFY(!history.sortAscending());
    QCOMPARE(dates.count() + chosen_types.count() + sorted.count(), 0);
    QVERIFY(SerialProbe(bench.runner));
    QVERIFY(bench.source.filterCalls().empty());
    QVERIFY(bench.source.sortCalls().empty());
}

void QmlTransactionHistoryTests::datePresets()
{
    Bench bench;
    QCOMPARE(bench.history.dateChoices(),
             (QStringList{QStringLiteral("All Time"), QStringLiteral("Today"), QStringLiteral("This week"),
                          QStringLiteral("This month"), QStringLiteral("Last month"), QStringLiteral("This year"),
                          QStringLiteral("Range...")}));
    QCOMPARE(bench.history.customDateIndex(), 6);

    struct Case {
        const char* name;
        QDate today;
        QDate week;
        QDate month;
        QDate last_month;
        QDate year;
    };
    const std::vector<Case> cases{
        {"a Monday", QDate(2026, 12, 21), QDate(2026, 12, 21), QDate(2026, 12, 1), QDate(2026, 11, 1), QDate(2026, 1, 1)},
        {"a Sunday", QDate(2026, 12, 27), QDate(2026, 12, 21), QDate(2026, 12, 1), QDate(2026, 11, 1), QDate(2026, 1, 1)},
        {"1 January", QDate(2027, 1, 1), QDate(2026, 12, 28), QDate(2027, 1, 1), QDate(2026, 12, 1), QDate(2027, 1, 1)},
        {"31 March", QDate(2026, 3, 31), QDate(2026, 3, 30), QDate(2026, 3, 1), QDate(2026, 2, 1), QDate(2026, 1, 1)},
    };
    const auto start = [](const QDate& date) { return int64_t{GUIUtil::StartOfDay(date).toSecsSinceEpoch()}; };
    constexpr int64_t OPEN_END = 0xFFFFFFFF;
    for (const Case& c : cases) {
        const std::vector<std::pair<int64_t, int64_t>> expected{
            {0, OPEN_END},
            {start(c.today), OPEN_END},
            {start(c.week), OPEN_END},
            {start(c.month), OPEN_END},
            {start(c.last_month), start(c.month)},
            {start(c.year), OPEN_END},
        };
        for (int i = 0; i < static_cast<int>(expected.size()); ++i) {
            const std::pair<int64_t, int64_t> bounds = TransactionHistory::dateBounds(i, c.today);
            QVERIFY2(bounds == expected[i],
                     qPrintable(QStringLiteral("%1, choice %2: %3 to %4")
                                    .arg(QString::fromLatin1(c.name)).arg(i).arg(bounds.first).arg(bounds.second)));
        }
    }
}

void QmlTransactionHistoryTests::minAmountParses()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    // The minimum amount of the last filter the source was given; -1 for none.
    const auto last = [&bench] {
        const auto calls = bench.source.filterCalls();
        return calls.empty() ? int64_t{-1} : calls.back().spec.min_amount;
    };

    bench.history.setMinAmountText(QStringLiteral("1.5"));
    QVERIFY(bench.settle());
    QCOMPARE(last(), int64_t{150000000});
    bench.history.setMinAmountText(QStringLiteral("abc"));
    QVERIFY(bench.settle());
    QCOMPARE(last(), int64_t{0});

    // A change of the unit does not read a text again; the next edit is in the
    // new unit.
    bench.history.setMinAmountText(QStringLiteral("2"));
    QVERIFY(bench.settle());
    bench.source.clearCalls();
    bench.harness.options.setData(bench.harness.options.index(OptionsModel::DisplayUnit),
                                  static_cast<int>(BitcoinUnits::mBTC), Qt::EditRole);
    QVERIFY(!bench.history.busy());
    QVERIFY(SerialProbe(bench.runner));
    QVERIFY(bench.source.filterCalls().empty());
    bench.history.setMinAmountText(QStringLiteral("1.5"));
    QVERIFY(bench.settle());
    QCOMPARE(last(), int64_t{150000});
    // Decimals finer than this unit's smallest step do not turn the filter off:
    // the next step up is the minimum.
    bench.history.setMinAmountText(QStringLiteral("1.234561"));
    QVERIFY(bench.settle());
    QCOMPARE(last(), int64_t{123457});
    bench.history.setMinAmountText(QStringLiteral("1.23456000"));
    QVERIFY(bench.settle());
    QCOMPARE(last(), int64_t{123456});
    bench.history.setMinAmountText(QString());
    QVERIFY(bench.settle());
    QCOMPARE(last(), int64_t{0});
}

void QmlTransactionHistoryTests::typeListMatchesWidgets()
{
    Bench bench;
    const QStringList names{
        QStringLiteral("All Types"), QStringLiteral("Other"), QStringLiteral("Mined"),
        QStringLiteral("Sent to Address"), QStringLiteral("Received with Address"),
        QStringLiteral("Received from Other"), QStringLiteral("Self"), QStringLiteral("Beacon Advertisements"),
        QStringLiteral("Polls"), QStringLiteral("Votes"), QStringLiteral("Messages"), QStringLiteral("MRCs")};
    QCOMPARE(static_cast<int>(bench.history.typeChoices().size()),
             1 + static_cast<int>(std::size(TransactionRecord::TYPES)));
    QCOMPARE(bench.history.typeChoices(), names);

    QCOMPARE(TransactionHistory::typeMask(0), GRC::ALL_TYPES);
    int index = 1;
    for (const auto& type : TransactionRecord::TYPES) {
        QCOMPARE(TransactionHistory::typeMask(index), GRC::TypeBit(type));
        ++index;
    }

    // Each choice, the last one too, reaches the store.
    QVERIFY(bench.fill(1));
    bench.attach();
    for (int i = 1; i < names.size(); ++i) {
        bench.history.setTypeIndex(i);
        QCOMPARE(bench.history.typeIndex(), i);
        QVERIFY(bench.settle());
        const auto calls = bench.source.filterCalls();
        QCOMPARE(static_cast<int>(calls.size()), i);
        QCOMPARE(calls.back().spec.type_mask, TransactionHistory::typeMask(i));
    }
}

void QmlTransactionHistoryTests::viewChangesOffGuiThreadAndCoalesce()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    const std::thread::id gui_thread = std::this_thread::get_id();

    qt_test::FakeLatch latch;
    qml_test::ScopeExit unlatch([&latch] { latch.open = true; });
    std::atomic<int> entered{0};
    bench.source.before_setViewFilter = [&] {
        // A call on the GUI thread is a failure below, not a wait.
        if (++entered == 1 && std::this_thread::get_id() != gui_thread) latch.wait();
    };

    bench.history.setSearchText(QStringLiteral("a"));
    QVERIFY(qml_test::PumpUntil([&] { return entered == 1; }, qml_test::WAIT_BOUND));
    for (const char* text : {"ad", "add", "addr", "addr1"}) bench.history.setSearchText(QString::fromLatin1(text));
    QVERIFY(bench.history.busy());
    latch.open = true;
    QVERIFY(bench.settle());

    const auto calls = bench.source.filterCalls();
    QCOMPARE(static_cast<int>(calls.size()), 2);
    QCOMPARE(calls.at(0).spec.address_substr, std::string("a"));
    QCOMPARE(calls.at(1).spec.address_substr, std::string("addr1"));
    for (const auto& call : calls) QVERIFY(call.thread != gui_thread);
    QVERIFY(bench.source.sortCalls().empty());
    QCOMPARE(bench.shown(), QStringList{QStringLiteral("addr1")});
}

void QmlTransactionHistoryTests::sortKeepsCurrentRow()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);

    // 6 has the amount 3, the third lowest of ten.
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), 7);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    QCOMPARE(show.count(), 1);
    QCOMPARE(show.at(0).at(0).toInt(), 7);
    QCOMPARE(bench.shown(), bench.ids());

    const auto sorts = bench.source.sortCalls();
    QCOMPARE(static_cast<int>(sorts.size()), 1);
    QCOMPARE(sorts.at(0).column, static_cast<int>(GRC::TXCOL_AMOUNT));
    QCOMPARE(sorts.at(0).order, static_cast<int>(GRC::TXSORT_DESC));
    QVERIFY(bench.source.filterCalls().empty());

    // Neither the sort nor the search for the row runs on the GUI thread.
    const auto keys = bench.source.keyCalls();
    QCOMPARE(static_cast<int>(keys.size()), 1);
    QVERIFY(sorts.at(0).thread != std::this_thread::get_id());
    QVERIFY(keys.at(0).thread != std::this_thread::get_id());
}

void QmlTransactionHistoryTests::insertDuringLookup()
{
    for (const bool before : {false, true}) {
        Bench bench;
        QVERIFY(bench.fill(10));
        bench.attach();
        bench.history.setCurrentRow(3);
        QSignalSpy show(&bench.history, &TransactionHistory::showRow);

        // One transaction above every other by amount, once: after the store
        // has given the row, so that the answer is old when it arrives, or
        // before, so that the answer is newer than the rows.
        std::atomic<int> calls{0};
        const auto insert_once = [&] {
            if (++calls == 1) bench.source.insert({MakeRecord(100, T0 + 100, 1000 * COIN)});
        };
        if (before) {
            bench.source.before_rowForKey = insert_once;
        } else {
            bench.source.after_rowForKey = insert_once;
        }

        bench.history.setSort(BY_AMOUNT, false);
        QVERIFY(bench.settle());
        QCOMPARE(bench.current(), QStringLiteral("addr6"));
        QCOMPARE(bench.history.currentRow(), 8);
        QCOMPARE(show.count(), 1);
        QCOMPARE(show.at(0).at(0).toInt(), 8);
        QCOMPARE(static_cast<int>(bench.source.keyCalls().size()), before ? 1 : 2);
    }
}

void QmlTransactionHistoryTests::lookupGivesUp()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    bench.history.setCurrentRow(3);
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);

    // Every answer is old when it arrives; ten times at most.
    std::atomic<int> inserted{0};
    bench.source.after_rowForKey = [&] {
        if (inserted >= 10) return;
        const int n = 100 + ++inserted;
        bench.source.insert({MakeRecord(n, T0 + n, (1000 + n) * COIN)});
    };
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(static_cast<int>(bench.source.keyCalls().size()), 3);
    QCOMPARE(show.count(), 0);
    QCOMPARE(bench.history.currentRow(), -1);
    QVERIFY(!bench.history.busy());
}

void QmlTransactionHistoryTests::lookupFindsNothing()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);

    std::atomic<int> calls{0};
    bench.source.before_rowForKey = [&] {
        if (++calls == 1) bench.source.remove(HashOf(6));
    };
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), -1);
    QCOMPARE(show.count(), 0);
    QCOMPARE(static_cast<int>(bench.source.keyCalls().size()), 1);
}

void QmlTransactionHistoryTests::twoQuickSorts()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();

    // The first sort of each run is held once the store has made it.
    qt_test::FakeLatch first_latch;
    qt_test::FakeLatch second_latch;
    qml_test::ScopeExit unlatch([&] {
        first_latch.open = true;
        second_latch.open = true;
    });
    std::atomic<int> sorts{0};
    bench.source.after_setViewSort = [&] {
        const int n = ++sorts;
        if (n == 1) first_latch.wait();
        if (n == 3) second_latch.wait();
    };

    // The second sort is asked for before the first one's rows arrive.
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(qml_test::PumpUntil([&] { return sorts == 1; }, qml_test::WAIT_BOUND));
    bench.history.setSort(BY_DATE, true);
    bench.drain();
    QCOMPARE(bench.history.currentRow(), -1);
    first_latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), 6);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));

    // The second sort is asked for after them, when no row is current. The
    // first visible row is then another transaction.
    bench.history.reportVisibleRows(0, 5);
    bench.history.setCurrentRow(2);
    QCOMPARE(bench.current(), QStringLiteral("addr2"));
    bench.history.setSort(BY_AMOUNT, true);
    QVERIFY(qml_test::PumpUntil([&] { return sorts == 3; }, qml_test::WAIT_BOUND));
    bench.drain();
    QCOMPARE(bench.history.currentRow(), -1);
    QCOMPARE(bench.address(0), QStringLiteral("addr0"));
    bench.history.setSort(BY_AMOUNT, false);
    second_latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr2"));
    // 2 has the amount 5.
    QCOMPARE(bench.history.currentRow(), 5);
}

void QmlTransactionHistoryTests::sortWithoutSelection()
{
    Bench bench;
    QVERIFY(bench.fill(100));
    bench.attach();
    bench.history.reportVisibleRows(40, 60);
    QCOMPARE(bench.address(40), QStringLiteral("addr59"));
    QCOMPARE(bench.history.currentRow(), -1);

    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr59"));
    // 59 has the amount 14.
    QCOMPARE(bench.history.currentRow(), 86);
}

void QmlTransactionHistoryTests::filterGoesToTop()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    bench.history.reportVisibleRows(0, 5);
    bench.history.setCurrentRow(3);

    // Every address matches.
    bench.history.setSearchText(QStringLiteral("addr"));
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.rowCount(), 10);
    QCOMPARE(bench.history.currentRow(), -1);
    QVERIFY(bench.source.keyCalls().empty());
}

void QmlTransactionHistoryTests::focusTransaction()
{
    Bench bench;
    // The parts' amounts are 10, 20, ... 59990; 5,000 of them are above 9995.
    QVERIFY(bench.source.insert(Parts(1, 5999, T0)));
    TransactionRecord target = MakeRecord(2, T0 + 1, 9995);
    target.address = "target";
    QVERIFY(bench.source.insert({target}));
    bench.attach();
    QCOMPARE(bench.history.rowCount(), 6000);
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);

    bench.history.setSort(BY_AMOUNT, false);
    bench.history.focusTransaction(TxId(2));
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), 5000);
    QVERIFY(bench.loaded(5000));
    QCOMPARE(bench.current(), QStringLiteral("target"));
    QCOMPARE(show.count(), 1);
    // The delayed read a sort arms must not put the top rows in its place.
    QVERIFY(PumpPast(300ms));
    QCOMPARE(bench.history.currentRow(), 5000);
    QVERIFY(bench.loaded(5000));

    // A transaction the filter hides changes nothing.
    bench.history.setSearchText(QStringLiteral("part"));
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.rowCount(), 5999);
    bench.history.setCurrentRow(2);
    show.clear();
    bench.source.clearCalls();
    QSignalSpy moved(&bench.history, &TransactionHistory::currentRowChanged);
    bench.history.focusTransaction(TxId(2));
    QVERIFY(bench.settle());
    QCOMPARE(static_cast<int>(bench.source.keyCalls().size()), 1);
    QCOMPARE(bench.history.currentRow(), 2);
    QCOMPARE(moved.count() + show.count(), 0);

    // Not a transaction id: nothing is asked.
    bench.source.clearCalls();
    QString not_hex = TxId(2);
    not_hex[10] = QLatin1Char('g');
    for (const QString& text : {QString(), QStringLiteral("12ab"), TxId(2).mid(1), not_hex}) {
        bench.history.focusTransaction(text);
        QVERIFY2(!bench.history.busy(), qPrintable(text));
    }
    QVERIFY(SerialProbe(bench.runner));
    QVERIFY(bench.source.keyCalls().empty());
}

void QmlTransactionHistoryTests::viewportNeverReadsAll()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 10000, T0)));
    bench.attach();
    QCOMPARE(bench.history.rowCount(), 10000);

    for (int i = 0; i < 40; ++i) {
        const int first = i * 255;
        bench.history.reportVisibleRows(first, first + 24);
        QVERIFY2(qml_test::PumpUntil([&] { return bench.loaded(first) && bench.loaded(first + 24); }, qml_test::WAIT_BOUND),
                 qPrintable(QStringLiteral("row %1 was not read").arg(first)));
    }
    QCOMPARE(bench.source.m_all_rows_calls.load(), 0);
    const auto calls = bench.source.rowsCalls();
    QVERIFY(!calls.empty());
    for (const auto& call : calls) {
        QVERIFY2(call.count >= 1 && call.count <= 4096, qPrintable(QString::number(call.count)));
    }
}

void QmlTransactionHistoryTests::statusIconsAndText()
{
    Bench bench;
    // Conflicted and not accepted transactions are listed only with it.
    bench.harness.node.setSetting("showorphans", "1");

    struct Case {
        TransactionStatus::Status status;
        int64_t depth;
        int matures_in;
        QString icon;
    };
    const QString alert = QStringLiteral("generic/ic_alert.svg");
    const auto level = [](int n) { return QStringLiteral("transactionlevels/ic_tran_lv%1.svg").arg(n); };
    const std::vector<Case> cases{
        {TransactionStatus::OpenUntilDate, 0, 0, level(1)},
        {TransactionStatus::OpenUntilBlock, 0, 0, level(1)},
        {TransactionStatus::Offline, 0, 0, level(1)},
        {TransactionStatus::Unconfirmed, 0, 0, level(1)},
        {TransactionStatus::MaturesWarning, 0, 0, level(1)},
        {TransactionStatus::Confirmed, 10, 0, level(6)},
        {TransactionStatus::Conflicted, 0, 0, alert},
        {TransactionStatus::NotAccepted, 0, 0, alert},
        {TransactionStatus::Confirming, 1, 0, level(2)},
        {TransactionStatus::Confirming, 2, 0, level(3)},
        {TransactionStatus::Confirming, 3, 0, level(4)},
        {TransactionStatus::Confirming, 4, 0, level(5)},
        {TransactionStatus::Confirming, 5, 0, level(5)},
        {TransactionStatus::Confirming, 6, 0, level(5)},
        {TransactionStatus::Confirming, 7, 0, level(5)},
        {TransactionStatus::Confirming, 8, 0, level(5)},
        {TransactionStatus::Confirming, 9, 0, level(5)},
        {TransactionStatus::Immature, 10, 100, level(2)},
        {TransactionStatus::Immature, 55, 55, level(4)},
        {TransactionStatus::Immature, 109, 1, level(5)},
        // Nothing is known about its maturity.
        {TransactionStatus::Immature, 0, 0, level(2)},
    };
    const int count = static_cast<int>(cases.size());
    // The newest first, so that row i is cases[i].
    for (int i = 0; i < count; ++i) {
        TransactionRecord record = MakeRecord(i, T0 - i, COIN);
        record.status.status = cases[i].status;
        record.status.depth = cases[i].depth;
        record.status.matures_in = cases[i].matures_in;
        QVERIFY(bench.source.insert({record}));
    }
    bench.attach();
    QCOMPARE(bench.history.rowCount(), count);
    for (int row = 0; row < count; ++row) {
        const QString icon = bench.value(row, TransactionHistory::StatusIconRole).toString();
        const QString text = bench.value(row, TransactionHistory::StatusTextRole).toString();
        QCOMPARE(icon, QStringLiteral("qrc:/icons/") + cases[row].icon);
        QVERIFY2(QFile::exists(QStringLiteral(":") + icon.mid(4)), qPrintable(icon));
        QVERIFY2(!text.isEmpty() && !text.contains(QStringLiteral("<br>")) && !text.endsWith(QLatin1Char('\n')),
                 qPrintable(text));
    }
    QCOMPARE(bench.value(10, TransactionHistory::StatusTextRole).toString(),
             QStringLiteral("Confirming (3 of 10 recommended confirmations)"));
    QCOMPARE(bench.value(4, TransactionHistory::StatusTextRole).toString(),
             QStringLiteral("This block was not received by any other nodes\n and will probably not be accepted!"));

    // A new tip alone moves a confirming transaction's icon, and the store's
    // change of its status then makes it confirmed.
    TransactionRecord record = MakeRecord(200, T0 + 1, COIN);
    record.status.status = TransactionStatus::Confirming;
    record.status.depth = 1;
    record.status.cur_num_blocks = 100;
    QVERIFY(bench.source.insert({record}));
    bench.drain();
    QCOMPARE(bench.value(0, TransactionHistory::StatusIconRole).toString(), QStringLiteral("qrc:/icons/") + level(2));
    QVERIFY(bench.source.pushTip(102));
    bench.drain();
    QCOMPARE(bench.value(0, TransactionHistory::StatusIconRole).toString(), QStringLiteral("qrc:/icons/") + level(4));
    record.status.status = TransactionStatus::Confirmed;
    record.status.depth = 10;
    record.status.cur_num_blocks = 109;
    QVERIFY(bench.source.update({record}));
    QVERIFY(bench.source.pushTip(109));
    bench.drain();
    QCOMPARE(bench.value(0, TransactionHistory::StatusIconRole).toString(), QStringLiteral("qrc:/icons/") + level(6));
}

void QmlTransactionHistoryTests::widgetsTextsUnchanged()
{
    Bench bench;
    TransactionRecord record = MakeRecord(1, T0, COIN);
    record.label = "Snapshot";
    record.status.status = TransactionStatus::Confirming;
    record.status.depth = 3;
    const TransactionTableModel& format = *bench.harness.wallet_model.getTransactionTableModel();
    std::atomic<int>& calls = bench.harness.wallet().m_address_label_calls;
    // The text of one role, "<calls> <text>", with the number of address-book
    // calls it made.
    const auto read = [&](int column, int role) {
        const int before = calls;
        const QString text = format.formatRole(&record, column, role).toString();
        return QStringLiteral("%1 %2").arg(calls - before).arg(text);
    };
    const QString date = GUIUtil::dateTimeStr(qint64{T0});
    const QString amount = BitcoinUnits::format(BitcoinUnits::BTC, COIN);

    // The Widgets texts ask the address book, which has no label here.
    QCOMPARE(read(TransactionTableModel::ToAddress, Qt::DisplayRole), QStringLiteral("1 addr1"));
    QCOMPARE(read(TransactionTableModel::Status, Qt::ToolTipRole),
             QStringLiteral("1 Confirming (3 of 10 recommended confirmations)<br>\nReceived with addr1: "
                            "Funds received."));
    QCOMPARE(read(TransactionTableModel::Status, Qt::AccessibleTextRole),
             QStringLiteral("1 %1, Received with addr1, amount %2, confirmed").arg(date, amount));
    QCOMPARE(read(TransactionTableModel::ToAddress, Qt::AccessibleTextRole), QStringLiteral("1 Address: addr1"));

    // Their twins take the record's label and ask nothing.
    QCOMPARE(read(TransactionTableModel::Status, TransactionTableModel::RecordToolTipRole),
             QStringLiteral("0 Confirming (3 of 10 recommended confirmations)\nReceived with Snapshot addr1: "
                            "Funds received."));
    QCOMPARE(read(TransactionTableModel::Status, TransactionTableModel::RecordSummaryRole),
             QStringLiteral("0 %1, Received with Snapshot addr1, amount %2, confirmed").arg(date, amount));
}

void QmlTransactionHistoryTests::tipMovesConfirmations()
{
    Bench bench;
    TransactionRecord record = MakeRecord(1, T0, COIN);
    record.status.status = TransactionStatus::Confirming;
    record.status.depth = 3;
    record.status.cur_num_blocks = 100;
    QVERIFY(bench.source.insert({record}));
    bench.attach();
    QCOMPARE(bench.value(0, TransactionHistory::StatusTextRole).toString(),
             QStringLiteral("Confirming (3 of 10 recommended confirmations)"));
    bench.drain();

    QSignalSpy changed(&bench.history, &QAbstractItemModel::dataChanged);
    QSignalSpy inserted(&bench.history, &QAbstractItemModel::rowsInserted);
    QSignalSpy removed(&bench.history, &QAbstractItemModel::rowsRemoved);
    QSignalSpy reset(&bench.history, &QAbstractItemModel::modelReset);
    QVERIFY(bench.source.pushTip(102));
    bench.drain();
    QCOMPARE(bench.value(0, TransactionHistory::StatusTextRole).toString(),
             QStringLiteral("Confirming (5 of 10 recommended confirmations)"));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.at(0).at(0).toModelIndex(), bench.history.index(0, 0));
    QCOMPARE(inserted.count() + removed.count() + reset.count(), 0);
}

void QmlTransactionHistoryTests::unitAndAddressOptionFollow()
{
    Bench bench;
    TransactionRecord labelled = MakeRecord(1, T0 + 1, COIN);
    labelled.label = "Alice";
    QVERIFY(bench.source.insert({labelled}));
    QVERIFY(bench.source.insert({MakeRecord(2, T0, COIN)}));
    bench.attach();
    OptionsModel& options = bench.harness.options;
    const QModelIndex first = bench.history.index(0, 0);
    const QModelIndex last = bench.history.index(1, 0);
    QSignalSpy changed(&bench.history, &QAbstractItemModel::dataChanged);

    options.setData(options.index(OptionsModel::DisplayUnit), static_cast<int>(BitcoinUnits::mBTC), Qt::EditRole);
    QList<QList<QVariant>> signals_seen = ColumnZero(changed);
    QCOMPARE(static_cast<int>(signals_seen.size()), 1);
    QCOMPARE(signals_seen.at(0).at(0).toModelIndex(), first);
    QCOMPARE(signals_seen.at(0).at(1).toModelIndex(), last);
    QCOMPARE(signals_seen.at(0).at(2).value<QList<int>>(),
             (QList<int>{TransactionHistory::AmountTextRole, TransactionHistory::AccessibleTextRole}));
    QCOMPARE(bench.value(0, TransactionHistory::AmountTextRole).toString(),
             BitcoinUnits::format(BitcoinUnits::mBTC, COIN));

    QCOMPARE(bench.address(0), QStringLiteral("Alice "));
    changed.clear();
    options.setData(options.index(OptionsModel::DisplayAddresses), true, Qt::EditRole);
    signals_seen = ColumnZero(changed);
    QCOMPARE(static_cast<int>(signals_seen.size()), 1);
    QCOMPARE(signals_seen.at(0).at(0).toModelIndex(), first);
    QCOMPARE(signals_seen.at(0).at(1).toModelIndex(), last);
    QCOMPARE(signals_seen.at(0).at(2).value<QList<int>>(), QList<int>{TransactionHistory::AddressTextRole});
    QCOMPARE(bench.address(0), QStringLiteral("Alice addr1"));

    // Another option's row emits nothing.
    changed.clear();
    options.setData(options.index(OptionsModel::CoinControlFeatures), true, Qt::EditRole);
    QCOMPARE(changed.count(), 0);
}

void QmlTransactionHistoryTests::showOrphans()
{
    for (const bool shown : {true, false}) {
        Bench bench;
        if (shown) bench.harness.node.setSetting("showorphans", "1");
        QVERIFY(bench.fill(1));
        TransactionRecord orphan = MakeRecord(5, T0 + 5, COIN);
        orphan.type = TransactionRecord::Generated;
        orphan.status.status = TransactionStatus::NotAccepted;
        orphan.status.countsForBalance = false;
        QVERIFY(bench.source.insert({orphan}));
        bench.attach();
        const int expected = shown ? 2 : 1;
        QCOMPARE(bench.history.rowCount(), expected);

        // Every address matches.
        bench.history.setSearchText(QStringLiteral("addr"));
        QVERIFY(bench.settle());
        QCOMPARE(bench.history.rowCount(), expected);
    }
}

void QmlTransactionHistoryTests::insertKeepsSelection()
{
    Bench bench;
    QVERIFY(bench.fill(5));
    bench.attach();
    bench.history.setCurrentRow(2);
    QCOMPARE(bench.current(), QStringLiteral("addr2"));
    QSignalSpy moved(&bench.history, &TransactionHistory::currentRowChanged);

    QVERIFY(bench.source.insert({MakeRecord(50, T0 + 50, COIN)}));
    bench.drain();
    QCOMPARE(bench.address(0), QStringLiteral("addr50"));
    QCOMPARE(bench.current(), QStringLiteral("addr2"));
    QCOMPARE(bench.history.currentRow(), 3);
    QCOMPARE(moved.count(), 1);
}

void QmlTransactionHistoryTests::detachDropsDeliveries()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    TransactionHistory& history = bench.history;

    qt_test::FakeLatch filter_latch;
    qt_test::FakeLatch lookup_latch;
    qml_test::ScopeExit unlatch([&] {
        filter_latch.open = true;
        lookup_latch.open = true;
    });
    std::atomic<int> filters{0};
    std::atomic<int> lookups{0};
    bench.source.before_setViewFilter = [&] {
        if (++filters == 1) filter_latch.wait();
    };
    bench.source.after_rowForKey = [&] {
        if (++lookups == 1) lookup_latch.wait();
    };

    // A filter still on its way at the detach.
    history.setCurrentRow(3);
    history.setSearchText(QStringLiteral("addr1"));
    QVERIFY(qml_test::PumpUntil([&] { return filters == 1; }, qml_test::WAIT_BOUND));
    history.detach();
    QCOMPARE(bench.source.m_unregistered_detailed.load(), 1);
    QVERIFY(!history.busy());
    QCOMPARE(history.rowCount(), 0);
    QSignalSpy moved(&history, &TransactionHistory::currentRowChanged);
    QSignalSpy sorted(&history, &TransactionHistory::sortChanged);
    QSignalSpy show(&history, &TransactionHistory::showRow);
    QSignalSpy reset(&history, &QAbstractItemModel::modelReset);
    filter_latch.open = true;
    QVERIFY(SerialProbe(bench.runner));
    QCOMPARE(moved.count() + sorted.count() + show.count() + reset.count(), 0);
    QVERIFY(!history.busy());

    // Detached, every call is safe and asks for nothing.
    bench.source.clearCalls();
    history.setSort(BY_AMOUNT, false);
    history.setSearchText(QStringLiteral("x"));
    history.setMinAmountText(QStringLiteral("1"));
    history.setDateIndex(1);
    history.setTypeIndex(1);
    history.focusTransaction(TxId(6));
    history.reportVisibleRows(0, 5);
    history.setCurrentRow(0);
    QVERIFY(!history.busy());
    QVERIFY(SerialProbe(bench.runner));
    QVERIFY(bench.source.filterCalls().empty());
    QVERIFY(bench.source.sortCalls().empty());
    QVERIFY(bench.source.keyCalls().empty());
    QVERIFY(bench.source.rowsCalls().empty());
    QCOMPARE(bench.source.m_all_rows_calls.load(), 0);

    // A new attach starts from the defaults.
    bench.attach();
    QCOMPARE(history.searchText(), QString());
    QCOMPARE(history.minAmountText(), QString());
    QCOMPARE(history.dateIndex(), 0);
    QCOMPARE(history.typeIndex(), 0);
    QCOMPARE(history.sortIndex(), BY_DATE);
    QVERIFY(!history.sortAscending());
    QCOMPARE(history.currentRow(), -1);
    QCOMPARE(history.rowCount(), 10);

    // A lookup still on its way at the detach, whose answer is a row of the
    // sort of that time. The next attach's own lookup is the only one heard.
    history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    bench.source.clearCalls();
    show.clear();
    history.focusTransaction(TxId(6));
    QVERIFY(qml_test::PumpUntil([&] { return lookups == 1; }, qml_test::WAIT_BOUND));
    history.detach();
    QCOMPARE(bench.source.m_unregistered_detailed.load(), 2);
    history.attach(bench.harness.wallet_model, &bench.harness.options, bench.runner, false);
    history.focusTransaction(TxId(6));
    lookup_latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(static_cast<int>(bench.source.keyCalls().size()), 2);
    QCOMPARE(show.count(), 1);
    QCOMPARE(history.currentRow(), 3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
}

void QmlTransactionHistoryTests::lateDeliveryAfterReattach()
{
    // A filter or a sort that the store made before the detach, whose delivery
    // comes after the next attach, while a filter of that attach is on its way.
    for (const bool sort : {false, true}) {
        Bench bench;
        QVERIFY(bench.fill(10));
        bench.attach();
        TransactionHistory& history = bench.history;
        const std::thread::id gui_thread = std::this_thread::get_id();

        qt_test::FakeLatch old_latch;
        qt_test::FakeLatch new_latch;
        std::atomic<int> changes{0};
        // Also ends the held call before what it uses goes.
        qml_test::ScopeExit unlatch([&] {
            old_latch.open = true;
            new_latch.open = true;
            bench.runner.drain();
        });
        const auto hold = [&] {
            // A call on the GUI thread is a failure below, not a wait.
            if (std::this_thread::get_id() == gui_thread) return;
            const int n = ++changes;
            if (n == 1) old_latch.wait();
            if (n == 2) new_latch.wait();
        };
        bench.source.after_setViewFilter = hold;
        bench.source.after_setViewSort = hold;

        if (sort) {
            history.setSort(BY_AMOUNT, false);
        } else {
            history.setSearchText(QStringLiteral("addr1"));
        }
        QVERIFY(qml_test::PumpUntil([&] { return changes == 1; }, qml_test::WAIT_BOUND));
        history.detach();
        bench.attach();
        QCOMPARE(history.rowCount(), 10);
        history.setSearchText(QStringLiteral("addr2"));
        QVERIFY(history.busy());

        // The serial thread posts the old delivery before it starts the new
        // call, so it is in the queue once the new call is held.
        old_latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return changes == 2; }, qml_test::WAIT_BOUND));
        QCoreApplication::sendPostedEvents(nullptr, 0);

        // The new call is still on its way: edits wait for it and are sent once.
        QVERIFY(history.busy());
        history.setSearchText(QStringLiteral("addr3"));
        history.setSearchText(QStringLiteral("addr4"));
        new_latch.open = true;
        QVERIFY(bench.settle());
        const auto calls = bench.source.filterCalls();
        QCOMPARE(static_cast<int>(calls.size()), 2);
        QCOMPARE(calls.at(0).spec.address_substr, std::string("addr2"));
        QCOMPARE(calls.at(1).spec.address_substr, std::string("addr4"));
        QCOMPARE(bench.shown(), QStringList{QStringLiteral("addr4")});
        QCOMPARE(history.sortIndex(), BY_DATE);
    }
}

void QmlTransactionHistoryTests::closedRunnerRefusesPosts()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    bench.runner.close();

    bench.history.setSearchText(QStringLiteral("addr1"));
    QVERIFY(!bench.history.busy());
    bench.history.setCurrentRow(1);
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(!bench.history.busy());
    bench.history.focusTransaction(TxId(1));
    QVERIFY(!bench.history.busy());
    QCOMPARE(bench.history.rowCount(), 3);
}

void QmlTransactionHistoryTests::foreignResetStartsAtTop()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    bench.history.reportVisibleRows(0, 5);
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.history.currentRow(), 3);

    // The store rebuilds the view, as it does after a rescan: the same rows,
    // and a reset the page did not ask for.
    bench.source.registerView(GRC::VIEW_DETAILED, GRC::FilterSpec{}, GRC::TXCOL_DATE, GRC::TXSORT_DESC);
    bench.drain();
    QCOMPARE(bench.history.currentRow(), -1);
    QVERIFY(bench.settle());
    QVERIFY(bench.source.keyCalls().empty());
}

void QmlTransactionHistoryTests::dateFilterEdges()
{
    Bench bench;
    const QDate today = QDate::currentDate();
    const QDate month(today.year(), today.month(), 1);
    const int64_t from = GUIUtil::StartOfDay(month.addMonths(-1)).toSecsSinceEpoch();
    const int64_t to = GUIUtil::StartOfDay(month).toSecsSinceEpoch();
    // Just before last month, its first and its last second, and this month.
    QVERIFY(bench.source.insert({MakeRecord(1, from - 1, COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(2, from, COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(3, to - 1, COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(4, to + 1, COIN)}));
    bench.attach();
    QCOMPARE(bench.history.rowCount(), 4);

    // Last month has an end; the choice after it has none.
    bench.history.setDateIndex(4);
    QVERIFY(bench.settle());
    QCOMPARE(bench.shown(), (QStringList{QStringLiteral("addr3"), QStringLiteral("addr2")}));
    bench.history.setDateIndex(3);
    QVERIFY(bench.settle());
    QCOMPARE(bench.shown(), QStringList{QStringLiteral("addr4")});
    bench.history.setDateIndex(0);
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.rowCount(), 4);
}

void QmlTransactionHistoryTests::repeatedValueChangesNothing()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    TransactionHistory& history = bench.history;
    QSignalSpy searched(&history, &TransactionHistory::searchTextChanged);
    QSignalSpy amount(&history, &TransactionHistory::minAmountTextChanged);
    QSignalSpy type(&history, &TransactionHistory::typeIndexChanged);
    QSignalSpy sorted(&history, &TransactionHistory::sortChanged);

    // Every row passes. The second time, as when the page is made again and its
    // fields report what they were given, nothing is sent and the current row
    // stays.
    int receives = 0;
    for (int i = 1; i < history.typeChoices().size(); ++i) {
        if (TransactionHistory::typeMask(i) == GRC::TypeBit(TransactionRecord::RecvWithAddress)) receives = i;
    }
    const auto set_all = [&] {
        history.setSearchText(QStringLiteral("addr"));
        history.setMinAmountText(QStringLiteral("1"));
        history.setTypeIndex(receives);
        history.setSort(BY_AMOUNT, true);
    };
    set_all();
    QVERIFY(bench.settle());
    QCOMPARE(history.rowCount(), 10);
    QCOMPARE(searched.count(), 1);
    QCOMPARE(amount.count(), 1);
    QCOMPARE(type.count(), 1);
    QCOMPARE(sorted.count(), 1);

    history.setCurrentRow(3);
    bench.source.clearCalls();
    set_all();
    QVERIFY(!history.busy());
    QVERIFY(SerialProbe(bench.runner));
    QVERIFY(bench.source.filterCalls().empty());
    QVERIFY(bench.source.sortCalls().empty());
    QVERIFY(bench.source.keyCalls().empty());
    QCOMPARE(history.currentRow(), 3);
    QCOMPARE(searched.count() + amount.count() + type.count() + sorted.count(), 4);
}

void QmlTransactionHistoryTests::currentRowChoices()
{
    Bench bench;
    QVERIFY(bench.fill(5));
    bench.attach();
    QSignalSpy moved(&bench.history, &TransactionHistory::currentRowChanged);
    bench.history.setCurrentRow(3);
    QCOMPARE(moved.count(), 1);

    // A row that does not exist changes nothing.
    for (const int row : {5, -2}) {
        bench.history.setCurrentRow(row);
        QCOMPARE(bench.history.currentRow(), 3);
    }
    QCOMPARE(moved.count(), 1);
    bench.history.setCurrentRow(-1);
    QCOMPARE(bench.history.currentRow(), -1);
    QCOMPARE(moved.count(), 2);
}

void QmlTransactionHistoryTests::removeKeepsSelection()
{
    Bench bench;
    QVERIFY(bench.fill(5));
    bench.attach();
    bench.history.setCurrentRow(2);
    QCOMPARE(bench.current(), QStringLiteral("addr2"));
    QSignalSpy moved(&bench.history, &TransactionHistory::currentRowChanged);

    // A transaction above the current one goes, then the current one itself.
    QVERIFY(bench.source.remove(HashOf(4)));
    bench.drain();
    QCOMPARE(bench.history.rowCount(), 4);
    QCOMPARE(bench.history.currentRow(), 1);
    QCOMPARE(bench.current(), QStringLiteral("addr2"));
    QCOMPARE(moved.count(), 1);
    QVERIFY(bench.source.remove(HashOf(2)));
    bench.drain();
    QCOMPARE(bench.history.rowCount(), 3);
    QCOMPARE(bench.history.currentRow(), -1);
    QCOMPARE(moved.count(), 2);
}

void QmlTransactionHistoryTests::sortKeepsThePart()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 6, T0)));
    bench.attach();
    const QString chosen = QStringLiteral("part3");
    const int row = static_cast<int>(bench.shown().indexOf(chosen));
    QVERIFY(row >= 0);
    bench.history.setCurrentRow(row);

    // The parts have one transaction id; the highest amount is the last part's.
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(bench.address(0), QStringLiteral("part5"));
    QCOMPARE(bench.current(), chosen);
    QCOMPARE(bench.history.currentRow(), 2);
}

void QmlTransactionHistoryTests::choiceDuringLookup()
{
    // The search for a row that a sort or focusTransaction() started.
    for (const bool focus : {false, true}) {
        Bench bench;
        QVERIFY(bench.fill(10));
        bench.attach();
        QSignalSpy show(&bench.history, &TransactionHistory::showRow);
        qt_test::FakeLatch latch;
        std::atomic<int> lookups{0};
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            bench.runner.drain();
        });
        bench.source.before_rowForKey = [&] {
            ++lookups;
            latch.wait();
        };

        if (focus) {
            bench.history.focusTransaction(TxId(6));
        } else {
            bench.history.setCurrentRow(3);
            bench.history.setSort(BY_AMOUNT, false);
        }
        QVERIFY(qml_test::PumpUntil([&] { return lookups == 1; }, qml_test::WAIT_BOUND));

        // The user takes another row before the answer.
        bench.history.setCurrentRow(5);
        const QString chosen = bench.current();
        QVERIFY(chosen != QStringLiteral("addr6"));
        latch.open = true;
        QVERIFY(bench.settle());
        QCOMPARE(bench.current(), chosen);
        QCOMPARE(show.count(), 0);
    }
}

void QmlTransactionHistoryTests::filterDuringLookup()
{
    for (const bool focus : {false, true}) {
        Bench bench;
        QVERIFY(bench.fill(10));
        bench.attach();
        QSignalSpy show(&bench.history, &TransactionHistory::showRow);
        qt_test::FakeLatch latch;
        std::atomic<int> lookups{0};
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            bench.runner.drain();
        });
        bench.source.before_rowForKey = [&] {
            ++lookups;
            latch.wait();
        };

        if (focus) {
            bench.history.focusTransaction(TxId(6));
        } else {
            bench.history.setCurrentRow(3);
            bench.history.setSort(BY_AMOUNT, false);
        }
        QVERIFY(qml_test::PumpUntil([&] { return lookups == 1; }, qml_test::WAIT_BOUND));

        // Every address matches, so the transaction is still there; the list
        // starts at the top all the same.
        bench.history.setSearchText(QStringLiteral("addr"));
        latch.open = true;
        QVERIFY(bench.settle());
        QCOMPARE(bench.history.rowCount(), 10);
        QCOMPARE(bench.history.currentRow(), -1);
        QCOMPARE(show.count(), 0);
    }
}

void QmlTransactionHistoryTests::focusDuringLookup()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);
    qt_test::FakeLatch latch;
    std::atomic<int> lookups{0};
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        bench.runner.drain();
    });
    bench.source.before_rowForKey = [&] {
        if (++lookups == 1) latch.wait();
    };

    // Asked for while the search for the row that a sort keeps is on its way:
    // that answer is another transaction's.
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(qml_test::PumpUntil([&] { return lookups == 1; }, qml_test::WAIT_BOUND));
    bench.history.focusTransaction(TxId(1));
    latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr1"));
    QCOMPARE(show.count(), 1);
}

void QmlTransactionHistoryTests::sortDuringLookup()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);
    qt_test::FakeLatch lookup_latch;
    qt_test::FakeLatch sort_latch;
    std::atomic<int> lookups{0};
    std::atomic<int> sorts{0};
    qml_test::ScopeExit unlatch([&] {
        lookup_latch.open = true;
        sort_latch.open = true;
        bench.runner.drain();
    });
    bench.source.before_rowForKey = [&] {
        if (++lookups == 1) lookup_latch.wait();
    };
    bench.source.before_setViewSort = [&] {
        if (++sorts == 2) sort_latch.wait();
    };

    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(qml_test::PumpUntil([&] { return lookups == 1; }, qml_test::WAIT_BOUND));

    // The first sort's row is found when a second sort is already on its way:
    // that answer is dropped, and the second sort still keeps the transaction.
    // The serial thread posts the answer before it starts the second sort.
    bench.history.setSort(BY_DATE, true);
    lookup_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return sorts == 2; }, qml_test::WAIT_BOUND));
    QCoreApplication::sendPostedEvents(nullptr, 0);
    QCOMPARE(show.count(), 0);
    sort_latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    QCOMPARE(bench.history.currentRow(), 6);
    QCOMPARE(show.count(), 1);
}

void QmlTransactionHistoryTests::focusGoesBeforeSort()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);

    // Asked for while a sort that keeps another row is on its way.
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    bench.history.setSort(BY_AMOUNT, false);
    bench.history.focusTransaction(TxId(1));
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr1"));
    QCOMPARE(show.count(), 1);

    // One that the wallet does not have leaves the row to the sort.
    bench.history.setSort(BY_DATE, true);
    bench.history.focusTransaction(TxId(999));
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr1"));
    QCOMPARE(bench.history.currentRow(), 1);
    QCOMPARE(show.count(), 2);
}

void QmlTransactionHistoryTests::focusTakesTheFirstPart()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 6, T0)));
    bench.attach();
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());

    // The first one the list shows, not the part with the lowest number.
    bench.history.focusTransaction(TxId(1));
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), 0);
    QCOMPARE(bench.current(), QStringLiteral("part5"));
}

void QmlTransactionHistoryTests::filterAndSortTogether()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    qt_test::FakeLatch latch;
    std::atomic<int> filters{0};
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        bench.runner.drain();
    });
    bench.source.before_setViewFilter = [&] {
        if (++filters == 1) latch.wait();
    };

    // Both change while an earlier filter is on its way, and go out together.
    bench.history.setSearchText(QStringLiteral("addr"));
    QVERIFY(qml_test::PumpUntil([&] { return filters == 1; }, qml_test::WAIT_BOUND));
    bench.history.setSort(BY_AMOUNT, false);
    bench.history.setMinAmountText(QStringLiteral("5"));
    latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(static_cast<int>(bench.source.filterCalls().size()), 2);
    QCOMPARE(static_cast<int>(bench.source.sortCalls().size()), 1);
    // The amounts 10, 9, 8, 7, 6 and 5: the smallest one asked for is in.
    QCOMPARE(bench.shown(), (QStringList{QStringLiteral("addr7"), QStringLiteral("addr4"), QStringLiteral("addr1"),
                                         QStringLiteral("addr8"), QStringLiteral("addr5"), QStringLiteral("addr2")}));
}

void QmlTransactionHistoryTests::rowsArriveWhileEditsWait()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    qt_test::FakeLatch first_latch;
    qt_test::FakeLatch second_latch;
    std::atomic<int> filters{0};
    qml_test::ScopeExit unlatch([&] {
        first_latch.open = true;
        second_latch.open = true;
        bench.runner.drain();
    });
    bench.source.before_setViewFilter = [&] {
        const int n = ++filters;
        if (n == 1) first_latch.wait();
        if (n == 2) second_latch.wait();
    };

    bench.history.setSearchText(QStringLiteral("addr1"));
    QVERIFY(qml_test::PumpUntil([&] { return filters == 1; }, qml_test::WAIT_BOUND));
    bench.history.setSearchText(QStringLiteral("addr2"));
    first_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return filters == 2; }, qml_test::WAIT_BOUND));
    // The first filter's rows are shown while the second is still on its way.
    QVERIFY(qml_test::PumpUntil([&] { return bench.shown() == QStringList{QStringLiteral("addr1")}; }, qml_test::WAIT_BOUND));
    second_latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.shown(), QStringList{QStringLiteral("addr2")});
}

void QmlTransactionHistoryTests::reattachForgetsTheFilters()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    bench.history.setMinAmountText(QStringLiteral("3"));
    bench.history.setTypeIndex(1);
    bench.history.setDateIndex(1);
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.rowCount(), 0);
    bench.history.detach();
    bench.attach();
    QCOMPARE(bench.history.rowCount(), 10);

    // The first edit after it sends no choice of the earlier attach.
    bench.history.setSearchText(QStringLiteral("addr"));
    QVERIFY(bench.settle());
    const auto calls = bench.source.filterCalls();
    QCOMPARE(static_cast<int>(calls.size()), 1);
    QCOMPARE(calls.back().spec.min_amount, int64_t{0});
    QCOMPARE(calls.back().spec.type_mask, GRC::ALL_TYPES);
    QCOMPARE(calls.back().spec.date_from, int64_t{0});
    QCOMPARE(bench.history.rowCount(), 10);
}

void QmlTransactionHistoryTests::reattachFollowsOptionsOnce()
{
    Bench bench;
    QVERIFY(bench.fill(2));
    bench.attach();
    bench.history.detach();
    bench.attach();
    QSignalSpy changed(&bench.history, &QAbstractItemModel::dataChanged);
    OptionsModel& options = bench.harness.options;
    options.setData(options.index(OptionsModel::DisplayUnit), static_cast<int>(BitcoinUnits::mBTC), Qt::EditRole);
    QCOMPARE(static_cast<int>(ColumnZero(changed).size()), 1);
}

void QmlTransactionHistoryTests::sortKeepsTheRowScrolledAway()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 1000, T0)));
    bench.attach();
    bench.history.setCurrentRow(3);
    const QString chosen = bench.current();
    QVERIFY(!chosen.isEmpty());

    // The list scrolls until the current row is no longer among the read ones.
    bench.history.reportVisibleRows(800, 824);
    QVERIFY(qml_test::PumpUntil([&] { return bench.loaded(800) && !bench.loaded(3); }, qml_test::WAIT_BOUND));
    QCOMPARE(bench.history.currentRow(), 3);

    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), chosen);
}

void QmlTransactionHistoryTests::sortForgetsTheRowChosenBefore()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 1000, T0)));
    bench.attach();
    bench.history.setCurrentRow(3);
    const QString before = bench.current();
    QVERIFY(!before.isEmpty());
    bench.history.reportVisibleRows(800, 824);
    QVERIFY(qml_test::PumpUntil([&] { return bench.loaded(800) && !bench.loaded(3); }, qml_test::WAIT_BOUND));

    // The next choice is a row that is not read yet, so the sort does not know
    // its transaction. It must not take the one chosen before, nor the first
    // visible one, which nobody chose.
    QVERIFY(!bench.loaded(500));
    bench.history.setCurrentRow(500);
    QCOMPARE(bench.history.currentRow(), 500);
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), -1);
}

void QmlTransactionHistoryTests::sortKeepsARowReadLater()
{
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 1000, T0)));
    bench.attach();
    QVERIFY(!bench.loaded(500));
    bench.history.setCurrentRow(500);

    // The row is read after the choice, then scrolled out of the rows held.
    bench.history.reportVisibleRows(495, 519);
    QVERIFY(qml_test::PumpUntil([&] { return bench.loaded(500); }, qml_test::WAIT_BOUND));
    const QString chosen = bench.current();
    QVERIFY(!chosen.isEmpty());
    bench.history.reportVisibleRows(0, 24);
    QVERIFY(qml_test::PumpUntil([&] { return bench.loaded(0) && !bench.loaded(500); }, qml_test::WAIT_BOUND));

    bench.history.setSort(BY_AMOUNT, true);
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), chosen);
}

void QmlTransactionHistoryTests::choiceOfTheCurrentRowEndsASearch()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();
    qt_test::FakeLatch latch;
    std::atomic<int> lookups{0};
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        bench.runner.drain();
    });
    bench.source.before_rowForKey = [&] {
        ++lookups;
        latch.wait();
    };
    bench.history.setCurrentRow(5);
    const QString chosen = bench.current();
    QCOMPARE(chosen, QStringLiteral("addr4"));
    QSignalSpy show(&bench.history, &TransactionHistory::showRow);
    bench.history.focusTransaction(TxId(6));
    QVERIFY(qml_test::PumpUntil([&] { return lookups == 1; }, qml_test::WAIT_BOUND));

    // The user takes the current row again before the answer.
    bench.history.setCurrentRow(5);
    latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), chosen);
    QCOMPARE(show.count(), 0);
}

void QmlTransactionHistoryTests::choicesDuringEveryChange()
{
    // Every choice, from every state of the current row, during each kind of
    // change: on its way, or already made in the store with its Reset applied.
    enum Start { ReadRow, UnreadRow, OldChoice, NoRow, STARTS };
    enum Change { Nothing, FilterAsked, FilterMade, SortAsked, SortMade, Search, CHANGES };
    enum Choice { ChooseNone, ChooseSame, ChooseRead, ChooseUnread, CHOICES };
    constexpr int cases = int{STARTS} * int{CHANGES} * int{CHOICES};
    for (int i = 0; i < cases; ++i) {
        const int choice = i % int{CHOICES};
        const int change = i / int{CHOICES} % int{CHANGES};
        const int start = i / int{CHOICES} / int{CHANGES};
        const QByteArray name = QStringLiteral("start %1, change %2, choice %3").arg(start).arg(change).arg(choice).toUtf8();
        const bool reset = change == FilterMade || change == SortMade;

        Bench bench;
        QVERIFY(bench.source.insert(Parts(1, 1000, T0)));
        QVERIFY(bench.source.insert({MakeRecord(2, T0 + 2, COIN)}));
        bench.attach();
        TransactionHistory& history = bench.history;
        if (start == ReadRow) {
            history.setCurrentRow(5);
        } else if (start == UnreadRow) {
            QVERIFY(!bench.loaded(500));
            history.setCurrentRow(500);
        } else if (start == OldChoice) {
            // The current row's transaction goes and comes back.
            history.setCurrentRow(0);
            QCOMPARE(bench.current(), QStringLiteral("addr2"));
            QVERIFY(bench.source.remove(HashOf(2)));
            QVERIFY(bench.source.insert({MakeRecord(2, T0 + 2, COIN)}));
            bench.drain();
            QCOMPARE(history.currentRow(), -1);
        }

        qt_test::FakeLatch latch;
        std::atomic<int> held{0};
        std::atomic<int> lookups{0};
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            bench.runner.drain();
        });
        // Never on this thread, which opens the latch.
        const auto hold = [&, gui = std::this_thread::get_id()] {
            if (++held == 1 && std::this_thread::get_id() != gui) latch.wait();
        };
        if (change == FilterAsked) bench.source.before_setViewFilter = hold;
        if (change == FilterMade) bench.source.after_setViewFilter = hold;
        if (change == SortAsked) bench.source.before_setViewSort = hold;
        if (change == SortMade) bench.source.after_setViewSort = hold;
        if (change == Search) {
            // Two misses: a transaction comes in on top after each answer.
            bench.source.before_rowForKey = [&] {
                if (++lookups == 3) hold();
            };
            bench.source.after_rowForKey = [&] {
                const int n = lookups;
                if (n < 3) bench.source.insert({MakeRecord(100 + n, T0 + 100 + n, COIN)});
            };
        }
        // Every address has an "a".
        if (change == FilterAsked || change == FilterMade) history.setSearchText(QStringLiteral("a"));
        if (change == SortAsked || change == SortMade) history.setSort(BY_AMOUNT, false);
        if (change == Search) history.focusTransaction(TxId(2));
        if (change != Nothing) {
            QVERIFY2(qml_test::PumpUntil([&] { return held == 1; }, qml_test::WAIT_BOUND), name.constData());
        }
        if (reset) {
            bench.drain();
            QCOMPARE(history.currentRow(), -1);
        }

        int row = -1;
        if (choice == ChooseSame) row = history.currentRow();
        if (choice == ChooseRead) {
            row = 7;
            QVERIFY2(qml_test::PumpUntil([&] { return bench.loaded(row); }, qml_test::WAIT_BOUND), name.constData());
        }
        if (choice == ChooseUnread) {
            row = 600;
            QVERIFY2(!bench.loaded(row), name.constData());
        }
        const QString chosen = row < 0 ? QString() : bench.address(row);
        history.setCurrentRow(row);
        QCOMPARE(history.currentRow(), row);
        latch.open = true;
        QVERIFY2(bench.settle(), name.constData());

        // The Reset that comes after the choice gives other rows: the choice is
        // found again if its row was read. Without one nothing moves it.
        if (change == FilterAsked || change == SortAsked) {
            QVERIFY2((history.currentRow() < 0) == chosen.isEmpty(), name.constData());
        } else {
            QVERIFY2(history.currentRow() == row, name.constData());
        }
        QVERIFY2(bench.current() == chosen, qPrintable(QString::fromUtf8(name) + QStringLiteral(": ") + bench.current()));

        // A sort afterwards keeps the choice, and no earlier one.
        history.setSort(BY_AMOUNT, true);
        QVERIFY2(bench.settle(), name.constData());
        QVERIFY2((history.currentRow() < 0) == chosen.isEmpty(), name.constData());
        QVERIFY2(bench.current() == chosen, qPrintable(QString::fromUtf8(name) + QStringLiteral(", then a sort: ") + bench.current()));
    }
}

void QmlTransactionHistoryTests::eachSearchHasItsOwnTries()
{
    // A search has missed twice when another one takes its place: that of a
    // second sort, or that of a row chosen while a filter is on its way.
    for (const bool choice : {false, true}) {
        Bench bench;
        QVERIFY(bench.fill(10));
        bench.attach();
        qt_test::FakeLatch latch;
        std::atomic<int> lookups{0};
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            bench.runner.drain();
        });
        bench.source.before_rowForKey = [&] {
            if (++lookups == 3) latch.wait();
        };
        // Four answers are old when they arrive: a transaction comes in on top.
        bench.source.after_rowForKey = [&] {
            const int n = lookups;
            if (n != 3 && n < 6) bench.source.insert({MakeRecord(100 + n, T0 + 100 + n, (1000 + n) * COIN)});
        };
        bench.history.setCurrentRow(3);
        bench.history.setSort(BY_AMOUNT, false);
        QVERIFY(qml_test::PumpUntil([&] { return lookups == 3; }, qml_test::WAIT_BOUND));

        QString wanted = QStringLiteral("addr6");
        if (choice) {
            bench.history.setSearchText(QStringLiteral("addr"));
            bench.history.setCurrentRow(4);
            wanted = bench.current();
            QVERIFY(!wanted.isEmpty());
        } else {
            bench.history.setSort(BY_DATE, false);
        }
        latch.open = true;
        QVERIFY(bench.settle());
        // It misses twice itself and finds its row with its third try.
        QCOMPARE(lookups.load(), 6);
        QCOMPARE(bench.current(), wanted);
    }
}

void QmlTransactionHistoryTests::choiceDuringASortIsKept()
{
    Bench bench;
    QVERIFY(bench.fill(10));
    bench.attach();

    qt_test::FakeLatch latch;
    std::atomic<int> sorts{0};
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        bench.runner.drain();
    });
    bench.source.before_setViewSort = [&] {
        ++sorts;
        latch.wait();
    };

    // A row is chosen before the sorted rows arrive.
    bench.history.setCurrentRow(1);
    bench.history.setSort(BY_AMOUNT, false);
    QVERIFY(qml_test::PumpUntil([&] { return sorts == 1; }, qml_test::WAIT_BOUND));
    bench.history.setCurrentRow(3);
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
    latch.open = true;
    QVERIFY(bench.settle());
    QCOMPARE(bench.current(), QStringLiteral("addr6"));
}

void QmlTransactionHistoryTests::dateChosenAgainIsReadAgain()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();

    // "Today" chosen on another day is another range, so a choice is read again
    // also when it is the present one, as on the Widgets page.
    bench.history.setDateIndex(1);
    QVERIFY(bench.settle());
    bench.source.clearCalls();
    QSignalSpy changed(&bench.history, &TransactionHistory::dateIndexChanged);
    bench.history.setDateIndex(1);
    QVERIFY(bench.settle());
    QCOMPARE(static_cast<int>(bench.source.filterCalls().size()), 1);
    QCOMPARE(changed.count(), 0);
}

void QmlTransactionHistoryTests::customRange()
{
    Bench bench;
    const QDate first(2026, 3, 10);
    const QDate last(2026, 3, 12);
    const auto start = [](const QDate& day) { return int64_t{GUIUtil::StartOfDay(day).toSecsSinceEpoch()}; };
    QVERIFY(bench.source.insert({MakeRecord(1, start(first) - 1, COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(2, start(first), COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(3, start(last), COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(4, start(last.addDays(1)) - 1, COIN)}));
    QVERIFY(bench.source.insert({MakeRecord(5, start(last.addDays(1)) + 1, COIN)}));
    bench.attach();
    TransactionHistory& history = bench.history;

    // It starts with the last week.
    QCOMPARE(history.rangeTo(), QDate::currentDate().toString(Qt::ISODate));
    QCOMPARE(history.rangeFrom(), QDate::currentDate().addDays(-7).toString(Qt::ISODate));

    // Both days are included.
    QSignalSpy chosen(&history, &TransactionHistory::dateIndexChanged);
    QSignalSpy range(&history, &TransactionHistory::rangeChanged);
    QVERIFY(history.setDateRange(QStringLiteral("2026-03-10"), QStringLiteral("2026-03-12")));
    QVERIFY(bench.settle());
    QCOMPARE(bench.shown(), (QStringList{QStringLiteral("addr4"), QStringLiteral("addr3"), QStringLiteral("addr2")}));
    QCOMPARE(history.dateIndex(), history.customDateIndex());
    QCOMPARE(chosen.count(), 1);
    QCOMPARE(range.count(), 1);
    QVERIFY2(history.rangeText().contains(QLocale().toString(first, QLocale::ShortFormat)), qPrintable(history.rangeText()));
    QVERIFY2(history.rangeText().endsWith(QLocale().toString(last, QLocale::ShortFormat)), qPrintable(history.rangeText()));

    // One day is a range.
    QVERIFY(history.setDateRange(QStringLiteral("2026-03-12"), QStringLiteral("2026-03-12")));
    QVERIFY(bench.settle());
    QCOMPARE(bench.shown(), (QStringList{QStringLiteral("addr4"), QStringLiteral("addr3")}));

    // An end before the start and a text that is no day change nothing.
    bench.source.clearCalls();
    QVERIFY(!history.setDateRange(QStringLiteral("2026-03-12"), QStringLiteral("2026-03-11")));
    QVERIFY(!history.setDateRange(QStringLiteral("2026-02-30"), QStringLiteral("2026-03-11")));
    QVERIFY(!history.setDateRange(QString(), QStringLiteral("2026-03-11")));
    QVERIFY(!history.setDateRange(QStringLiteral("2026-03-10 x"), QStringLiteral("2026-03-11")));
    QVERIFY(!history.setDateRange(QStringLiteral("2026-03-10"), QStringLiteral("tomorrow")));
    QVERIFY(bench.settle());
    QVERIFY(bench.source.filterCalls().empty());
    QCOMPARE(history.rangeFrom(), QStringLiteral("2026-03-12"));

    // The choice shows the range set last.
    history.setDateIndex(0);
    QVERIFY(bench.settle());
    QCOMPARE(history.rowCount(), 5);
    history.setDateIndex(history.customDateIndex());
    QVERIFY(bench.settle());
    QCOMPARE(history.dateIndex(), history.customDateIndex());
    QCOMPARE(history.rowCount(), 2);
}

void QmlTransactionHistoryTests::copyTexts()
{
    Bench bench;
    std::vector<TransactionRecord> parts = Parts(1, 1000, T0);
    for (TransactionRecord& part : parts) part.label = "label of " + part.address;
    QVERIFY(bench.source.insert(parts));
    bench.attach();
    TransactionHistory& history = bench.history;
    QCOMPARE(history.currentTxId(), QString());
    QCOMPARE(history.currentAmount(), QString());

    history.setCurrentRow(3);
    const TransactionRecord chosen = bench.source.getAllRows(GRC::VIEW_DETAILED).records.at(3);
    const QString address = QString::fromStdString(chosen.address);
    const auto shows_chosen = [&](int unit) {
        return history.currentAddress() == address && history.currentLabel() == QStringLiteral("label of ") + address &&
               history.currentAmount() == BitcoinUnits::format(unit, chosen.credit) && history.currentTxId() == TxId(1);
    };
    QVERIFY(shows_chosen(BitcoinUnits::BTC));

    // Also once the row is no longer among those held.
    history.reportVisibleRows(800, 824);
    QVERIFY(qml_test::PumpUntil([&] { return bench.loaded(800) && !bench.loaded(3); }, qml_test::WAIT_BOUND));
    QVERIFY(shows_chosen(BitcoinUnits::BTC));

    // The amount follows the display unit.
    QSignalSpy changed(&history, &TransactionHistory::currentTextsChanged);
    bench.harness.options.setData(bench.harness.options.index(OptionsModel::DisplayUnit),
                                  static_cast<int>(BitcoinUnits::mBTC), Qt::EditRole);
    QVERIFY(shows_chosen(BitcoinUnits::mBTC));
    QCOMPARE(changed.count(), 1);

    // A row that is not held yet has no texts until it is read.
    history.setCurrentRow(3);
    history.setCurrentRow(500);
    QVERIFY(!bench.loaded(500));
    QCOMPARE(history.currentTxId(), QString());
    QCOMPARE(history.currentAddress(), QString());
    history.reportVisibleRows(495, 519);
    QVERIFY(qml_test::PumpUntil([&] { return bench.loaded(500); }, qml_test::WAIT_BOUND));
    QCOMPARE(history.currentTxId(), TxId(1));
    QVERIFY(history.currentAddress() != address);

    // The transaction leaves the list.
    QVERIFY(bench.source.remove(HashOf(1)));
    bench.drain();
    QCOMPARE(history.currentRow(), -1);
    QCOMPARE(history.currentTxId(), QString());
    QCOMPARE(history.currentAddress(), QString());
}

void QmlTransactionHistoryTests::exportMatchesWidgets()
{
    const std::vector<std::string> labels{"plain", "with \"quotes\"", "a, comma", "two\nlines", "\xc3\xa9\xe2\x82\xac", ""};
    std::map<std::string, std::string> book;
    std::vector<TransactionRecord> records;
    int n = 0;
    for (const std::string& label : labels) {
        TransactionRecord record = MakeRecord(n, T0 + n, (n - 2) * COIN + 12345);
        record.label = label;
        if (!label.empty()) book[record.address] = label;
        if (n % 2 == 1) {
            record.status.status = TransactionStatus::Unconfirmed;
            record.status.countsForBalance = false;
        }
        records.push_back(record);
        ++n;
    }
    for (int mined = GRC::MinedType::UNKNOWN; mined <= GRC::MinedType::MRC_SEND; ++mined) {
        TransactionRecord record = MakeRecord(n, T0 + n, 123456 * COIN);
        record.type = TransactionRecord::Generated;
        record.status.generated_type = static_cast<GRC::MinedType>(mined);
        records.push_back(record);
        ++n;
    }
    Bench bench(std::make_unique<LabelWallet>(book));
    for (const TransactionRecord& record : records) QVERIFY(bench.source.insert({record}));
    bench.harness.options.setData(bench.harness.options.index(OptionsModel::DisplayUnit),
                                  static_cast<int>(BitcoinUnits::mBTC), Qt::EditRole);
    bench.attach();
    QTemporaryDir folder;
    QVERIFY(folder.isValid());

    // As TransactionView::exportClicked.
    const QString reference = folder.filePath(QStringLiteral("widgets.csv"));
    const WidgetsRows rows(bench.source.getAllRows(GRC::VIEW_DETAILED).records,
                           *bench.harness.wallet_model.getTransactionTableModel());
    CSVModelWriter writer(reference);
    writer.setModel(&rows);
    const auto title = [](const char* text) { return QCoreApplication::translate("TransactionView", text); };
    writer.addColumn(title("Confirmed"), 0, TransactionTableModel::ConfirmedRole);
    writer.addColumn(title("Date"), 0, TransactionTableModel::DateRole);
    writer.addColumn(title("Type"), TransactionTableModel::Type, Qt::EditRole);
    writer.addColumn(title("Label"), 0, TransactionTableModel::LabelRole);
    writer.addColumn(title("Address"), 0, TransactionTableModel::AddressRole);
    writer.addColumn(title("Amount"), 0, TransactionTableModel::FormattedAmountRole);
    writer.addColumn(title("ID"), 0, TransactionTableModel::TxIDRole);
    QVERIFY(writer.write());
    const QByteArray expected = Bytes(reference);
    QVERIFY(expected.contains("\"with \"\"quotes\"\"\""));
    QVERIFY(expected.contains("\xc3\xa9\xe2\x82\xac"));

    const QString path = folder.filePath(QStringLiteral("quick.csv"));
    QSignalSpy finished(&bench.history, &TransactionHistory::exportFinished);
    QSignalSpy failed(&bench.history, &TransactionHistory::exportFailed);
    const int label_calls = bench.harness.wallet().m_address_label_calls;
    QCOMPARE(bench.history.exportCsv(path, false), TransactionHistory::ExportStarted);
    QVERIFY(bench.history.exporting());
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(!bench.history.exporting());
    QVERIFY(finished.at(0).at(0).toBool());
    QCOMPARE(failed.count(), 0);
    QCOMPARE(Bytes(path), expected);
    // It asked the wallet for no label.
    QCOMPARE(bench.harness.wallet().m_address_label_calls.load(), label_calls);
}

void QmlTransactionHistoryTests::exportHasTheFiltersOfTheCall()
{
    Bench bench;
    QVERIFY(bench.fill(30));
    bench.attach();
    TransactionHistory& history = bench.history;
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    QSignalSpy finished(&history, &TransactionHistory::exportFinished);

    // The first filter is still on its way when the second one, the sort and
    // the export are asked for.
    qt_test::FakeLatch latch;
    qml_test::ScopeExit unlatch([&latch] { latch.open = true; });
    std::atomic<int> entered{0};
    bench.source.before_setViewFilter = [&] {
        if (++entered == 1) latch.wait();
    };
    history.setSearchText(QStringLiteral("addr1"));
    QVERIFY(qml_test::PumpUntil([&] { return entered == 1; }, qml_test::WAIT_BOUND));
    history.setSearchText(QStringLiteral("addr2"));
    history.setSort(BY_DATE, true);
    QCOMPARE(history.exportCsv(path, false), TransactionHistory::ExportStarted);
    // A change after the call is not in the file.
    history.setSearchText(QStringLiteral("addr3"));
    // One export at a time.
    QCOMPARE(history.exportCsv(path, true), TransactionHistory::ExportUnavailable);
    QCOMPARE(bench.source.m_all_rows_calls.load(), 0);
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QStringList expected{QStringLiteral("addr2")};
    for (int i = 20; i < 30; ++i) expected << QStringLiteral("addr%1").arg(i);
    QCOMPARE(ExportedAddresses(path), expected);

    // The list then shows the last filter.
    QVERIFY(bench.settle());
    QCOMPARE(bench.shown(), QStringList{QStringLiteral("addr3")});
}

void QmlTransactionHistoryTests::exportToMissingFolder()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("missing/out.csv"));
    QSignalSpy finished(&bench.history, &TransactionHistory::exportFinished);
    QSignalSpy failed(&bench.history, &TransactionHistory::exportFailed);
    QCOMPARE(bench.history.exportCsv(path, false), TransactionHistory::ExportStarted);
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(!finished.at(0).at(0).toBool());
    QCOMPARE(failed.count(), 1);
    QCOMPARE(failed.at(0).at(0).toString(), QStringLiteral("Error exporting"));
    QCOMPARE(failed.at(0).at(1).toString(), QStringLiteral("Could not write to file %1.").arg(QDir::toNativeSeparators(path)));
    QVERIFY(!bench.history.exporting());
}

void QmlTransactionHistoryTests::exportFailureKeepsOldFile()
{
#ifdef WIN32
    QSKIP("the file size limit is POSIX only");
#else
    Bench bench;
    QVERIFY(bench.source.insert(Parts(1, 1000, T0)));
    bench.attach();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    const QByteArray old("an older export");
    QVERIFY(Put(path, old));
    QSignalSpy finished(&bench.history, &TransactionHistory::exportFinished);
    QSignalSpy failed(&bench.history, &TransactionHistory::exportFailed);
    bool ended = false;
    {
        // As on a full disk.
        grc_test::FileSizeLimitGuard limit(4096);
        if (bench.history.exportCsv(path, true) == TransactionHistory::ExportStarted) {
            ended = qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND);
        }
    }
    QVERIFY(ended);
    QVERIFY(!finished.at(0).at(0).toBool());
    QCOMPARE(failed.count(), 1);
    QCOMPARE(Bytes(path), old);
    QCOMPARE(Files(folder.path()), QStringList{QStringLiteral("out.csv")});
#endif
}

void QmlTransactionHistoryTests::exportAsksBeforeReplacing()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    TransactionHistory& history = bench.history;
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    const QByteArray old("an older export");
    QVERIFY(Put(path, old));
    QSignalSpy finished(&history, &TransactionHistory::exportFinished);

    QCOMPARE(history.exportCsv(path, false), TransactionHistory::ExportExists);
    // Also when the suffix that the name gets makes it an existing one.
    QCOMPARE(history.exportCsv(folder.filePath(QStringLiteral("out")), false), TransactionHistory::ExportExists);
    QVERIFY(!history.exporting());
    QVERIFY(SerialProbe(bench.runner));
    QCOMPARE(bench.source.m_all_rows_calls.load(), 0);
    QCOMPARE(Bytes(path), old);

    QCOMPARE(history.exportCsv(path, true), TransactionHistory::ExportStarted);
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(static_cast<int>(ExportedAddresses(path).size()), 3);
}

void QmlTransactionHistoryTests::exportKeepsAFileThatCame()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    QSignalSpy finished(&bench.history, &TransactionHistory::exportFinished);
    QSignalSpy failed(&bench.history, &TransactionHistory::exportFailed);
    QCOMPARE(bench.history.exportCsv(path, false), TransactionHistory::ExportStarted);
    // The write is posted by the read's delivery, which needs the event loop.
    const QByteArray other("somebody else's file");
    QVERIFY(Put(path, other));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(!finished.at(0).at(0).toBool());
    QCOMPARE(failed.count(), 1);
    QCOMPARE(Bytes(path), other);
    QCOMPARE(Files(folder.path()), QStringList{QStringLiteral("out.csv")});
}

void QmlTransactionHistoryTests::exportPaths()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    TransactionHistory& history = bench.history;
    QTemporaryDir folder;
    // Unattached.
    QCOMPARE(history.exportCsv(folder.filePath(QStringLiteral("out.csv")), false), TransactionHistory::ExportUnavailable);
    bench.attach();
    QVERIFY(!history.exportFolderOnly());

    for (const QString& path : {QString(), QStringLiteral("  "), QStringLiteral("out.csv"), folder.path(),
                                folder.path() + QLatin1Char('/'), folder.filePath(QStringLiteral("new.folder/"))}) {
        QVERIFY2(history.exportCsv(path, true) == TransactionHistory::ExportBadPath, qPrintable(path));
    }
    QVERIFY(QDir(folder.path()).mkdir(QStringLiteral("dir.csv")));
    QCOMPARE(history.exportCsv(folder.filePath(QStringLiteral("dir")), true), TransactionHistory::ExportBadPath);
    QVERIFY(!history.exporting());

    // A name without a suffix gets one, another suffix stays.
    QSignalSpy finished(&history, &TransactionHistory::exportFinished);
    QCOMPARE(history.exportCsv(folder.filePath(QStringLiteral("a")), false), TransactionHistory::ExportStarted);
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(history.exportCsv(folder.filePath(QStringLiteral("b.txt")), false), TransactionHistory::ExportStarted);
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 2; }, qml_test::WAIT_BOUND));
    QCOMPARE(Files(folder.path()), (QStringList{QStringLiteral("a.csv"), QStringLiteral("b.txt")}));

    // The folder dialog's helpers.
    const QUrl url = QUrl::fromLocalFile(folder.path());
    const QString named = QDir::toNativeSeparators(folder.filePath(QStringLiteral("mine.csv")));
    QCOMPARE(history.exportPathIn(url, QDir::homePath() + QStringLiteral("/mine.csv")), named);
    QCOMPARE(history.exportPathIn(url, QString()), QDir::toNativeSeparators(folder.filePath(QStringLiteral("transactions.csv"))));
    QCOMPARE(history.exportPathIn(QUrl(QStringLiteral("smb://host/share")), named), QString());
    QCOMPARE(history.exportPathIn(QUrl(), named), QString());
    QCOMPARE(history.exportTarget(folder.filePath(QStringLiteral("c"))), QDir::toNativeSeparators(folder.filePath(QStringLiteral("c.csv"))));
    QCOMPARE(history.exportTarget(folder.filePath(QStringLiteral("c."))), QDir::toNativeSeparators(folder.filePath(QStringLiteral("c.csv"))));
    QCOMPARE(history.exportTarget(QStringLiteral("c.csv")), QString());
    QCOMPARE(history.exportFolder(named), url);
    QCOMPARE(history.exportFolder(QStringLiteral("nothing")), QUrl::fromLocalFile(QDir::homePath()));
    QVERIFY(QFileInfo(history.suggestedExportPath()).isAbsolute());
    QCOMPARE(QFileInfo(history.suggestedExportPath()).fileName(), QStringLiteral("transactions.csv"));
}

void QmlTransactionHistoryTests::exportInAFlatpak()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach(true);
    TransactionHistory& history = bench.history;
    QVERIFY(history.exportFolderOnly());
    // No folder is suggested, since it could be one of the sandbox: the export
    // is refused until the user chose one.
    const QString suggested = history.suggestedExportPath();
    QCOMPARE(suggested, QStringLiteral("transactions.csv"));
    QCOMPARE(history.exportCsv(suggested, true), TransactionHistory::ExportBadPath);
    QTemporaryDir folder;
    QCOMPARE(history.exportPathIn(QUrl::fromLocalFile(folder.path()), suggested),
             QDir::toNativeSeparators(folder.filePath(suggested)));
}

void QmlTransactionHistoryTests::writeWaitsOnThePool()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    QSignalSpy finished(&bench.history, &TransactionHistory::exportFinished);

    BusyPool pool;
    QCOMPARE(bench.history.exportCsv(path, false), TransactionHistory::ExportStarted);
    // The rows are read and the write waits for a pool thread; the serial lane
    // is free.
    QVERIFY(SerialProbe(bench.runner));
    QCOMPARE(bench.source.m_all_rows_calls.load(), 1);
    QVERIFY(SerialProbe(bench.runner));
    QVERIFY(bench.history.exporting());
    QVERIFY(Files(folder.path()).isEmpty());

    // A quit drops a write that has not begun.
    bench.runner.drain();
    bench.history.detach();
    QVERIFY(!bench.history.exporting());
    pool.release();
    QCoreApplication::processEvents();
    QVERIFY(Files(folder.path()).isEmpty());
    QCOMPARE(finished.count(), 0);
}

void QmlTransactionHistoryTests::startedWriteIsFinished()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    QSignalSpy finished(&bench.history, &TransactionHistory::exportFinished);
    HeldHeader held;
    QVERIFY(QCoreApplication::installTranslator(&held));
    const TransactionHistory::ExportAnswer answer = bench.history.exportCsv(path, false);
    const bool begun = qml_test::PumpUntil([&] { return held.entered.load(); }, qml_test::WAIT_BOUND);
    const QStringList early = Files(folder.path());

    // As at a quit: the wait for the pool, which FrontEndDetachGuard makes,
    // finishes the file. No event is processed from here on.
    bench.runner.drain();
    bench.history.detach();
    std::thread helper([&] {
        std::this_thread::sleep_for(200ms);
        held.latch.open = true;
    });
    QThreadPool::globalInstance()->waitForDone();
    const QStringList late = Files(folder.path());
    helper.join();
    QCoreApplication::removeTranslator(&held);

    QCOMPARE(answer, TransactionHistory::ExportStarted);
    QVERIFY(begun);
    QVERIFY(!early.contains(QStringLiteral("out.csv")));
    QCOMPARE(late, QStringList{QStringLiteral("out.csv")});
    QCOMPARE(static_cast<int>(ExportedAddresses(path).size()), 3);
    QCoreApplication::processEvents();
    QCOMPARE(finished.count(), 0);
}

void QmlTransactionHistoryTests::quitDropsQueuedExport()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    bench.attach();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    const QByteArray old("an older export");
    QVERIFY(Put(path, old));

    qt_test::FakeLatch latch;
    std::atomic<int> entered{0};
    bench.source.before_setViewFilter = [&] {
        ++entered;
        latch.wait();
    };
    bench.history.setSearchText(QStringLiteral("addr1"));
    QVERIFY(qml_test::PumpUntil([&] { return entered == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(bench.history.exportCsv(path, true), TransactionHistory::ExportStarted);
    // As at a quit: the serial call in flight ends only after the runner closed.
    std::thread helper([&] {
        for (int i = 0; i < 30000 && !bench.runner.closed(); ++i) std::this_thread::sleep_for(1ms);
        latch.open = true;
    });
    bench.runner.drain();
    helper.join();
    bench.history.detach();
    QThreadPool::globalInstance()->waitForDone();
    QVERIFY(!bench.history.exporting());
    QCOMPARE(bench.source.m_all_rows_calls.load(), 0);
    QCOMPARE(Bytes(path), old);
    QCOMPARE(Files(folder.path()), QStringList{QStringLiteral("out.csv")});
}

void QmlTransactionHistoryTests::detailsOfTheCurrentRow()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    const auto detail = [](const uint256& hash, int) {
        GRC::WalletTxDetail found;
        found.found = true;
        found.txid = hash.GetHex();
        return found;
    };
    bench.source.detail = detail;
    QSignalSpy ready(&bench.history, &TransactionHistory::detailsReady);
    bench.history.requestDetails();
    QCOMPARE(ready.count(), 0); // not attached
    bench.attach();
    const auto answer = [&] {
        ready.clear();
        bench.history.requestDetails();
        if (!qml_test::PumpUntil([&] { return ready.count() == 1; }, qml_test::WAIT_BOUND)) return QStringLiteral("no answer");
        return ready.at(0).at(0).toString();
    };

    // No row is current: the wallet is not asked.
    QCOMPARE(answer(), QStringLiteral("Transaction details unavailable."));
    QVERIFY(bench.source.detailCalls().empty());

    // The newest is at the top: transaction 1 is in the middle.
    bench.history.setCurrentRow(1);
    QCOMPARE(answer(), TransactionDesc::toHTML(detail(HashOf(1), 0)));
    const auto calls = bench.source.detailCalls();
    QCOMPARE(calls.size(), std::size_t{1});
    QVERIFY(calls.front().hash == HashOf(1));
    QCOMPARE(calls.front().idx, 0);
    QVERIFY(calls.front().thread != std::this_thread::get_id());

    // The row leaves the list: the transaction stays the one asked for.
    QVERIFY(bench.source.remove(HashOf(1)));
    bench.drain();
    QCOMPARE(bench.history.currentRow(), -1);
    QVERIFY(answer().contains(QString::fromStdString(HashOf(1).GetHex())));

    // The wallet has it no more.
    bench.source.detail = {};
    QCOMPARE(answer(), QStringLiteral("Transaction details unavailable."));

    // A filter that hides the row leaves none current.
    bench.source.detail = detail;
    bench.history.setCurrentRow(1);
    QVERIFY(answer().contains(QString::fromStdString(HashOf(0).GetHex())));
    const std::size_t asked = bench.source.detailCalls().size();
    bench.history.setSearchText(QStringLiteral("addr2"));
    QVERIFY(bench.settle());
    QCOMPARE(bench.history.currentRow(), -1);
    QCOMPARE(answer(), QStringLiteral("Transaction details unavailable."));
    QCOMPARE(bench.source.detailCalls().size(), asked);
}

void QmlTransactionHistoryTests::detailsOfARowNotReadYet()
{
    Bench bench;
    QVERIFY(bench.fill(300));
    bench.attach();
    // Only the first 200 rows were read. The newest is at the top.
    QVERIFY(!bench.loaded(250));
    bench.history.setCurrentRow(250);
    QSignalSpy ready(&bench.history, &TransactionHistory::detailsReady);
    bench.history.requestDetails();
    QVERIFY(qml_test::PumpUntil([&] { return ready.count() == 1; }, qml_test::WAIT_BOUND));
    const auto calls = bench.source.detailCalls();
    QCOMPARE(calls.size(), std::size_t{1});
    QVERIFY(calls.front().hash == HashOf(300 - 1 - 250));
}

void QmlTransactionHistoryTests::newestDetailsRequestWins()
{
    Bench bench;
    QVERIFY(bench.fill(3));
    qt_test::FakeLatch latch;
    qml_test::ScopeExit open([&latch] { latch.open = true; });
    bench.source.detail = [&latch](const uint256& hash, int) {
        latch.wait();
        GRC::WalletTxDetail found;
        found.found = true;
        found.txid = hash.GetHex();
        return found;
    };
    bench.attach();
    QSignalSpy ready(&bench.history, &TransactionHistory::detailsReady);
    bench.history.setCurrentRow(0);
    bench.history.requestDetails();
    bench.history.setCurrentRow(2);
    bench.history.requestDetails();
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return ready.count() > 0; }, qml_test::WAIT_BOUND));
    QCOMPARE(bench.source.detailCalls().size(), std::size_t{2});
    QCOMPARE(ready.count(), 1);
    QVERIFY(ready.at(0).at(0).toString().contains(QString::fromStdString(HashOf(0).GetHex())));

    // One still on its way at the detach does not answer. The runner stays open, so
    // that its delivery comes.
    latch.open = false;
    bench.history.requestDetails();
    QVERIFY(qml_test::PumpUntil([&] { return bench.source.detailCalls().size() == 3; }, qml_test::WAIT_BOUND));
    bench.history.detach();
    latch.open = true;
    QVERIFY(SerialProbe(bench.runner));
    QCOMPARE(ready.count(), 1);
}
