// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "psgtpooltests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "psgtfakes.h"
#include "qmltestutil.h"

#include <interfaces/node.h>
#include <interfaces/psgt.h>
#include <qt/bitcoinunits.h>
#include <qt/clientmodel.h>
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/psgtpooltablemodel.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/psgtpooladapter.h>
#include <qt/quick/psgtworkbench.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QGuiApplication>
#include <QMetaMethod>
#include <QMetaObject>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>
#include <QVector>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Pool = qml_test::ScriptedPSGTPool;
using Method = Pool::Method;
using Table = PSGTPoolTableModel;
using interfaces::PSGTRelevance;
using interfaces::PSGTRemovalReason;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! The first whole number a double cannot hold.
constexpr int64_t ABOVE_2P53 = 9007199254740993;

//! A pooled entry: its arrangement, the revision and the spend it holds.
interfaces::PSGTPoolRow Entry(const std::string& image, const std::string& revision, const std::string& spend = "spend",
                              PSGTRelevance relevance = PSGTRelevance::MINE_AWAITING_YOU)
{
    interfaces::PSGTPoolRow row;
    row.image_hex = image;
    row.image_address = image;
    row.revision_hex = revision;
    row.tx_hash_hex = spend;
    row.destination = "destination";
    row.in_pool = true;
    row.relevance = relevance;
    return row;
}

//! Every row the adapter shows, as "<image> <status>".
QStringList Shown(const PsgtPool& adapter)
{
    QStringList rows;
    for (int i = 0; i < adapter.rowCount(); ++i) {
        const QModelIndex index = adapter.index(i, 0);
        rows << adapter.data(index, PsgtPool::AddressRole).toString() + QLatin1Char(' ') +
                    adapter.data(index, PsgtPool::StatusTextRole).toString();
    }
    return rows;
}

//! The same of the Widgets table.
QStringList Shown(const Table& table)
{
    QStringList rows;
    for (int i = 0; i < table.rowCount(); ++i) {
        rows << table.data(table.index(i, Table::Image)).toString() + QLatin1Char(' ') +
                    table.data(table.index(i, Table::Status)).toString();
    }
    return rows;
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, 2s);
}

//! The models over their fakes, the scripted pool, then a front end that never
//! constructs its root, then the detach, which runs before any of them goes.
struct Harness {
    Harness() : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects)) {}
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    PsgtPool& adapter() { return fe.provider().psgtPool(); }
    void Attach() { adapter().attach(pool, models.client, fe.callRunner()); }
    //! The core's signal for a change, as ClientModel passes it on.
    void Change(const char* revision, ChangeType type, PSGTRemovalReason reason = PSGTRemovalReason::COMPLETED)
    {
        emit models.client.psgtPoolChanged(QString::fromLatin1(revision), static_cast<quint8>(type),
                                           type == CT_DELETED ? static_cast<int>(reason) : -1);
    }
    //! Waits until every read has been delivered, also one that a delivery
    //! posts: the lane is in order, so a probe comes back after them.
    bool Settle() { return SerialProbe(fe.callRunner()) && SerialProbe(fe.callRunner()); }
    //! Starts a read and waits until the pool holds it. It has taken its
    //! changes by then, and takes its rows when Release() lets it go.
    bool HoldRead()
    {
        latch.open = false;
        pool.hold(Method::Entries, latch);
        const int before = pool.count(Method::Entries);
        emit models.client.numBlocksChanged(1, 1);
        return qml_test::PumpUntil([&] { return pool.count(Method::Entries) == before + 1; }, 2s);
    }
    bool Release()
    {
        latch.open = true;
        return Settle();
    }

    Pool pool;
    //! For a case to hold a call with.
    qt_test::FakeLatch latch;
    qml_test::ModelHarness models;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    QSignalSpy notices{&adapter(), &PsgtPool::signatureRequested};
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

//! Makes the pool active, or not, as the core pushes it.
void PushActive(qml_test::ModelHarness& models, bool active)
{
    models.push([active](interfaces::GuiStateSnapshot& next) {
        next.psgt_status.v15_enabled = active;
        next.psgt_status.out_of_sync = false;
        next.psgt_status.active = active;
    });
}

QString PageText(const char* text)
{
    return QCoreApplication::translate("PSGTPoolPage", text);
}

QString BusyMessage()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

//! Keeps a closed QML window from quitting the application for the life of a
//! test.
class NoQuitOnLastWindow
{
public:
    NoQuitOnLastWindow() : m_old(qApp->quitOnLastWindowClosed()) { qApp->setQuitOnLastWindowClosed(false); }
    ~NoQuitOnLastWindow() { qApp->setQuitOnLastWindowClosed(m_old); }
    NoQuitOnLastWindow(const NoQuitOnLastWindow&) = delete;
    NoQuitOnLastWindow& operator=(const NoQuitOnLastWindow&) = delete;

private:
    bool m_old;
};

QObject* Child(QObject* parent, const char* name)
{
    return parent ? parent->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
}

QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QString();
}

bool Visible(QObject* object)
{
    return object && object->property("visible").toBool();
}

bool Enabled(QObject* object)
{
    return object && object->property("enabled").toBool();
}

//! Clicks a button that can be clicked.
bool Click(QObject* button)
{
    return Enabled(button) && QMetaObject::invokeMethod(button, "clicked");
}

//! The carried root over the models, a wallet that is not encrypted and an
//! active pool, with its main window shown.
struct RootHarness {
    RootHarness() : models(std::make_unique<qt_test::ScriptedWallet>()), fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        models.psgt = &pool;
        wallet().setLockState(false, false, false);
    }
    RootHarness(const RootHarness&) = delete;
    RootHarness& operator=(const RootHarness&) = delete;

    bool Start()
    {
        fe.createSplash();
        try {
            fe.construct();
        } catch (const std::exception& e) {
            qWarning().noquote() << "construct() threw:" << e.what();
            return false;
        }
        if (!fe.rootObject()) return false;
        PushActive(models, true);
        fe.attachModels(models.bundle());
        fe.showMain(false);
        return Main() && Settle();
    }

    QObject* Main()
    {
        QObject* root = fe.rootObject();
        return root ? root->property("mainWindow").value<QObject*>() : nullptr;
    }
    QObject* Item(const char* name) { return Child(Main(), name); }
    QObject* View()
    {
        QObject* loader = Item("viewLoader");
        return loader ? loader->property("item").value<QObject*>() : nullptr;
    }
    QObject* InView(const char* name) { return Child(View(), name); }
    //! Pumps until the view at `path` is on show.
    bool Shows(const char* path)
    {
        return PumpFor([&] {
            QObject* loader = Item("viewLoader");
            return View() && loader->property("source").toUrl().toString().endsWith(QLatin1String(path));
        });
    }
    bool OpenPool()
    {
        return QMetaObject::invokeMethod(Main(), "openPage", Q_ARG(QVariant, QVariant(QStringLiteral("PsgtPoolView.qml")))) &&
               Shows("PsgtPoolView.qml");
    }
    template <typename Condition>
    bool PumpFor(Condition condition)
    {
        return qml_test::PumpUntil(condition, qml_test::WAIT_BOUND);
    }
    bool Settle() { return SerialProbe(fe.callRunner()) && SerialProbe(fe.callRunner()); }
    //! Reads the pool again, with these rows.
    bool Read(const Pool::Rows& rows)
    {
        pool.setPool({rows});
        adapter().refresh();
        return Settle();
    }
    //! The image given to the last call of `method`.
    std::string LastImage(Method method)
    {
        std::string image;
        for (const Pool::Call& call : pool.log()) {
            if (call.method == method) image = call.image;
        }
        return image;
    }
    PsgtPool& adapter() { return fe.provider().psgtPool(); }
    PsgtWorkbench& workbench() { return fe.provider().psgtWorkbench(); }
    WalletOpGate& gate() { return fe.provider().walletOps(); }
    qt_test::ScriptedWallet& wallet() { return static_cast<qt_test::ScriptedWallet&>(models.wallet()); }

    NoQuitOnLastWindow no_quit;
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    Pool pool;
    qt_test::FakeLatch latch;
    qml_test::ModelHarness models;
    // Joins the global pool, so no pooled read outlives the fakes.
    qml_test::ScopeExit reap{[] { QThreadPool::globalInstance()->waitForDone(); }};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

} // namespace

void QmlPsgtPoolTests::historyRules()
{
    const std::vector<std::pair<PSGTRemovalReason, QString>> reasons{
        {PSGTRemovalReason::EXPIRED, QStringLiteral("Expired")},
        {PSGTRemovalReason::REPLACED, QStringLiteral("Removed")},
        {PSGTRemovalReason::COMPLETED, QStringLiteral("Completed")},
        {PSGTRemovalReason::CONFLICT_MEMPOOL, QStringLiteral("Conflict")},
        {PSGTRemovalReason::CONFLICT_BLOCK, QStringLiteral("Conflict")},
        {PSGTRemovalReason::LOCAL_REMOVE, QStringLiteral("Removed")},
    };

    // The shared rules.
    Table::History history;
    for (const auto& reason : reasons) {
        history.Add(Table::MapRow(Entry("a", "r")), static_cast<int>(reason.first));
        // One row for the image, however often it leaves.
        QCOMPARE(history.Rows().size(), 1);
        QCOMPARE(Table::StatusText(history.Rows().at(0).status), reason.second);
        QVERIFY(!history.Rows().at(0).in_pool);
    }
    history.Add(Table::MapRow(Entry("other", "r", "spend", PSGTRelevance::NOT_MINE)), 0);
    QCOMPARE(history.Rows().size(), 1);

    // 21 more leave the newest 20.
    for (int i = 0; i < 21; ++i) history.Add(Table::MapRow(Entry(QStringLiteral("i%1").arg(i).toStdString(), "r")), 0);
    QCOMPARE(history.Rows().size(), 20);
    QCOMPARE(history.Rows().first().image_hex, std::string("i20"));
    QCOMPARE(history.Rows().last().image_hex, std::string("i1"));
    // An image that leaves again moves to the front.
    history.Add(Table::MapRow(Entry("i5", "r")), 0);
    QCOMPARE(history.Rows().size(), 20);
    QCOMPARE(history.Rows().first().image_hex, std::string("i5"));
    QCOMPARE(history.Rows().last().image_hex, std::string("i1"));

    // The same through the Widgets table.
    Pool pool;
    const auto other = Entry("other", "ro", "spend", PSGTRelevance::NOT_MINE);
    const auto a = Entry("a", "ra");
    const auto b = Entry("b", "rb", "spend", PSGTRelevance::MINE_AWAITING_OTHERS);
    pool.setPool({{a, b, other}});
    Table table(pool, nullptr);
    QCOMPARE(Shown(table), QStringList({"a Awaiting your signature", "b Awaiting others", "other Awaiting others"}));
    pool.setPool({{b, other}});
    table.handlePoolChanged(QStringLiteral("ra"), CT_DELETED, static_cast<int>(PSGTRemovalReason::COMPLETED));
    QCOMPARE(Shown(table), QStringList({"b Awaiting others", "other Awaiting others", "a Completed"}));
    pool.setPool({{b}});
    table.handlePoolChanged(QStringLiteral("ro"), CT_DELETED, static_cast<int>(PSGTRemovalReason::EXPIRED));
    QCOMPARE(Shown(table), QStringList({"b Awaiting others", "a Completed"}));
    pool.setPool({{}});
    table.handlePoolChanged(QStringLiteral("rb"), CT_DELETED, static_cast<int>(PSGTRemovalReason::EXPIRED));
    QCOMPARE(Shown(table), QStringList({"b Expired", "a Completed"}));
}

void QmlPsgtPoolTests::rowTexts()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::rowTexts");
    QCOMPARE(Table::AgeText(100, 97), QStringLiteral("0 second(s)"));
    QCOMPARE(Table::AgeText(100, 159), QStringLiteral("59 second(s)"));
    QCOMPARE(Table::AgeText(100, 160), QStringLiteral("1 minute(s)"));
    QCOMPARE(Table::AgeText(0, 3599), QStringLiteral("59 minute(s)"));
    QCOMPARE(Table::AgeText(0, 3600), QStringLiteral("1 hour(s)"));
    QCOMPARE(Table::AgeText(0, 86399), QStringLiteral("23 hour(s)"));
    QCOMPARE(Table::AgeText(0, 86400), QStringLiteral("1 day(s)"));

    Harness h;
    auto entry = Entry("a", "ra");
    entry.destination.clear();
    entry.amount = ABOVE_2P53;
    entry.valid_sigs = 1;
    entry.sigs_required = 2;
    entry.sigs_total = 3;
    // Half an hour from either end of its text.
    entry.time_received = QDateTime::currentSecsSinceEpoch() - 9000;
    h.pool.setPool({{entry}});
    h.Attach();
    QVERIFY(h.Settle());
    const PsgtPool& adapter = h.adapter();
    QCOMPARE(adapter.rowCount(), 1);
    const QModelIndex index = adapter.index(0, 0);
    QCOMPARE(adapter.data(index, PsgtPool::StatusTextRole).toString(), QStringLiteral("Awaiting your signature"));
    QCOMPARE(adapter.data(index, PsgtPool::DestinationRole).toString(), QStringLiteral("(nonstandard)"));
    QCOMPARE(adapter.data(index, PsgtPool::AmountTextRole).toString(),
             QStringLiteral("90~071~992.54740993 GRC").replace(QLatin1Char('~'), QChar(0x2009)));
    QCOMPARE(adapter.data(index, PsgtPool::SignaturesTextRole).toString(), QStringLiteral("1 / 2 (of 3)"));
    QCOMPARE(adapter.data(index, PsgtPool::AgeTextRole).toString(), QStringLiteral("2 hour(s)"));
    QCOMPARE(adapter.data(index, PsgtPool::AddressRole).toString(), QStringLiteral("a"));
    QVERIFY(adapter.data(index, PsgtPool::PooledRole).toBool());

    // The amount follows the display unit.
    QSignalSpy changed(&adapter, &QAbstractItemModel::dataChanged);
    QVERIFY(h.models.options.setData(h.models.options.index(OptionsModel::DisplayUnit), BitcoinUnits::mBTC, Qt::EditRole));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.first().at(2).value<QVector<int>>(), (QVector<int>{PsgtPool::AmountTextRole, PsgtPool::AccessibleTextRole}));
    QCOMPARE(adapter.data(index, PsgtPool::AmountTextRole).toString(),
             BitcoinUnits::formatWithUnit(BitcoinUnits::mBTC, ABOVE_2P53));
}

void QmlPsgtPoolTests::poolStatus()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::poolStatus");
    const QString not_active = QCoreApplication::translate(
        "PSGTPoolPage", "The PSGT pool is not active yet: it activates with the block v15 network upgrade. Pending "
                        "multisig transactions will appear here once it does.");
    const QString syncing = QCoreApplication::translate(
        "PSGTPoolPage", "The PSGT pool is unavailable while this node is syncing. Pending multisig transactions will "
                        "appear here once the node has caught up with the network.");
    Harness h;
    const auto push = [&h](bool v15_enabled, bool out_of_sync) {
        h.models.push([&](interfaces::GuiStateSnapshot& next) {
            next.psgt_status.v15_enabled = v15_enabled;
            next.psgt_status.out_of_sync = out_of_sync;
            next.psgt_status.active = v15_enabled && !out_of_sync;
        });
    };
    // Pushed before the attach.
    push(true, true);
    h.Attach();
    QVERIFY(!h.adapter().active());
    QCOMPARE(h.adapter().bannerText(), syncing);

    QSignalSpy changed(&h.adapter(), &PsgtPool::poolStatusChanged);
    push(true, false);
    QCOMPARE(changed.count(), 1);
    QVERIFY(h.adapter().active());
    QCOMPARE(h.adapter().bannerText(), QString());
    push(false, false);
    QCOMPARE(changed.count(), 2);
    QVERIFY(!h.adapter().active());
    QCOMPARE(h.adapter().bannerText(), not_active);
    // The core pushes the reason that counts first.
    push(false, true);
    QCOMPARE(changed.count(), 2);
}

void QmlPsgtPoolTests::removalDuringRead()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::removalDuringRead");
    // The first read is held, and still finds the entry that has left.
    {
        Harness h;
        h.pool.hold(Method::Entries, h.latch);
        h.Attach();
        QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Entries) == 1; }, 2s));
        h.Change("ra", CT_DELETED);
        h.pool.setPool({{Entry("a", "ra")}, {}});
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Completed"}));
    }
    // The read no longer finds two entries whose removal is told while it runs,
    // so its rows replace theirs before the removals are looked up.
    {
        Harness h;
        h.pool.setPool({{Entry("a", "ra"), Entry("b", "rb")}});
        h.Attach();
        QVERIFY(h.Settle());
        QVERIFY(h.HoldRead());
        h.pool.setPool({{}});
        h.Change("ra", CT_DELETED, PSGTRemovalReason::EXPIRED);
        h.Change("rb", CT_DELETED, PSGTRemovalReason::COMPLETED);
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"b Completed", "a Expired"}));
    }
    // Submitted, removed and submitted again before the next read.
    {
        Harness h;
        h.Attach();
        QVERIFY(h.Settle());
        QVERIFY(h.HoldRead());
        h.Change("ra", CT_NEW);
        h.Change("ra", CT_DELETED, PSGTRemovalReason::LOCAL_REMOVE);
        h.Change("ra", CT_NEW);
        h.pool.setPool({{}, {Entry("a", "ra")}});
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Awaiting your signature", "a Removed"}));
    }
}

void QmlPsgtPoolTests::removalOfAnUnreadRevision()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::removalOfAnUnreadRevision");
    // The held read finds the older revision, or nothing any more.
    for (const bool older_found : {true, false}) {
        Harness h;
        h.pool.setPool({{Entry("a", "r1"), Entry("other", "ro", "spend", PSGTRelevance::NOT_MINE)}});
        h.Attach();
        QVERIFY(h.Settle());
        QVERIFY(h.HoldRead());
        h.Change("r2", CT_UPDATED);
        h.Change("r2", CT_DELETED, PSGTRemovalReason::COMPLETED);
        if (older_found) {
            h.pool.setPool({{Entry("a", "r1")}, {}});
        } else {
            h.pool.setPool({{}});
        }
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Completed"}));

        // Another unknown removal does not take that entry again.
        h.Change("rx", CT_DELETED, PSGTRemovalReason::EXPIRED);
        QVERIFY(h.Settle());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Completed"}));
    }
    // Two entries are gone: which of them the removal means is not known.
    {
        Harness h;
        h.pool.setPool({{Entry("a", "ra"), Entry("b", "rb")}, {}});
        h.Attach();
        QVERIFY(h.Settle());
        h.Change("rx", CT_DELETED);
        QVERIFY(h.Settle());
        QCOMPARE(Shown(h.adapter()), QStringList());
    }
}

void QmlPsgtPoolTests::noticePerSpend()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::noticePerSpend");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());

    h.pool.setPool({{Entry("a", "r1", "A")}});
    h.Change("r1", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 1);
    QCOMPARE(h.notices.at(0).at(0).toString(), QStringLiteral("Multisig signature requested"));
    QCOMPARE(h.notices.at(0).at(1).toString(),
             QStringLiteral("A multisig transaction is waiting for your signature. Open the PSGT pool to review and sign it."));

    // A co-signer's signature on the same spend.
    h.pool.setPool({{Entry("a", "r2", "A")}});
    h.Change("r2", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 1);
    // Another transaction in its place.
    h.pool.setPool({{Entry("a", "r3", "B")}});
    h.Change("r3", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 2);
    // Removed, and submitted again.
    h.pool.setPool({{}});
    h.Change("r3", CT_DELETED);
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("a", "r4", "B")}});
    h.Change("r4", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 3);

    // Removed, submitted again and signed by a co-signer before one read: the
    // spend is in that read's rows, and is a new request all the same.
    QVERIFY(h.HoldRead());
    h.Change("r4", CT_DELETED);
    h.Change("r5", CT_NEW);
    h.Change("r6", CT_UPDATED);
    h.pool.setPool({{Entry("a", "r4", "B")}, {Entry("a", "r6", "B")}});
    QVERIFY(h.Release());
    QCOMPARE(h.notices.count(), 4);
    // The same with the co-signer's signature in the next read.
    QVERIFY(h.HoldRead());
    h.Change("r6", CT_DELETED);
    h.Change("r7", CT_NEW);
    h.pool.setPool({{Entry("a", "r6", "B")}, {Entry("a", "r7", "B")}});
    QVERIFY(h.Release());
    QCOMPARE(h.notices.count(), 5);
    h.pool.setPool({{Entry("a", "r8", "B")}});
    h.Change("r8", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 5);

    // The removal of one spend leaves the others remembered.
    h.pool.setPool({{Entry("a", "r8", "B"), Entry("c", "s1", "C")}});
    h.Change("s1", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 6);
    h.pool.setPool({{Entry("c", "s1", "C")}});
    h.Change("r8", CT_DELETED);
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("c", "s2", "C")}});
    h.Change("s2", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 6);
    // After the removal of a revision that was never read the notice comes
    // again: it may have been this spend that left.
    h.Change("sx", CT_DELETED);
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("c", "s3", "C")}});
    h.Change("s3", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 7);
}

void QmlPsgtPoolTests::noticeOnlyWhenWanted()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::noticeOnlyWhenWanted");
    Harness h;
    // What is in the pool at the start is no news.
    h.pool.setPool({{Entry("a", "ra", "A")}});
    h.Attach();
    QVERIFY(h.Settle());
    QCOMPARE(h.adapter().rowCount(), 1);
    QCOMPARE(h.notices.count(), 0);

    h.pool.setPool({{Entry("b", "rb", "B", PSGTRelevance::MINE_AWAITING_OTHERS),
                     Entry("c", "rc", "C", PSGTRelevance::NOT_MINE)}});
    h.Change("rb", CT_NEW);
    h.Change("rc", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::MustSign), 2);
    QCOMPARE(h.notices.count(), 0);

    h.pool.setPool({{Entry("d", "rd", "D")}});
    h.Change("rd", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 1);
}

void QmlPsgtPoolTests::oneReadAtATime()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::oneReadAtATime");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());
    QVERIFY(h.HoldRead());
    h.pool.clearLog();
    std::vector<std::string> revisions;
    for (int i = 0; i < 10; ++i) {
        revisions.push_back(QStringLiteral("r%1").arg(i).toStdString());
        h.Change(revisions.back().c_str(), CT_UPDATED);
    }
    // A removal needs no question.
    h.Change("gone", CT_DELETED);
    QVERIFY(h.Release());

    QCOMPARE(h.pool.count(Method::Entries), 1);
    std::vector<std::string> asked;
    for (const Pool::Call& call : h.pool.log()) {
        QVERIFY(call.thread != std::this_thread::get_id());
        if (call.method == Method::MustSign) asked.push_back(call.revision);
    }
    QVERIFY(asked == revisions);
    QVERIFY(h.pool.log().back().method == Method::Entries);
}

void QmlPsgtPoolTests::newBlockReadsAgain()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::newBlockReadsAgain");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), 1);
    QCOMPARE(Shown(h.adapter()), QStringList());
    h.pool.setPool({{Entry("a", "ra")}});
    emit h.models.client.numBlocksChanged(1, 1);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), 2);
    QCOMPARE(Shown(h.adapter()), QStringList({"a Awaiting your signature"}));
}

void QmlPsgtPoolTests::detachWithCallRunning()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::detachWithCallRunning");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("a", "ra")}});
    h.pool.hold(Method::Entries, h.latch);
    h.Change("ra", CT_NEW);
    QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Entries) == 2; }, 2s));

    QSignalSpy resets(&h.adapter(), &QAbstractItemModel::modelReset);
    h.adapter().detach();
    QVERIFY(h.Release());
    QCOMPARE(h.notices.count(), 0);
    QCOMPARE(resets.count(), 0);
    QCOMPARE(h.adapter().rowCount(), 0);

    // It follows nothing any more.
    h.Change("rb", CT_NEW);
    emit h.models.client.numBlocksChanged(2, 2);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), 2);
}

void QmlPsgtPoolTests::noticeInTheRoot()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::noticeInTheRoot");
    // The splash window closes with the root; that must not quit the
    // application.
    const bool quit_on_last_window = QGuiApplication::quitOnLastWindowClosed();
    QGuiApplication::setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore([quit_on_last_window] { QGuiApplication::setQuitOnLastWindowClosed(quit_on_last_window); });

    Pool pool;
    qml_test::ModelHarness models;
    models.psgt = &pool;
    // Joins the global pool, so no pooled read outlives the fakes.
    qml_test::ScopeExit reap([] { QThreadPool::globalInstance()->waitForDone(); });
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.createSplash();
    try {
        fe.construct();
    } catch (const std::exception& e) {
        qWarning().noquote() << "construct() threw:" << e.what();
    }
    QObject* root = fe.rootObject();
    QVERIFY2(root, "the root did not load");
    fe.attachModels(models.bundle());

    QCOMPARE(root->property("noticeTitle").toString(), QString());
    const QMetaMethod title_changed = root->metaObject()->method(root->metaObject()->indexOfSignal("noticeTitleChanged()"));
    QVERIFY(title_changed.isValid());
    QSignalSpy shown(root, title_changed);
    pool.setPool({{Entry("a", "ra")}});
    emit models.client.psgtPoolChanged(QStringLiteral("ra"), static_cast<quint8>(CT_NEW), -1);
    QVERIFY2(qml_test::PumpUntil([&] { return shown.count() > 0; }, 2s), "the notice was not shown");
    QCOMPARE(shown.count(), 1);
    QCOMPARE(root->property("noticeTitle").toString(), QStringLiteral("Multisig signature requested"));
    QCOMPARE(root->property("noticeText").toString(),
             QStringLiteral("A multisig transaction is waiting for your signature. Open the PSGT pool to review and sign it."));
}

void QmlPsgtPoolTests::selectionAndButtons()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::selectionAndButtons");
    Harness h;
    PushActive(h.models, true);
    h.pool.setPool({{Entry("a", "ra", "sa", PSGTRelevance::MINE_AWAITING_OTHERS), Entry("b", "rb", "sb")}});
    h.Attach();
    QVERIFY(h.Settle());
    PsgtPool& adapter = h.adapter();
    const auto actions = [&adapter] {
        return QStringLiteral("%1%2%3").arg(adapter.canSign()).arg(adapter.canRemove()).arg(adapter.canShowDetails());
    };
    QCOMPARE(adapter.selectedRow(), -1);
    QCOMPARE(actions(), QStringLiteral("000"));

    // Sign needs an entry that waits for this wallet.
    adapter.select(0);
    QCOMPARE(actions(), QStringLiteral("011"));
    QVERIFY(!adapter.sign());
    adapter.select(1);
    QCOMPARE(actions(), QStringLiteral("111"));

    // A new revision of the entry, under another one: the same entry stays
    // selected.
    h.pool.setPool({{Entry("c", "rc", "sc"), Entry("a", "ra", "sa"), Entry("b", "rb2", "sb", PSGTRelevance::MINE_AWAITING_OTHERS)}});
    h.Change("rb2", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(adapter.selectedRow(), 2);
    QCOMPARE(actions(), QStringLiteral("011"));

    // Nothing can start while the pool is not active.
    QSignalSpy changed(&adapter, &PsgtPool::actionsChanged);
    PushActive(h.models, false);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(actions(), QStringLiteral("000"));
    QVERIFY(!adapter.remove());
    QVERIFY(!adapter.details());
    PushActive(h.models, true);
    QCOMPARE(actions(), QStringLiteral("011"));

    // The entry leaves the pool: its row is still the selected one, and can no
    // longer be acted on.
    h.pool.setPool({{Entry("c", "rc", "sc"), Entry("a", "ra", "sa")}});
    h.Change("rb2", CT_DELETED);
    QVERIFY(h.Settle());
    QCOMPARE(adapter.selectedRow(), 2);
    QCOMPARE(adapter.data(adapter.index(2, 0), PsgtPool::AddressRole).toString(), QStringLiteral("b"));
    QCOMPARE(actions(), QStringLiteral("000"));

    // An entry that leaves no row takes the selection with it.
    h.pool.setPool({{Entry("d", "rd", "sd", PSGTRelevance::NOT_MINE)}});
    h.Change("rd", CT_NEW);
    QVERIFY(h.Settle());
    adapter.select(0);
    QCOMPARE(actions(), QStringLiteral("011"));
    h.pool.setPool({{}});
    h.Change("rd", CT_DELETED);
    QVERIFY(h.Settle());
    QCOMPARE(adapter.selectedRow(), -1);

    adapter.select(adapter.rowCount());
    QCOMPARE(adapter.selectedRow(), -1);
    QCOMPARE(h.pool.count(Method::SignEntry) + h.pool.count(Method::RemoveEntry) + h.pool.count(Method::EntryPsgt), 0);
}

void QmlPsgtPoolTests::signResults()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::signResults");
    using Status = interfaces::PSGTSignStatus;
    const std::vector<std::pair<Status, QString>> results{
        {Status::COMPLETED_AND_BROADCAST, PageText("The multisig is complete. The transaction was broadcast:\n%1").arg(QStringLiteral("txid"))},
        {Status::SIGNED_AND_RELAYED, PageText("Your signature was added and relayed to the other co-signers.")},
        {Status::ALREADY_KNOWN, PageText("Your signature was added, but this exact revision is already known to the network (a "
                                         "co-signer may have signed it first). Nothing more to do.")},
        {Status::NO_NEW_SIGNATURES, PageText("This wallet holds no key that can add a signature to this PSGT.")},
        {Status::FAILED, PageText("Signing failed: %1").arg(QStringLiteral("<b>reason</b>"))},
        {Status::NOT_FOUND, PageText("This PSGT is no longer in the pool (it may have completed or expired).")},
    };
    RootHarness h;
    h.pool.setPool({{Entry("a", "ra", "sa"), Entry("b", "rb", "sb")}});
    h.pool.m_entry_txid = "txid";
    h.pool.m_entry_error = "<b>reason</b>";
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPool());
    h.adapter().select(1);
    QObject* prompt = h.Item("resultPrompt");
    QVERIFY(prompt);
    int signings = 0;
    for (const auto& result : results) {
        h.pool.m_entry_status = result.first;
        const int reads = h.pool.count(Method::Entries);
        QVERIFY2(Click(h.InView("poolSignButton")), qPrintable(result.second));
        QVERIFY2(h.PumpFor([&] { return Visible(prompt); }), qPrintable(result.second));
        QCOMPARE(prompt->property("title").toString(), PageText("Sign PSGT"));
        QCOMPARE(Text(prompt), result.second);
        QCOMPARE(prompt->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
        QCOMPARE(h.pool.count(Method::SignEntry), ++signings);
        QCOMPARE(h.LastImage(Method::SignEntry), std::string("b"));
        // The gate is free, and the pool was read again.
        QVERIFY(!h.gate().busy());
        QVERIFY(h.Settle());
        QCOMPARE(h.pool.count(Method::Entries), reads + 1);
        QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
        QVERIFY(h.PumpFor([&] { return !Visible(prompt); }));
    }
    for (const Pool::Call& call : h.pool.log()) QVERIFY(call.thread != std::this_thread::get_id());
}

void QmlPsgtPoolTests::signBusyAndCancelled()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::signBusyAndCancelled");
    RootHarness h;
    h.wallet().setPassphrase("correct horse");
    h.wallet().setLockState(true, true, false);
    h.pool.setPool({{Entry("a", "ra", "sa"), Entry("b", "rb", "sb")}});
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPool());
    h.adapter().select(0);
    QObject* dialog = h.Item("unlockDialog");
    QVERIFY(dialog);
    QSignalSpy finished(&h.adapter(), &PsgtPool::actionFinished);

    // Another prompt holds the latch.
    WalletPromptLatch& prompts = h.fe.provider().walletPromptLatch();
    QVERIFY(prompts.tryAcquire(WalletPromptLatch::Owner::Security));
    const bool started = h.adapter().sign();
    prompts.release(WalletPromptLatch::Owner::Security);
    QVERIFY(!started);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(1).toString(), BusyMessage());
    QVERIFY(h.adapter().canSign());
    QObject* prompt = h.Item("resultPrompt");
    QVERIFY(h.PumpFor([&] { return Visible(prompt); }));
    QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
    QVERIFY(h.PumpFor([&] { return !Visible(prompt); }));

    // Cancelled: nothing is signed, and nothing is said.
    QVERIFY(Click(h.InView("poolSignButton")));
    QVERIFY2(h.PumpFor([&] { return Visible(dialog); }), "no passphrase was asked for");
    for (const char* button : {"poolSignButton", "poolRemoveButton", "poolDetailsButton"}) QVERIFY2(!Enabled(h.InView(button)), button);
    QVERIFY(Click(Child(dialog, "unlockCancel")));
    QVERIFY(h.PumpFor([&] { return h.adapter().canSign() && !Visible(dialog); }));
    QVERIFY(h.Settle());
    QCOMPARE(finished.count(), 1);
    QCOMPARE(h.pool.count(Method::SignEntry), 0);

    // The entry that was selected when Sign was pressed is the one signed.
    QVERIFY(Click(h.InView("poolSignButton")));
    QVERIFY(h.PumpFor([&] { return Visible(dialog); }));
    h.adapter().select(1);
    QObject* field = Child(dialog, "unlockPassphrase");
    QVERIFY(field && field->setProperty("text", QStringLiteral("correct horse")));
    QVERIFY(Click(Child(dialog, "unlockOk")));
    QVERIFY(h.PumpFor([&] { return finished.count() == 2; }));
    QCOMPARE(h.pool.count(Method::SignEntry), 1);
    QCOMPARE(h.LastImage(Method::SignEntry), std::string("a"));
    QVERIFY(h.PumpFor([&] { return h.wallet().endCalls() == 1; }));
}

void QmlPsgtPoolTests::removeAsks()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::removeAsks");
    RootHarness h;
    h.wallet().setLockState(true, true, false);
    h.pool.setPool({{Entry("a", "ra", "sa"), Entry("b", "rb", "sb")}});
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPool());
    h.adapter().select(1);
    QSignalSpy unlock(&h.gate(), &WalletOpGate::unlockRequested);
    QObject* prompt = h.Item("removePrompt");
    QVERIFY(prompt);

    QVERIFY(Click(h.InView("poolRemoveButton")));
    QVERIFY(h.PumpFor([&] { return Visible(prompt); }));
    QCOMPARE(prompt->property("title").toString(), PageText("Remove PSGT"));
    QCOMPARE(Text(prompt), PageText("Remove this PSGT from your node's pool? Other nodes keep their copies, and a new revision "
                                    "from the network would be accepted again."));
    QVERIFY(!prompt->property("defaultYes").toBool());
    QVERIFY(Click(Child(prompt, "promptNo")));
    QVERIFY(h.PumpFor([&] { return !Visible(prompt); }));
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::RemoveEntry), 0);

    // Yes removes the entry that was asked about.
    QVERIFY(Click(h.InView("poolRemoveButton")));
    QVERIFY(h.PumpFor([&] { return Visible(prompt); }));
    h.adapter().select(0);
    const int reads = h.pool.count(Method::Entries);
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(h.PumpFor([&] { return h.pool.count(Method::Entries) == reads + 1; }));
    QCOMPARE(h.pool.count(Method::RemoveEntry), 1);
    QCOMPARE(h.LastImage(Method::RemoveEntry), std::string("b"));
    QCOMPARE(unlock.count(), 0);

    // Only the latest question can be answered, and once.
    QSignalSpy asked(&h.adapter(), &PsgtPool::removeConfirmationRequested);
    QVERIFY(h.adapter().remove());
    QVERIFY(h.adapter().remove());
    const quint64 first = asked.at(0).at(0).toULongLong();
    const quint64 second = asked.at(1).at(0).toULongLong();
    h.adapter().confirmRemove(first, true);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::RemoveEntry), 1);
    h.adapter().confirmRemove(second, true);
    h.adapter().confirmRemove(second, true);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::RemoveEntry), 2);
}

void QmlPsgtPoolTests::detailsOpenTheMultisignPage()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::detailsOpenTheMultisignPage");
    const QString psgt = QString::fromLatin1(QByteArray("PSGT").toBase64());
    RootHarness h;
    h.pool.setPool({{Entry("a", "ra")}});
    QVERIFY2(h.Start(), "the root did not load");
    QObject* prompt = h.Item("resultPrompt");
    QVERIFY(h.OpenPool());
    h.adapter().select(0);

    // Gone by the time it is read: said so, and no page opens.
    QVERIFY(Click(h.InView("poolDetailsButton")));
    QVERIFY(h.PumpFor([&] { return Visible(prompt); }));
    QCOMPARE(prompt->property("title").toString(), PageText("PSGT details"));
    QCOMPARE(Text(prompt), PageText("This PSGT is no longer in the pool."));
    QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
    QVERIFY(h.PumpFor([&] { return !Visible(prompt); }));
    QVERIFY(h.Shows("PsgtPoolView.qml"));

    // An action of the Multisign page that begins before the PSGT is read.
    h.pool.m_entry_psgt = "PSGT";
    h.pool.hold(Method::EntryPsgt, h.latch);
    QVERIFY(Click(h.InView("poolDetailsButton")));
    QVERIFY(h.PumpFor([&] { return h.pool.count(Method::EntryPsgt) == 2; }));
    h.workbench().setInput(QStringLiteral("QQ=="));
    QVERIFY(h.workbench().inspect());
    QVERIFY(!Enabled(h.InView("poolDetailsButton")));
    h.latch.open = true;
    QVERIFY(h.PumpFor([&] { return Visible(prompt) && Text(prompt) == BusyMessage(); }));
    QVERIFY(h.PumpFor([&] { return !h.workbench().busy(); }));
    QCOMPARE(h.workbench().input(), QStringLiteral("QQ=="));
    QVERIFY(h.Shows("PsgtPoolView.qml"));
    // The inspection's own outcome waits behind it.
    QVERIFY(h.PumpFor([&] {
        if (Visible(prompt)) QMetaObject::invokeMethod(prompt, "close");
        return !Visible(prompt) && Text(prompt) != BusyMessage();
    }));

    QVERIFY(h.PumpFor([&] { return Enabled(h.InView("poolDetailsButton")); }));
    QVERIFY(Click(h.InView("poolDetailsButton")));
    QVERIFY(h.Shows("MultisignView.qml"));
    QVERIFY(h.PumpFor([&] { return !h.workbench().busy(); }));
    QCOMPARE(Text(h.InView("psgtInput")), psgt);
    QCOMPARE(h.LastImage(Method::EntryPsgt), std::string("a"));
}

void QmlPsgtPoolTests::lateDetails()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::lateDetails");
    RootHarness h;
    h.pool.setPool({{Entry("a", "ra")}});
    h.pool.m_entry_psgt = "PSGT";
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPool());
    h.adapter().select(0);
    QSignalSpy ready(&h.adapter(), &PsgtPool::detailsReady);
    QSignalSpy finished(&h.adapter(), &PsgtPool::actionFinished);

    // The page is left before the PSGT is read, and opened again.
    h.pool.hold(Method::EntryPsgt, h.latch);
    QVERIFY(Click(h.InView("poolDetailsButton")));
    QVERIFY(h.PumpFor([&] { return h.pool.count(Method::EntryPsgt) == 1; }));
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("OverviewView.qml"));
    QVERIFY(h.OpenPool());
    h.latch.open = true;
    QVERIFY(h.Settle());
    QCOMPARE(ready.count(), 0);
    QCOMPARE(finished.count(), 0);
    QCOMPARE(h.workbench().input(), QString());
    QVERIFY(h.Shows("PsgtPoolView.qml"));
}

void QmlPsgtPoolTests::backStack()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::backStack");
    RootHarness h;
    h.pool.setPool({{Entry("a", "ra")}});
    h.pool.m_entry_psgt = "PSGT";
    QVERIFY2(h.Start(), "the root did not load");
    QObject* question = h.Item("outOfSyncPrompt");
    QVERIFY(question);
    QVERIFY(!h.fe.provider().clientStatus().inSync());
    QObject* menu = h.Item("tabMenu");
    QVERIFY(menu && QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(QStringLiteral("SendView.qml")))));
    QVERIFY(h.PumpFor([&] { return Visible(question); }));
    QVERIFY(Click(Child(question, "promptYes")));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(h.PumpFor([&] { return !Visible(question); }));

    // The second item of the Send page's menu opens the pool.
    QObject* items = h.InView("multisigMenu");
    QVERIFY(Click(h.InView("multisigButton")));
    QVERIFY(h.PumpFor([&] { return Visible(items); }));
    QQuickItem* item = nullptr;
    QVERIFY(QMetaObject::invokeMethod(items, "itemAt", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, 1)));
    QVERIFY(item);
    QCOMPARE(item->objectName(), QStringLiteral("psgtPoolItem"));
    QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
    QVERIFY(h.Shows("PsgtPoolView.qml"));
    h.adapter().select(0);
    QVERIFY(Click(h.InView("poolDetailsButton")));
    QVERIFY(h.Shows("MultisignView.qml"));

    // Back twice, with no question on the way.
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("PsgtPoolView.qml"));
    QCOMPARE(h.adapter().selectedRow(), 0);
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("SendView.qml"));
    QVERIFY(h.Settle());
    QVERIFY(!Visible(question));
}

void QmlPsgtPoolTests::pageRows()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::pageRows");
    RootHarness h;
    Pool::Rows rows;
    for (int i = 0; i < 100; ++i) {
        const std::string number = QString::number(i).toStdString();
        rows.push_back(Entry("image" + number, "r" + number));
    }
    rows[0].destination = "<b>bold</b>";
    h.pool.setPool({rows});
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPool());
    QObject* list = h.InView("poolList");
    QVERIFY(list);
    QCOMPARE(list->property("count").toInt(), 100);
    // A row's parent is a visual one only, so it is asked of the list.
    const auto row_item = [list](int row) {
        QQuickItem* item = nullptr;
        QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
        return item;
    };
    QVERIFY(h.PumpFor([&] { return row_item(0) != nullptr; }));
    QObject* cell = Child(row_item(0), "destinationCell");
    QVERIFY(cell);
    QCOMPARE(Text(cell), QStringLiteral("<b>bold</b>"));
    QCOMPARE(cell->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    const QString spoken = h.adapter().data(h.adapter().index(0, 0), PsgtPool::AccessibleTextRole).toString();
    QVERIFY(spoken.startsWith(QStringLiteral("Awaiting your signature, <b>bold</b>, ")));
    QVERIFY(spoken.endsWith(QStringLiteral(", image0")));

    // The arrow keys' function stays inside the list.
    const auto select = [list](int row) { return QMetaObject::invokeMethod(list, "selectRow", Q_ARG(QVariant, QVariant(row))); };
    QVERIFY(select(-2));
    QCOMPARE(h.adapter().selectedRow(), 0);
    // The selected row is marked, also while the list has no focus.
    QVERIFY(!list->property("activeFocus").toBool());
    const auto outline = [&row_item](int row) { return QQmlProperty(row_item(row), QStringLiteral("border.width")).read().toInt(); };
    QCOMPARE(outline(0), 1);
    QCOMPARE(outline(1), 0);
    QVERIFY(row_item(0)->property("color").value<QColor>() != row_item(1)->property("color").value<QColor>());
    QVERIFY(select(150));
    QCOMPARE(h.adapter().selectedRow(), 99);
    const double scrolled = list->property("contentY").toDouble();
    QVERIFY(scrolled > 0);

    // A read of the same pool leaves the list where it was.
    QVERIFY(h.Read(rows));
    QCOMPARE(h.adapter().selectedRow(), 99);
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("contentY").toDouble(), scrolled);
    // Also after two reads in a row.
    h.pool.setPool({rows});
    h.adapter().refresh();
    h.adapter().refresh();
    QVERIFY(h.Settle());
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("contentY").toDouble(), scrolled);

    // The page opens at the selected row.
    QVERIFY(Click(h.InView("backButton")));
    QVERIFY(h.Shows("OverviewView.qml"));
    QVERIFY(h.OpenPool());
    list = h.InView("poolList");
    QVERIFY(list);
    QVERIFY(h.PumpFor([&] { return list->property("contentY").toDouble() > 0; }));

    // A shorter pool does not leave it past the end.
    rows.resize(1);
    QVERIFY(h.Read(rows));
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("contentY").toDouble(), 0.0);
}

void QmlPsgtPoolTests::mouseAndKeys()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::mouseAndKeys");
    RootHarness h;
    const Pool::Rows rows{Entry("a", "ra"), Entry("b", "rb"), Entry("c", "rc")};
    h.pool.setPool({rows});
    QVERIFY2(h.Start(), "the root did not load");
    QVERIFY(h.OpenPool());
    auto* window = qobject_cast<QQuickWindow*>(h.Main());
    QVERIFY(window);
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window, qml_test::WAIT_BOUND / 1ms));
    QObject* list = h.InView("poolList");
    QVERIFY(list);
    QQuickItem* second = nullptr;
    QVERIFY(h.PumpFor([&] {
        QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, second), Q_ARG(int, 1));
        return second != nullptr && second->height() > 0;
    }));

    // A click selects the row under the mouse, and the keys go on from there.
    const QPoint centre = second->mapToScene(QPointF(second->width() / 2, second->height() / 2)).toPoint();
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centre);
    QCOMPARE(h.adapter().selectedRow(), 1);
    QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(h.adapter().selectedRow(), 2);
    QTest::keyClick(window, Qt::Key_Up);
    QTest::keyClick(window, Qt::Key_Up);
    QCOMPARE(h.adapter().selectedRow(), 0);

    // Refresh reads the pool again.
    const int reads = h.pool.count(Method::Entries);
    QVERIFY(Click(h.InView("poolRefreshButton")));
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), reads + 1);

    // The banner is there only while the pool is not active.
    QObject* banner = h.InView("poolBanner");
    QVERIFY(banner);
    QVERIFY(!Visible(banner));
    PushActive(h.models, false);
    QVERIFY(h.PumpFor([&] { return Visible(banner); }));
    QCOMPARE(Text(banner), h.adapter().bannerText());
}

void QmlPsgtPoolTests::detachWhileSigning()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::detachWhileSigning");
    RootHarness h;
    h.pool.setPool({{Entry("a", "ra")}});
    QVERIFY2(h.Start(), "the root did not load");
    QSignalSpy finished(&h.adapter(), &PsgtPool::actionFinished);
    QSignalSpy asked(&h.adapter(), &PsgtPool::removeConfirmationRequested);
    h.adapter().select(0);
    QVERIFY(h.adapter().remove());
    h.pool.hold(Method::SignEntry, h.latch);
    QVERIFY(h.adapter().sign());
    QVERIFY(h.PumpFor([&] { return h.pool.count(Method::SignEntry) == 1; }));
    h.adapter().detach();
    h.latch.open = true;
    QVERIFY(h.Settle());
    QCOMPARE(finished.count(), 0);
    QVERIFY(!h.adapter().canRemove());
    // The question that was open finds no pool to remove from.
    h.adapter().confirmRemove(asked.at(0).at(0).toULongLong(), true);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::RemoveEntry), 0);
}
