// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "addressbooktests.h"

#include "addressbookfakes.h"
#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "windowtestutil.h"

#include <chainparams.h>
#include <interfaces/wallet.h>
#include <interfaces/wallet_coin_source.h>
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/quick/addressbookadapter.h>
#include <qt/quick/addresslistmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>
#include <qt/walletmodel.h>
#include <util.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QObject>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThreadPool>
#include <QTranslator>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using qml_test::AddressFakeWallet;
using Method = AddressFakeWallet::Method;
using Outcome = AddressBookAdapter::Outcome;
using Owner = WalletPromptLatch::Owner;
using Fill = std::function<void(AddressFakeWallet&)>;

const std::string PASSPHRASE = "correct horse";

QString Pass()
{
    return QString::fromStdString(PASSPHRASE);
}

std::string Std(unsigned char b)
{
    return qml_test::BookAddress(b);
}

QString Address(unsigned char b)
{
    return QString::fromStdString(Std(b));
}

// The texts the adapter shows: the Widgets dialog's, and three of the module's
// own.

QString InvalidText(const QString& address)
{
    return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is not a valid Gridcoin address.")
        .arg(address);
}

QString DuplicateText(const QString& address)
{
    return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is already in the address book.")
        .arg(address);
}

QString NotMineText(const QString& address)
{
    return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is not owned by this wallet.")
        .arg(address);
}

QString KeyText()
{
    return QCoreApplication::translate("EditAddressDialog", "New key generation failed.");
}

QString BusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

QString GoneText()
{
    return QCoreApplication::translate("AddressBookAdapter", "This address is no longer in the address book.");
}

QString ReceivingText()
{
    return QCoreApplication::translate("AddressBookAdapter", "A receiving address cannot be changed or deleted.");
}

//! Joins the global pool, so no pooled read outlives the fakes.
void ReapPool()
{
    QThreadPool::globalInstance()->waitForDone();
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
}

//! A runner whose policy treats no exception as a disconnect.
QmlCallRunner::DisconnectPolicy NoDisconnects()
{
    return QmlCallRunner::DisconnectPolicy{[](const std::string&) { return false; }, [](const std::string&) {},
                                           qml_test::RecordFailure};
}

//! A translator that marks the strings of its contexts with "[<context>] ",
//! so a test can tell which context a string was looked up in.
class MarkingTranslator : public QTranslator
{
public:
    explicit MarkingTranslator(QStringList contexts) : m_contexts(std::move(contexts)) {}

    QString translate(const char* context, const char* source_text, const char* disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        const QString name = QString::fromLatin1(context);
        if (!m_contexts.contains(name)) return QString();
        return QStringLiteral("[%1] ").arg(name) + QString::fromUtf8(source_text);
    }

    bool isEmpty() const override { return false; }

private:
    QStringList m_contexts;
};

std::shared_ptr<AddressFakeWallet> Filled(const Fill& fill)
{
    auto wallet = std::make_shared<AddressFakeWallet>();
    wallet->setPassphrase(PASSPHRASE);
    if (fill) fill(*wallet);
    return wallet;
}

//! The adapter attached to a real wallet model over the fake wallet, with the
//! gate and the modal worker that checks passphrases. No other adapter is
//! attached, so every wallet call after the start is the model's, the gate's or
//! AddressBook's.
struct BookFixture {
    //! `fill` prepares the wallet before the address table reads it.
    explicit BookFixture(const Fill& fill = {}) : wallet_ptr(Filled(fill))
    {
        QmlProvider::install(&provider);
        gate.attach(wallet_ptr, runner);
        adapter.attach(model, runner);
    }
    BookFixture(const BookFixture&) = delete;
    BookFixture& operator=(const BookFixture&) = delete;

    //! Waits for the answer number `count`, and then for what the serial lane
    //! would still bring. False if there was one answer more.
    bool ended(int count)
    {
        return qml_test::PumpUntil([this, count] { return finished.count() >= count; }, qml_test::WAIT_BOUND) &&
               SerialProbe(runner) && finished.count() == count;
    }
    //! Waits for the prompt number `count` and returns its request's id, or 0.
    quint64 prompted(int count)
    {
        if (!qml_test::PumpUntil([this, count] { return prompts.count() >= count; }, qml_test::WAIT_BOUND)) return 0;
        return prompts.at(count - 1).at(0).toULongLong();
    }

    quint64 id(int index) const { return finished.at(index).at(0).toULongLong(); }
    Outcome outcome(int index) const { return finished.at(index).at(1).value<Outcome>(); }
    QString message(int index) const { return finished.at(index).at(2).toString(); }
    QString address(int index) const { return finished.at(index).at(3).toString(); }

    std::shared_ptr<AddressFakeWallet> wallet_ptr;
    AddressFakeWallet& wallet{*wallet_ptr};
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager side_stakes;
    OptionsModel options{node, side_stakes};
    qt_test::FakeWalletTxSource tx_source;
    std::shared_ptr<interfaces::WalletCoinSource> coin_source{interfaces::MakeSyntheticCoinSource(0, 1)};
    WalletModel model{wallet, tx_source, *coin_source, &options};
    qml_test::ScopeExit reap{ReapPool};
    QmlCallRunner runner{NoDisconnects()};
    qml_test::QueuingFrontEnd frontend;
    QmlProvider provider{frontend};
    AddressBookAdapter& adapter{provider.addressBook()};
    WalletOpGate& gate{provider.walletOps()};
    QSignalSpy finished{&adapter, &AddressBookAdapter::finished};
    QSignalSpy prompts{&gate, &WalletOpGate::unlockRequested};
    qml_test::ScopeExit uninstall{[] { QmlProvider::install(nullptr); }};
    qml_test::ScopeExit teardown{[this] {
        runner.drain();
        gate.detach();
        adapter.detach();
    }};
};

//! The labels a list shows, top to bottom.
QStringList Labels(const AddressListModel& list)
{
    QStringList labels;
    for (int row = 0; row < list.rowCount(); ++row) {
        labels.append(list.data(list.index(row, 0), AddressListModel::LabelRole).toString());
    }
    return labels;
}

//! The addresses a list shows, top to bottom.
QStringList Addresses(const AddressListModel& list)
{
    QStringList addresses;
    for (int row = 0; row < list.rowCount(); ++row) {
        addresses.append(list.data(list.index(row, 0), AddressListModel::AddressRole).toString());
    }
    return addresses;
}

//! The address calls after the first `from`.
std::vector<AddressFakeWallet::AddressCall> CallsFrom(const AddressFakeWallet& wallet, std::size_t from)
{
    std::vector<AddressFakeWallet::AddressCall> calls = wallet.addressLog();
    calls.erase(calls.begin(), calls.begin() + std::min(from, calls.size()));
    return calls;
}

//! The methods of the address calls, without the label reads the wallet model
//! makes on the GUI thread for each notification.
std::vector<Method> Methods(const AddressFakeWallet& wallet)
{
    std::vector<Method> methods;
    for (const auto& call : wallet.addressLog()) {
        if (call.method == Method::Label && call.thread == std::this_thread::get_id()) continue;
        methods.push_back(call.method);
    }
    return methods;
}

//! The writes to the book, in order.
std::vector<AddressFakeWallet::AddressCall> Writes(const AddressFakeWallet& wallet)
{
    std::vector<AddressFakeWallet::AddressCall> writes;
    for (const auto& call : wallet.addressLog()) {
        if (call.method == Method::Set || call.method == Method::Delete) writes.push_back(call);
    }
    return writes;
}

//! The kind of the last capability that was asked for.
std::optional<CapabilityKind> LastKind(const AddressFakeWallet& wallet)
{
    std::optional<CapabilityKind> kind;
    for (const auto& call : wallet.log()) {
        if (call.method == qt_test::ScriptedWallet::Method::BeginElevation) kind = call.kind;
    }
    return kind;
}

//! Whether the operation's capability has ended and the gate is free.
bool GateFree(BookFixture& f, int ends)
{
    return qml_test::PumpUntil([&] { return f.wallet.endCalls() == ends && !f.gate.busy() && !f.wallet.capability(); },
                              qml_test::WAIT_BOUND);
}

const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! A front end with its models attached, as it stands before the quit.
struct QuitFixture {
    explicit QuitFixture(const Fill& fill)
        : harness([&fill] {
              auto fake = std::make_unique<AddressFakeWallet>();
              fake->setPassphrase(PASSPHRASE);
              fill(*fake);
              return fake;
          }())
    {
        fe.attachModels(harness.bundle());
    }
    QuitFixture(const QuitFixture&) = delete;
    QuitFixture& operator=(const QuitFixture&) = delete;

    //! Occupies the serial lane until `latch` opens. True once it has entered.
    bool holdLane()
    {
        if (!fe.callRunner().postSerial([this] { entered = true; latch.wait(); }, {})) return false;
        return qml_test::PumpUntil([this] { return entered.load(); }, qml_test::WAIT_BOUND);
    }

    qml_test::ModelHarness harness;
    AddressFakeWallet& wallet{static_cast<AddressFakeWallet&>(harness.wallet())};
    qml_test::ScopeExit reap{ReapPool};
    qt_test::FakeLatch latch;
    std::atomic<bool> entered{false};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    AddressBookAdapter& adapter{fe.provider().addressBook()};
    QSignalSpy finished{&adapter, &AddressBookAdapter::finished};
    QSignalSpy unattended{&adapter, &AddressBookAdapter::failedUnattended};
    QSignalSpy prompts{&fe.provider().walletOps(), &WalletOpGate::unlockRequested};
    qml_test::ScopeExit detach{[this] { fe.detachModels(); }};
    qml_test::ScopeExit open{[this] { latch.open = true; }};
};

//! Opens `latch` once `runner` has closed, from a thread of its own: at quit
//! the GUI thread waits in the drain for the call that runs. Bounded, and
//! joined at the end of the scope.
class OpenWhenClosed
{
public:
    OpenWhenClosed(QmlCallRunner& runner, qt_test::FakeLatch& latch)
        : m_thread([&runner, &latch] {
              for (int i = 0; i < 30000 && !runner.closed() && !latch.open; ++i) {
                  std::this_thread::sleep_for(1ms);
              }
              latch.open = true;
          })
    {
    }
    ~OpenWhenClosed() { join(); }
    OpenWhenClosed(const OpenWhenClosed&) = delete;
    OpenWhenClosed& operator=(const OpenWhenClosed&) = delete;

    void join()
    {
        if (m_thread.joinable()) m_thread.join();
    }

private:
    std::thread m_thread;
};

} // namespace

void QmlAddressBookTests::initTestCase()
{
    // The tests that build OptionsModel by hand keep its settings out of the
    // user's store, as the Qt tests' OptionsModelTests does.
    m_prev_organization = QCoreApplication::organizationName();
    m_prev_application = QCoreApplication::applicationName();
    m_prev_format = QSettings::defaultFormat();

    m_settings_root = std::make_unique<QTemporaryDir>();
    QVERIFY(m_settings_root->isValid());

    QCoreApplication::setOrganizationName(QStringLiteral("GridcoinTest"));
    QCoreApplication::setApplicationName(QStringLiteral("addressbooktests"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root->path());

    SelectParams(CBaseChainParams::REGTEST);
}

void QmlAddressBookTests::cleanupTestCase()
{
    QSettings::setDefaultFormat(m_prev_format);
    QCoreApplication::setOrganizationName(m_prev_organization);
    QCoreApplication::setApplicationName(m_prev_application);
    m_settings_root.reset();
}

void QmlAddressBookTests::init()
{
    // OptionsModel::Init reaches GetDataDir(false), which creates a datadir:
    // point -datadir at a temporary directory.
    m_prev_datadir_set = gArgs.IsArgSet("-datadir");
    m_prev_datadir = gArgs.GetArg("-datadir", "");
    m_data_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_data_dir->isValid());
    gArgs.ForceSetArg("-datadir", m_data_dir->path().toStdString());
    gArgs.ClearPathCache();
}

void QmlAddressBookTests::cleanup()
{
    // A model harness points the settings at its own directory and cannot
    // put the path back (QSettings has no getter), so this class's path is
    // applied again first.
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root->path());
    QSettings().clear();
    if (m_prev_datadir_set) {
        gArgs.ForceSetArg("-datadir", m_prev_datadir);
    } else {
        gArgs.ClearForcedArg("-datadir");
    }
    gArgs.ClearPathCache();
    m_data_dir.reset();
}

void QmlAddressBookTests::listsSplitByType()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::listsSplitByType");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "one", true);
        wallet.fill(Std(2), "two", true);
        wallet.fill(Std(3), "three", false);
    });
    QCOMPARE(f.adapter.receiving()->count(), 2);
    QCOMPARE(Addresses(*f.adapter.receiving()), (QStringList{Address(1), Address(2)}));
    QCOMPARE(f.adapter.sending()->count(), 1);
    QCOMPARE(Addresses(*f.adapter.sending()), QStringList{Address(3)});
    QCOMPARE(Addresses(*f.adapter.picker()), QStringList{Address(3)});

    // The picker's search is its own.
    f.adapter.picker()->setFilterText(QStringLiteral("nothing"));
    QCOMPARE(f.adapter.picker()->count(), 0);
    QCOMPARE(f.adapter.sending()->count(), 1);

    // The table's text for a screen reader, and no role but the three.
    const AddressListModel& sending = *f.adapter.sending();
    QCOMPARE(sending.roleNames().value(AddressListModel::AccessibleTextRole), QByteArray("accessibleText"));
    const QString accessible = sending.data(sending.index(0, 0), AddressListModel::AccessibleTextRole).toString();
    QVERIFY2(accessible.contains(Address(3)) && accessible.contains(QStringLiteral("three")), qPrintable(accessible));
    QVERIFY(!sending.data(sending.index(0, 0), Qt::DisplayRole).isValid());
}

void QmlAddressBookTests::pickerReceivingIsItsOwn()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::pickerReceivingIsItsOwn");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "one", true);
        wallet.fill(Std(2), "two", true);
        wallet.fill(Std(3), "three", false);
        wallet.fill(Std(4), "four", false);
    });
    AddressListModel& list = *f.adapter.pickerReceiving();
    QCOMPARE(Addresses(list), (QStringList{Address(1), Address(2)}));

    // Its search and its order change no other list.
    list.setFilterText(QStringLiteral("two"));
    QCOMPARE(f.adapter.receiving()->count(), 2);
    QCOMPARE(f.adapter.sending()->count(), 2);
    QCOMPARE(f.adapter.picker()->count(), 2);
    QCOMPARE(Addresses(list), QStringList{Address(2)});
    list.setFilterText(QString());
    list.sortBy(0, false);
    QCOMPARE(Labels(list), (QStringList{QStringLiteral("two"), QStringLiteral("one")}));
    QCOMPARE(Labels(*f.adapter.receiving()), (QStringList{QStringLiteral("one"), QStringLiteral("two")}));
    QCOMPARE(Labels(*f.adapter.sending()), (QStringList{QStringLiteral("four"), QStringLiteral("three")}));
    QCOMPARE(Labels(*f.adapter.picker()), (QStringList{QStringLiteral("four"), QStringLiteral("three")}));

    // And theirs do not change it.
    for (AddressListModel* other : {f.adapter.receiving(), f.adapter.sending(), f.adapter.picker()}) {
        other->setFilterText(QStringLiteral("nothing"));
        other->sortBy(0, true);
    }
    QCOMPARE(Labels(list), (QStringList{QStringLiteral("two"), QStringLiteral("one")}));

    f.adapter.detach();
    QCOMPARE(list.count(), 0);
}

void QmlAddressBookTests::entryOfAnAddress()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::entryOfAnAddress");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "mine", true);
        wallet.fill(Std(2), "theirs", false);
        wallet.fill(Std(3), "", false);
    });
    // A search does not hide an entry from it.
    f.adapter.receiving()->setFilterText(QStringLiteral("nothing"));
    f.adapter.sending()->setFilterText(QStringLiteral("nothing"));
    const auto entry = [&](const QString& address) {
        const QVariantMap map = f.adapter.entry(address);
        return QStringLiteral("%1 %2 %3").arg(map.value(QStringLiteral("found")).toBool())
            .arg(map.value(QStringLiteral("receiving")).toBool()).arg(map.value(QStringLiteral("label")).toString());
    };
    QCOMPARE(entry(Address(1)), QStringLiteral("1 1 mine"));
    QCOMPARE(entry(Address(2)), QStringLiteral("1 0 theirs"));
    QCOMPARE(entry(Address(3)), QStringLiteral("1 0 "));
    QCOMPARE(entry(Address(4)), QStringLiteral("0 0 "));
    QCOMPARE(entry(QString()), QStringLiteral("0 0 "));
    f.runner.drain();
    f.adapter.detach();
    QCOMPARE(entry(Address(1)), QStringLiteral("0 0 "));
}

void QmlAddressBookTests::searchLabelAndAddress()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::searchLabelAndAddress");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "SAVINGS", true);
        wallet.fill(Std(2), "", true);
        wallet.fill(Std(3), "other", true);
    });
    AddressListModel& list = *f.adapter.receiving();
    QSignalSpy count_changed(&list, &AddressListModel::countChanged);
    QSignalSpy text_changed(&list, &AddressListModel::filterTextChanged);
    list.setFilterText(QStringLiteral("savings"));
    QCOMPARE(Addresses(list), QStringList{Address(1)});
    QCOMPARE(list.count(), 1);
    QCOMPARE(count_changed.count(), 1);
    QCOMPARE(text_changed.count(), 1);
    list.setFilterText(QStringLiteral("savings"));
    QCOMPARE(text_changed.count(), 1);

    list.setFilterText(Address(3).mid(6, 10).toLower());
    QCOMPARE(Addresses(list), QStringList{Address(3)});

    // An entry without a label is found by the text the table shows for it,
    // and its label stays empty.
    list.setFilterText(QStringLiteral("no label"));
    QCOMPARE(Addresses(list), QStringList{Address(2)});
    QCOMPARE(Labels(list), QStringList{QString()});

    list.setFilterText(QString());
    QCOMPARE(list.count(), 3);
}

void QmlAddressBookTests::sortOrders()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::sortOrders");
    // The labels are given out so that the order of the addresses is not the
    // order of the labels, in either direction.
    QStringList by_address{Address(1), Address(2), Address(3)};
    std::sort(by_address.begin(), by_address.end(), [](const QString& a, const QString& b) {
        return QString::compare(a, b, Qt::CaseInsensitive) < 0;
    });
    BookFixture f([&by_address](AddressFakeWallet& wallet) {
        wallet.fill(by_address.at(0).toStdString(), "c", true);
        wallet.fill(by_address.at(1).toStdString(), "a", true);
        wallet.fill(by_address.at(2).toStdString(), "B", true);
    });
    AddressListModel& list = *f.adapter.receiving();
    const QStringList by_label{QStringLiteral("a"), QStringLiteral("B"), QStringLiteral("c")};
    QCOMPARE(Labels(list), by_label);
    list.sortBy(0, false);
    QCOMPARE(Labels(list), (QStringList{QStringLiteral("c"), QStringLiteral("B"), QStringLiteral("a")}));
    list.sortBy(1, true);
    QCOMPARE(Addresses(list), by_address);
    // Another column changes nothing. The table itself is in ascending order.
    list.sortBy(1, false);
    const QStringList descending{by_address.at(2), by_address.at(1), by_address.at(0)};
    QCOMPARE(Addresses(list), descending);
    list.sortBy(2, true);
    QCOMPARE(Addresses(list), descending);
    QCOMPARE(list.rowOf(by_address.at(2)), 0);
    QCOMPARE(list.rowOf(Address(9)), -1);
}

void QmlAddressBookTests::listsFollowTheWallet()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::listsFollowTheWallet");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "one", false);
        wallet.fill(Std(3), "mine", true);
    });
    AddressListModel& list = *f.adapter.sending();
    QSignalSpy count_changed(&list, &AddressListModel::countChanged);

    // Changes made elsewhere, by an RPC client say.
    f.wallet.setAddressBook(Std(2), "two");
    QVERIFY2(qml_test::PumpUntil([&] { return list.count() == 2; }, qml_test::WAIT_BOUND), "the new entry is not listed");
    QCOMPARE(count_changed.count(), 1);
    f.wallet.setAddressBook(Std(2), "changed");
    QVERIFY(qml_test::PumpUntil([&] { return Labels(list).contains(QStringLiteral("changed")); }, qml_test::WAIT_BOUND));
    QCOMPARE(count_changed.count(), 1);
    f.wallet.delAddressBook(Std(1));
    QVERIFY(qml_test::PumpUntil([&] { return list.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(Addresses(list), QStringList{Address(2)});
    QCOMPARE(count_changed.count(), 2);

    QCOMPARE(f.adapter.receiving()->count(), 1);
    QCOMPARE(f.adapter.picker()->count(), 1);

    f.adapter.detach();
    QCOMPARE(list.count(), 0);
    QCOMPARE(f.adapter.receiving()->count(), 0);
    QCOMPARE(f.adapter.picker()->count(), 0);
}

void QmlAddressBookTests::newAddressNoPrompt()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::newAddressNoPrompt");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.setLockState(true, true, false);
        wallet.addKey(Std(1));
    });
    const quint64 id = f.adapter.requestNewReceiving(QStringLiteral("rent"));
    QVERIFY(id != 0);
    QVERIFY(f.adapter.busy());
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(qml_test::PumpUntil([&] { return f.finished.count() == 1 || f.prompts.count() > 0; }, qml_test::WAIT_BOUND));
    // A prompt comes after a read on the serial lane.
    QVERIFY(SerialProbe(f.runner));
    QCOMPARE(f.prompts.count(), 0);
    QCOMPARE(f.finished.count(), 1);
    QCOMPARE(f.id(0), id);
    QCOMPARE(f.outcome(0), AddressBookAdapter::Done);
    QCOMPARE(f.message(0), QString());
    QCOMPARE(f.address(0), Address(1));
    QVERIFY(!f.adapter.busy());
    QVERIFY(f.wallet.booked(Std(1)) == std::optional<std::string>("rent"));
    QCOMPARE(f.wallet.beginCalls(), 0);
    QVERIFY(f.wallet.lockState().locked);
}

void QmlAddressBookTests::emptyLabelIsBooked()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::emptyLabelIsBooked");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.addKey(Std(1)); });
    QVERIFY(f.adapter.requestNewReceiving(QString()) != 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Done);
    QCOMPARE(f.adapter.receiving()->rowOf(Address(1)), 0);
    QCOMPARE(Labels(*f.adapter.receiving()), QStringList{QString()});
}

void QmlAddressBookTests::emptyPoolPromptsOnce()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::emptyPoolPromptsOnce");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.setLockState(true, true, false); });
    const quint64 id = f.adapter.requestNewReceiving(QStringLiteral("rent"));
    QVERIFY(id != 0);
    const quint64 op = f.prompted(1);
    QVERIFY2(op != 0, "no prompt");
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.adapter.busy());
    QVERIFY(f.gate.answerUnlock(op, Pass()));
    QVERIFY(f.ended(1));
    QCOMPARE(f.id(0), id);
    QCOMPARE(f.outcome(0), AddressBookAdapter::Done);
    QCOMPARE(f.prompts.count(), 1);
    QVERIFY(Methods(f.wallet) == (std::vector<Method>{Method::Draw, Method::Begin, Method::Draw, Method::Set}));
    QVERIFY(LastKind(f.wallet) == std::optional<CapabilityKind>(CapabilityKind::Send));
    QVERIFY(f.wallet.booked(f.address(0).toStdString()) == std::optional<std::string>("rent"));
    QVERIFY(GateFree(f, 1));
    QVERIFY(f.wallet.lockState().locked);
}

void QmlAddressBookTests::stakingOnlyPrompts()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::stakingOnlyPrompts");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.setLockState(true, false, true); });
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    const quint64 op = f.prompted(1);
    QVERIFY2(op != 0, "no prompt");
    QVERIFY(f.gate.answerUnlock(op, Pass()));
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Done);
    QVERIFY(Methods(f.wallet) == (std::vector<Method>{Method::Draw, Method::Begin, Method::Draw, Method::Set}));
    QVERIFY(GateFree(f, 1));
    QVERIFY(f.wallet.lockState().unlocked_for_staking_only);
}

void QmlAddressBookTests::cancelledPrompt()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::cancelledPrompt");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.setLockState(true, true, false); });
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    const quint64 op = f.prompted(1);
    QVERIFY(op != 0);
    QVERIFY(f.gate.cancelUnlock(op));
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Cancelled);
    QCOMPARE(f.message(0), QString());
    QVERIFY(f.wallet.book().empty());

    f.wallet.addKey(Std(1));
    QVERIFY2(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0, "the next request was refused");
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Done);
    QVERIFY(!f.adapter.busy());
}

void QmlAddressBookTests::failedDrawUnlocked()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::failedDrawUnlocked");
    BookFixture f;
    f.wallet.failDraws = true;
    const int reads = f.wallet.lockStateCalls();
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Failed);
    QCOMPARE(f.message(0), KeyText());
    QVERIFY(f.wallet.book().empty());
    QCOMPARE(f.prompts.count(), 0);
    QCOMPARE(f.wallet.lockStateCalls() - reads, 1);
}

void QmlAddressBookTests::busyGate()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::busyGate");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.setLockState(true, true, false); });

    // Another operation holds the gate, with a Send capability that would let
    // the draw through.
    quint64 granted = 0;
    const quint64 op = f.gate.begin(
        CapabilityKind::Send, [&granted](quint64 id) { granted = id; }, [](quint64, WalletOpGate::Result) {});
    QVERIFY(op != 0);
    QCOMPARE(f.prompted(1), op);
    QVERIFY(f.gate.answerUnlock(op, Pass()));
    QVERIFY(qml_test::PumpUntil([&] { return granted == op; }, qml_test::WAIT_BOUND));
    QVERIFY(f.wallet.capability() == std::optional<CapabilityKind>(CapabilityKind::Send));
    const quint64 id = f.adapter.requestNewReceiving(QStringLiteral("rent"));
    QVERIFY(id != 0);
    // Never inside the request: the caller has no id to match it with yet.
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.adapter.busy());
    QVERIFY(f.ended(1));
    QCOMPARE(f.wallet.addressCalls(Method::Draw), 0);
    QCOMPARE(f.outcome(0), AddressBookAdapter::Busy);
    QCOMPARE(f.message(0), BusyText());
    f.gate.end(op);
    QVERIFY(GateFree(f, 1));

    // The security adapter holds the prompt: the draw finds the pool empty and
    // cannot ask.
    WalletPromptLatch& latch = f.provider.walletPromptLatch();
    QVERIFY(latch.tryAcquire(Owner::Security));
    qml_test::ScopeExit release([&latch] { latch.release(Owner::Security); });
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Busy);
    QCOMPARE(f.message(1), BusyText());
    QVERIFY(f.wallet.book().empty());

    // With a key in the pool it needs no prompt.
    f.wallet.addKey(Std(1));
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    QVERIFY(f.ended(3));
    QCOMPARE(f.outcome(2), AddressBookAdapter::Done);
    QCOMPARE(f.prompts.count(), 1);
}

void QmlAddressBookTests::labelEditPersists()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::labelEditPersists");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.fill(Std(1), "old", true); });
    QVERIFY(f.adapter.requestEdit(Address(1), QStringLiteral("new"), Address(1)) != 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Done);
    QCOMPARE(f.address(0), Address(1));
    const auto writes = Writes(f.wallet);
    QCOMPARE(writes.size(), std::size_t(1));
    QVERIFY(writes.at(0).method == Method::Set);
    QCOMPARE(writes.at(0).address, Std(1));
    QCOMPARE(writes.at(0).label, std::string("new"));
    QVERIFY(qml_test::PumpUntil([&] { return Labels(*f.adapter.receiving()) == QStringList{QStringLiteral("new")}; }, qml_test::WAIT_BOUND));

    // A slot of the answer can make the next request.
    quint64 next = 0;
    bool asked = false;
    QObject context;
    QObject::connect(&f.adapter, &AddressBookAdapter::finished, &context, [&f, &next, &asked] {
        if (asked) return;
        asked = true;
        next = f.adapter.requestNewSending(QStringLiteral("two"), Address(2));
    });
    QVERIFY(f.adapter.requestEdit(Address(1), QStringLiteral("newer"), Address(1)) != 0);
    QVERIFY(f.ended(3));
    QVERIFY(next != 0);
    QCOMPARE(f.id(2), next);
    QCOMPARE(f.outcome(2), AddressBookAdapter::Done);
}

void QmlAddressBookTests::sameLabelNoCall()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::sameLabelNoCall");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "old", false);
        wallet.fill(Std(2), "", false);
    });
    const std::size_t before = f.wallet.addressLog().size();
    const quint64 id = f.adapter.requestEdit(Address(1), QStringLiteral("old"), Address(1));
    QVERIFY(id != 0);
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.wallet.addressLog().size(), before);
    QCOMPARE(f.id(0), id);
    QCOMPARE(f.outcome(0), AddressBookAdapter::Unchanged);
    QCOMPARE(f.message(0), QString());

    // An empty label is the same as none. Nobody waits for the answer, and it
    // is no failure to tell.
    QSignalSpy unattended(&f.adapter, &AddressBookAdapter::failedUnattended);
    const quint64 second = f.adapter.requestEdit(Address(2), QString(), Address(2));
    QVERIFY(second != 0);
    f.adapter.abandon(second);
    QVERIFY(f.ended(2));
    QCOMPARE(f.wallet.addressLog().size(), before);
    QCOMPARE(f.outcome(1), AddressBookAdapter::Unchanged);
    QCOMPARE(unattended.count(), 0);
}

void QmlAddressBookTests::editSendingAddress()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::editSendingAddress");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.fill(Std(1), "old", false); });
    // The decoder itself skips a space, but not a zero-width one.
    const QString pasted = QStringLiteral(" ") + Address(2) + QChar(0x200B);
    QVERIFY(f.adapter.requestEdit(Address(1), QStringLiteral("new"), pasted) != 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Done);
    QCOMPARE(f.address(0), Address(2));
    const auto writes = Writes(f.wallet);
    QCOMPARE(writes.size(), std::size_t(2));
    QVERIFY2(writes.at(0).method == Method::Set, "the old entry was deleted first");
    QCOMPARE(writes.at(0).address, Std(2));
    QCOMPARE(writes.at(0).label, std::string("new"));
    QVERIFY(writes.at(1).method == Method::Delete);
    QCOMPARE(writes.at(1).address, Std(1));
    QVERIFY(qml_test::PumpUntil([&] { return Addresses(*f.adapter.sending()) == QStringList{Address(2)}; }, qml_test::WAIT_BOUND));
    QCOMPARE(f.finished.count(), 1);
}

void QmlAddressBookTests::editRefusals()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::editRefusals");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "mine", true);
        wallet.fill(Std(2), "theirs", false);
        wallet.fill(Std(3), "third", false);
    });
    const AddressFakeWallet::Book before = f.wallet.book();
    const QString typo = QStringLiteral("notAnAddress");
    QSignalSpy unattended(&f.adapter, &AddressBookAdapter::failedUnattended);

    QVERIFY(f.adapter.requestEdit(Address(1), QStringLiteral("mine"), Address(4)) != 0);
    // Never inside the request: the caller has no id to match it with yet.
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Failed);
    QCOMPARE(f.message(0), ReceivingText());

    QVERIFY(f.adapter.requestEdit(Address(5), QStringLiteral("x"), Address(5)) != 0);
    QCOMPARE(f.finished.count(), 1);
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Failed);
    QCOMPARE(f.message(1), GoneText());

    QVERIFY(f.adapter.requestEdit(Address(2), QStringLiteral("theirs"), typo) != 0);
    QCOMPARE(f.finished.count(), 2);
    QVERIFY(f.ended(3));
    QCOMPARE(f.outcome(2), AddressBookAdapter::Invalid);
    QCOMPARE(f.message(2), InvalidText(typo));

    QVERIFY(f.adapter.requestEdit(Address(2), QStringLiteral("theirs"), Address(3)) != 0);
    QVERIFY(f.ended(4));
    QVERIFY(f.wallet.book() == before);
    QCOMPARE(f.outcome(3), AddressBookAdapter::Duplicate);
    QCOMPARE(f.message(3), DuplicateText(Address(3)));
    QCOMPARE(f.address(3), Address(3));
    QVERIFY(Writes(f.wallet).empty());
    // The caller waits for each answer, so none is told apart.
    QCOMPARE(unattended.count(), 0);
}

void QmlAddressBookTests::newSendingRefusals()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::newSendingRefusals");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.fill(Std(1), "one", false); });
    const QString typo = QStringLiteral("notAnAddress");
    QVERIFY(f.adapter.requestNewSending(QStringLiteral("x"), typo) != 0);
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Invalid);
    QCOMPARE(f.message(0), InvalidText(typo));

    QVERIFY(f.adapter.requestNewSending(QStringLiteral("x"), Address(1)) != 0);
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Duplicate);
    QCOMPARE(f.message(1), DuplicateText(Address(1)));
    QVERIFY(f.wallet.booked(Std(1)) == std::optional<std::string>("one"));

    // As pasted from a web page: spaces, a zero-width space and a byte order
    // mark around it, and a line break in it.
    const QString pasted = QStringLiteral("  ") + QChar(0x200B) + Address(2).left(12) + QChar(0x000A) +
                           Address(2).mid(12) + QChar(0xFEFF) + QStringLiteral(" ");
    QVERIFY(f.adapter.requestNewSending(QStringLiteral("two"), pasted) != 0);
    QVERIFY(f.ended(3));
    QCOMPARE(f.outcome(2), AddressBookAdapter::Done);
    QCOMPARE(f.address(2), Address(2));
    QVERIFY(f.wallet.booked(Std(2)) == std::optional<std::string>("two"));
}

void QmlAddressBookTests::addExisting()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::addExisting");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "one", true);
        wallet.addUnbooked(Std(2));
    });
    QVERIFY(f.adapter.requestAddExisting(QStringLiteral("x"), Address(3)) != 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::NotMine);
    QCOMPARE(f.message(0), NotMineText(Address(3)));

    QVERIFY(f.adapter.requestAddExisting(QStringLiteral("x"), Address(1)) != 0);
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Duplicate);
    QCOMPARE(f.message(1), DuplicateText(Address(1)));

    QVERIFY(f.adapter.requestAddExisting(QStringLiteral("two"), Address(2)) != 0);
    QVERIFY(f.ended(3));
    QCOMPARE(f.outcome(2), AddressBookAdapter::Done);
    QVERIFY(f.wallet.book() == (AddressFakeWallet::Book{{Std(1), "one"}, {Std(2), "two"}}));

    const QString typo = QStringLiteral("notAnAddress");
    QVERIFY(f.adapter.requestAddExisting(QStringLiteral("x"), typo) != 0);
    QCOMPARE(f.finished.count(), 3);
    QVERIFY(f.ended(4));
    QCOMPARE(f.outcome(3), AddressBookAdapter::Invalid);
    QCOMPARE(f.message(3), InvalidText(typo));
}

void QmlAddressBookTests::deleteSendingOnly()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::deleteSendingOnly");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "mine", true);
        wallet.fill(Std(2), "theirs", false);
    });
    QSignalSpy unattended(&f.adapter, &AddressBookAdapter::failedUnattended);
    QVERIFY(f.adapter.requestDelete(Address(1)) != 0);
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.ended(1));
    QCOMPARE(f.wallet.addressCalls(Method::Delete), 0);
    QCOMPARE(f.outcome(0), AddressBookAdapter::Failed);
    QCOMPARE(f.message(0), ReceivingText());
    // Nobody waits for a delete, so its failure is told apart.
    QCOMPARE(unattended.count(), 1);
    QCOMPARE(unattended.at(0).at(0).toString(), QCoreApplication::translate("AddressBookPage", "Address Book"));
    QCOMPARE(unattended.at(0).at(1).toString(), ReceivingText());

    QVERIFY(f.adapter.requestDelete(Address(2)) != 0);
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Done);
    QVERIFY(f.wallet.book() == (AddressFakeWallet::Book{{Std(1), "mine"}}));
    QVERIFY(qml_test::PumpUntil([&] { return f.adapter.sending()->count() == 0; }, qml_test::WAIT_BOUND));
    QCOMPARE(unattended.count(), 1);

    // An entry that has gone.
    QVERIFY(f.adapter.requestDelete(Address(2)) != 0);
    QCOMPARE(f.finished.count(), 2);
    QVERIFY(f.ended(3));
    QCOMPARE(f.wallet.addressCalls(Method::Delete), 1);
    QCOMPARE(f.outcome(2), AddressBookAdapter::Failed);
    QCOMPARE(f.message(2), GoneText());
    QCOMPARE(unattended.count(), 2);
    QCOMPARE(unattended.at(1).at(1).toString(), GoneText());
}

void QmlAddressBookTests::unbookedOffTheGuiThread()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::unbookedOffTheGuiThread");
    QStringList sorted{Address(1), Address(2), Address(3)};
    sorted.sort();
    BookFixture f([&sorted](AddressFakeWallet& wallet) {
        wallet.addUnbooked(sorted.at(2).toStdString());
        wallet.addUnbooked(sorted.at(0).toStdString());
        wallet.addUnbooked(sorted.at(1).toStdString());
    });
    qt_test::FakeLatch latch;
    qml_test::ScopeExit open([&latch] { latch.open = true; });
    f.wallet.m_unbooked_latch = &latch;
    QSignalSpy ready(&f.adapter, &AddressBookAdapter::unbookedReady);

    const quint64 id = f.adapter.requestUnbooked();
    QVERIFY(id != 0);
    // It is no change, so it does not hold one up.
    QVERIFY(!f.adapter.busy());
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Unbooked) == 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(SerialProbe(f.runner), "the read holds up the serial lane");
    QCOMPARE(ready.count(), 0);

    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return ready.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(ready.at(0).at(0).toULongLong(), id);
    QCOMPARE(ready.at(0).at(1).toStringList(), sorted);
    for (const auto& call : f.wallet.addressLog()) {
        QVERIFY(call.thread != std::this_thread::get_id());
    }

    // A read that ends after the detach gives no answer.
    latch.open = false;
    QVERIFY(f.adapter.requestUnbooked() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Unbooked) == 2; }, qml_test::WAIT_BOUND));
    f.adapter.detach();
    latch.open = true;
    ReapPool();
    qml_test::PumpFor(50ms);
    QCOMPARE(ready.count(), 1);
    QCOMPARE(f.finished.count(), 0);
}

void QmlAddressBookTests::threadsOfTheCalls()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::threadsOfTheCalls");
    BookFixture f([](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "mine", true);
        wallet.fill(Std(2), "theirs", false);
        wallet.addUnbooked(Std(3));
        wallet.addKey(Std(4));
    });
    const std::size_t before = f.wallet.addressLog().size();
    QSignalSpy ready(&f.adapter, &AddressBookAdapter::unbookedReady);
    const std::vector<std::function<quint64()>> requests{
        [&f] { return f.adapter.requestNewReceiving(QStringLiteral("new")); },
        [&f] { return f.adapter.requestAddExisting(QStringLiteral("existing"), Address(3)); },
        [&f] { return f.adapter.requestNewSending(QStringLiteral("friend"), Address(5)); },
        [&f] { return f.adapter.requestEdit(Address(1), QStringLiteral("label"), Address(1)); },
        [&f] { return f.adapter.requestEdit(Address(2), QStringLiteral("theirs"), Address(6)); },
        [&f] { return f.adapter.requestDelete(Address(5)); },
    };
    int ended = 0;
    for (const auto& request : requests) {
        QVERIFY(request() != 0);
        QVERIFY(f.ended(++ended));
        QCOMPARE(f.outcome(ended - 1), AddressBookAdapter::Done);
        // The next request finds its entry in the table.
        QVERIFY(qml_test::PumpUntil([&] {
            return f.adapter.receiving()->rowCount() + f.adapter.sending()->rowCount() == int(f.wallet.book().size());
        }, qml_test::WAIT_BOUND));
    }
    QVERIFY(f.adapter.requestUnbooked() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return ready.count() == 1; }, qml_test::WAIT_BOUND));

    // The wallet model reads the label again on the GUI thread at each
    // notification, as it does under Widgets; no other address call is made
    // there.
    const auto on_gui_thread = [&f, before](bool labels) {
        int count = 0;
        for (const auto& call : CallsFrom(f.wallet, before)) {
            if (call.thread == std::this_thread::get_id() && (call.method == Method::Label) == labels) ++count;
        }
        return count;
    };
    QCOMPARE(on_gui_thread(false), 0);
    QVERIFY(qml_test::PumpUntil([&] { return on_gui_thread(true) >= f.wallet.bookChanges(); }, qml_test::WAIT_BOUND));
    QCOMPARE(on_gui_thread(true), f.wallet.bookChanges());
}

void QmlAddressBookTests::textsAreWidgets()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::textsAreWidgets");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.fill(Std(1), "one", true); });
    f.wallet.failDraws = true;
    MarkingTranslator translator({QStringLiteral("EditAddressDialog"), QStringLiteral("AddressBookAdapter"),
                                  QStringLiteral("SendCoinsDialog"), QStringLiteral("AddressBookPage")});
    QVERIFY(QCoreApplication::installTranslator(&translator));
    qml_test::ScopeExit remove([&translator] { QCoreApplication::removeTranslator(&translator); });

    QVERIFY(f.adapter.requestNewSending(QString(), QStringLiteral("notAnAddress")) != 0);
    QVERIFY(f.ended(1));
    QVERIFY(f.adapter.requestNewSending(QString(), Address(1)) != 0);
    QVERIFY(f.ended(2));
    QVERIFY(f.adapter.requestAddExisting(QString(), Address(2)) != 0);
    QVERIFY(f.ended(3));
    QVERIFY(f.adapter.requestNewReceiving(QString()) != 0);
    QVERIFY(f.ended(4));
    const std::vector<Outcome> outcomes{AddressBookAdapter::Invalid, AddressBookAdapter::Duplicate,
                                        AddressBookAdapter::NotMine, AddressBookAdapter::Failed};
    for (int i = 0; i < 4; ++i) {
        QCOMPARE(f.outcome(i), outcomes.at(i));
        QVERIFY2(f.message(i).startsWith(QStringLiteral("[EditAddressDialog] ")), qPrintable(f.message(i)));
    }

    // The adapter's own texts, and the title of a failure nobody waits for.
    QSignalSpy unattended(&f.adapter, &AddressBookAdapter::failedUnattended);
    QVERIFY(f.adapter.requestEdit(Address(3), QString(), Address(3)) != 0);
    QVERIFY(f.ended(5));
    QVERIFY2(f.message(4).startsWith(QStringLiteral("[AddressBookAdapter] ")), qPrintable(f.message(4)));
    QVERIFY(f.adapter.requestDelete(Address(1)) != 0);
    QVERIFY(f.ended(6));
    QVERIFY2(f.message(5).startsWith(QStringLiteral("[AddressBookAdapter] ")), qPrintable(f.message(5)));
    QCOMPARE(unattended.count(), 1);
    QCOMPARE(unattended.at(0).at(0).toString(), QStringLiteral("[AddressBookPage] Address Book"));

    // Another operation holds the gate.
    quint64 granted = 0;
    const quint64 op = f.gate.begin(
        CapabilityKind::Send, [&granted](quint64 id) { granted = id; }, [](quint64, WalletOpGate::Result) {});
    QVERIFY(op != 0);
    QVERIFY(qml_test::PumpUntil([&] { return granted == op; }, qml_test::WAIT_BOUND));
    QVERIFY(f.adapter.requestNewReceiving(QString()) != 0);
    QVERIFY(f.ended(7));
    QCOMPARE(f.outcome(6), AddressBookAdapter::Busy);
    QVERIFY2(f.message(6).startsWith(QStringLiteral("[SendCoinsDialog] ")), qPrintable(f.message(6)));
    f.gate.end(op);
}

void QmlAddressBookTests::deadBeforeAndAfter()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::deadBeforeAndAfter");
    // A provider that was never attached.
    {
        qml_test::QueuingFrontEnd frontend;
        QmlProvider provider(frontend);
        AddressBookAdapter& adapter = provider.addressBook();
        adapter.detach();
        QCOMPARE(adapter.requestNewReceiving(QString()), quint64(0));
        QCOMPARE(adapter.requestAddExisting(QString(), Address(1)), quint64(0));
        QCOMPARE(adapter.requestNewSending(QString(), Address(1)), quint64(0));
        QCOMPARE(adapter.requestEdit(Address(1), QString(), Address(1)), quint64(0));
        QCOMPARE(adapter.requestDelete(Address(1)), quint64(0));
        QCOMPARE(adapter.requestUnbooked(), quint64(0));
        adapter.abandon(1);
        QVERIFY(!adapter.busy());
        QCOMPARE(adapter.receiving()->count(), 0);
    }

    BookFixture f;
    qt_test::FakeLatch first_latch;
    qt_test::FakeLatch second_latch;
    qml_test::ScopeExit open([&] {
        first_latch.open = true;
        second_latch.open = true;
    });
    f.wallet.m_set_latch = &first_latch;
    QVERIFY(f.adapter.requestNewSending(QStringLiteral("one"), Address(1)) != 0);
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Set) == 1; }, qml_test::WAIT_BOUND));
    // One change at a time.
    QCOMPARE(f.adapter.requestNewSending(QStringLiteral("two"), Address(2)), quint64(0));

    f.adapter.detach();
    QVERIFY(!f.adapter.busy());
    f.adapter.attach(f.model, f.runner);
    f.wallet.m_set_latch = &second_latch;
    const quint64 id = f.adapter.requestNewSending(QStringLiteral("two"), Address(2));
    QVERIFY(id != 0);

    // The first call's delivery is queued before the second call starts.
    first_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Set) == 2; }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(50ms);
    QCOMPARE(f.finished.count(), 0);
    QVERIFY(f.adapter.busy());

    second_latch.open = true;
    QVERIFY(f.ended(1));
    QCOMPARE(f.id(0), id);

    // Nor does a refusal that was on its way at the detach end the next one.
    QVERIFY(f.adapter.requestNewSending(QString(), QStringLiteral("notAnAddress")) != 0);
    f.adapter.detach();
    f.adapter.attach(f.model, f.runner);
    first_latch.open = false;
    f.wallet.m_set_latch = &first_latch;
    const quint64 third = f.adapter.requestNewSending(QStringLiteral("three"), Address(3));
    QVERIFY(third != 0);
    qml_test::PumpFor(50ms);
    QCOMPARE(f.finished.count(), 1);
    QVERIFY(f.adapter.busy());
    first_latch.open = true;
    QVERIFY(f.ended(2));
    QCOMPARE(f.id(1), third);

    // A runner that has closed, as at quit, takes no request, and none stays
    // open.
    f.runner.drain();
    QCOMPARE(f.adapter.requestNewSending(QStringLiteral("four"), Address(4)), quint64(0));
    QVERIFY(!f.adapter.busy());
    QCOMPARE(f.adapter.requestNewReceiving(QString()), quint64(0));
    QVERIFY(!f.adapter.busy());
    QCOMPARE(f.adapter.requestAddExisting(QStringLiteral("four"), Address(4)), quint64(0));
    QVERIFY(!f.adapter.busy());
    QCOMPARE(f.adapter.requestEdit(Address(1), QStringLiteral("changed"), Address(1)), quint64(0));
    QVERIFY(!f.adapter.busy());
    QCOMPARE(f.adapter.requestDelete(Address(1)), quint64(0));
    QVERIFY(!f.adapter.busy());
    QCOMPARE(f.adapter.requestUnbooked(), quint64(0));
}

void QmlAddressBookTests::secondDrawFails()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::secondDrawFails");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.setLockState(true, true, false); });
    f.wallet.failDraws = true;
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    quint64 op = f.prompted(1);
    QVERIFY(op != 0);
    QVERIFY(f.gate.answerUnlock(op, Pass()));
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(0), AddressBookAdapter::Failed);
    QCOMPARE(f.message(0), KeyText());
    QCOMPARE(f.wallet.addressCalls(Method::Draw), 2);
    QVERIFY(f.wallet.book().empty());
    QVERIFY2(!f.gate.busy(), "the wallet operation stays open");
    QVERIFY(GateFree(f, 1));

    f.wallet.failDraws = false;
    QVERIFY(f.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
    op = f.prompted(2);
    QVERIFY(op != 0);
    QVERIFY(f.gate.answerUnlock(op, Pass()));
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Done);
    QVERIFY(GateFree(f, 2));

    // The dialog closed while the prompt is open: the passphrase still counts,
    // and the failure is told all the same.
    f.wallet.failDraws = true;
    QSignalSpy unattended(&f.adapter, &AddressBookAdapter::failedUnattended);
    const quint64 id = f.adapter.requestNewReceiving(QStringLiteral("rent"));
    QVERIFY(id != 0);
    op = f.prompted(3);
    QVERIFY(op != 0);
    f.adapter.abandon(id);
    QCOMPARE(f.finished.count(), 2);
    QVERIFY(f.gate.answerUnlock(op, Pass()));
    QVERIFY(f.ended(3));
    QCOMPARE(f.outcome(2), AddressBookAdapter::Failed);
    QCOMPARE(unattended.count(), 1);
    QCOMPARE(unattended.at(0).at(1).toString(), KeyText());
    QVERIFY(GateFree(f, 3));
}

void QmlAddressBookTests::abandonBeforeThePrompt()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::abandonBeforeThePrompt");
    BookFixture f([](AddressFakeWallet& wallet) { wallet.setLockState(true, true, false); });
    qt_test::FakeLatch latch;
    qml_test::ScopeExit open([&latch] { latch.open = true; });
    f.wallet.m_draw_latch = &latch;
    QSignalSpy unattended(&f.adapter, &AddressBookAdapter::failedUnattended);
    const quint64 id = f.adapter.requestNewReceiving(QStringLiteral("rent"));
    QVERIFY(id != 0);
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.addressCalls(Method::Draw) == 1; }, qml_test::WAIT_BOUND));
    f.adapter.abandon(id);
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return f.finished.count() == 1 || f.prompts.count() > 0; }, qml_test::WAIT_BOUND));
    QCOMPARE(f.prompts.count(), 0);
    QCOMPARE(f.outcome(0), AddressBookAdapter::Cancelled);
    QVERIFY(!f.adapter.busy());
    QVERIFY(!f.gate.busy());
    // A cancelled request is no failure to tell.
    QCOMPARE(unattended.count(), 0);

    // Another id leaves the open request as it is.
    const quint64 second = f.adapter.requestNewReceiving(QStringLiteral("rent"));
    QVERIFY(second != 0);
    f.adapter.abandon(second + 1);
    const quint64 op = f.prompted(1);
    QVERIFY2(op != 0, "no prompt");
    QVERIFY(f.gate.cancelUnlock(op));
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(1), AddressBookAdapter::Cancelled);
}

void QmlAddressBookTests::queuedChangesAreMade()
{
    qml_test::Watchdog watchdog("QmlAddressBookTests::queuedChangesAreMade");
    const Fill three = [](AddressFakeWallet& wallet) {
        wallet.fill(Std(1), "mine", true);
        wallet.fill(Std(2), "theirs", false);
        wallet.addUnbooked(Std(3));
    };
    const std::thread::id gui_thread = std::this_thread::get_id();

    // Made once at the quit, for each change that needs no key.
    struct Case {
        const char* name;
        std::function<quint64(AddressBookAdapter&)> request;
        AddressFakeWallet::Book book;
        std::vector<Method> writes;
    };
    const std::vector<Case> cases{
        {"an existing address",
         [](AddressBookAdapter& a) { return a.requestAddExisting(QStringLiteral("three"), Address(3)); },
         {{Std(1), "mine"}, {Std(2), "theirs"}, {Std(3), "three"}},
         {Method::Set}},
        {"a new favourite",
         [](AddressBookAdapter& a) { return a.requestNewSending(QStringLiteral("four"), Address(4)); },
         {{Std(1), "mine"}, {Std(2), "theirs"}, {Std(4), "four"}},
         {Method::Set}},
        {"a label",
         [](AddressBookAdapter& a) { return a.requestEdit(Address(1), QStringLiteral("label"), Address(1)); },
         {{Std(1), "label"}, {Std(2), "theirs"}},
         {Method::Set}},
        {"a changed address",
         [](AddressBookAdapter& a) { return a.requestEdit(Address(2), QStringLiteral("theirs"), Address(4)); },
         {{Std(1), "mine"}, {Std(4), "theirs"}},
         {Method::Set, Method::Delete}},
        {"a delete",
         [](AddressBookAdapter& a) { return a.requestDelete(Address(2)); },
         {{Std(1), "mine"}},
         {Method::Delete}},
    };
    for (const Case& change : cases) {
        QuitFixture q(three);
        QVERIFY2(q.holdLane(), change.name);
        QVERIFY2(change.request(q.adapter) != 0, change.name);
        OpenWhenClosed helper(q.fe.callRunner(), q.latch);
        q.fe.detachModels();
        helper.join();
        // The lane is closed: only a queued call could still bring something.
        qml_test::PumpFor(50ms);
        QVERIFY2(q.wallet.book() == change.book, change.name);
        std::vector<Method> methods;
        for (const auto& write : Writes(q.wallet)) {
            methods.push_back(write.method);
            QVERIFY2(write.thread == gui_thread, change.name);
        }
        QVERIFY2(methods == change.writes, change.name);
        QVERIFY2(q.finished.count() == 0, change.name);
        QVERIFY2(q.unattended.count() == 0, change.name);
        QVERIFY2(q.prompts.count() == 0, change.name);
    }

    // The wallet refuses the queued change, since the address was booked in the
    // meantime: that entry stays, and only the log tells.
    {
        qml_test::LogCapture capture;
        QuitFixture q(three);
        QVERIFY(q.holdLane());
        QVERIFY(q.adapter.requestNewSending(QStringLiteral("four"), Address(4)) != 0);
        q.wallet.fill(Std(4), "rpc", false);
        OpenWhenClosed helper(q.fe.callRunner(), q.latch);
        q.fe.detachModels();
        helper.join();
        qml_test::PumpFor(50ms);
        QVERIFY(Writes(q.wallet).empty());
        QVERIFY(q.wallet.booked(Std(4)) == std::optional<std::string>("rpc"));
        QCOMPARE(capture.count("the wallet refused a change that was queued at quit"), 1);
        QCOMPARE(q.finished.count(), 0);
        QCOMPARE(q.unattended.count(), 0);
        QVERIFY(!q.adapter.busy());
    }

    // Not made twice: the change runs when the quit comes.
    {
        QuitFixture q(three);
        q.wallet.m_set_latch = &q.latch;
        QVERIFY(q.adapter.requestEdit(Address(1), QStringLiteral("label"), Address(1)) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return q.wallet.addressCalls(Method::Set) == 1; }, qml_test::WAIT_BOUND));
        OpenWhenClosed helper(q.fe.callRunner(), q.latch);
        q.fe.detachModels();
        helper.join();
        const auto writes = Writes(q.wallet);
        QCOMPARE(writes.size(), std::size_t(1));
        QVERIFY(writes.at(0).thread != gui_thread);
        QVERIFY(q.wallet.booked(Std(1)) == std::optional<std::string>("label"));
    }

    // The connection is gone, at the first write and then at the second. The
    // adapter's detach is called by itself, so that a throw can only be its own.
    for (const Method lost : {Method::Set, Method::Delete}) {
        QuitFixture q(three);
        q.wallet.setAddressThrow(lost, "IPC client method called after disconnect.");
        QVERIFY(q.holdLane());
        QVERIFY(q.adapter.requestEdit(Address(2), QStringLiteral("theirs"), Address(4)) != 0);
        OpenWhenClosed helper(q.fe.callRunner(), q.latch);
        q.fe.callRunner().drain();
        helper.join();
        bool caught = false;
        try {
            q.adapter.detach();
        } catch (...) {
            caught = true;
        }
        QVERIFY2(!caught, "the detach threw");
        QVERIFY2(q.wallet.booked(Std(2)) == std::optional<std::string>("theirs"), "the old entry is lost");
        QCOMPARE(q.wallet.addressCalls(Method::Set), 1);
        if (lost == Method::Set) {
            QCOMPARE(q.wallet.addressCalls(Method::Delete), 0);
        } else {
            QVERIFY2(q.wallet.booked(Std(4)) == std::optional<std::string>("theirs"), "the new entry is not there");
        }
        QVERIFY(!q.adapter.busy());
    }

    // A new receiving address is not made at the quit: it could need the
    // passphrase.
    {
        QuitFixture q([&three](AddressFakeWallet& wallet) {
            three(wallet);
            wallet.addKey(Std(5));
        });
        const AddressFakeWallet::Book before = q.wallet.book();
        QVERIFY(q.holdLane());
        QVERIFY(q.adapter.requestNewReceiving(QStringLiteral("rent")) != 0);
        OpenWhenClosed helper(q.fe.callRunner(), q.latch);
        q.fe.detachModels();
        helper.join();
        qml_test::PumpFor(50ms);
        QCOMPARE(q.wallet.addressCalls(Method::Draw), 0);
        QCOMPARE(q.wallet.beginCalls(), 0);
        QVERIFY(q.wallet.book() == before);
        QCOMPARE(q.finished.count(), 0);
        QCOMPARE(q.unattended.count(), 0);
        QCOMPARE(q.prompts.count(), 0);
    }
}
