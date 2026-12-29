// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/walletmodeltests.h"

#include "chainparams.h"
#include "interfaces/wallet_coin_channel.h"
#include "interfaces/wallet_coin_source.h"
#include "key_io.h"
#include "qt/addresstablemodel.h"
#include "qt/coinselectionmodel.h"
#include "qt/editaddressdialog.h"
#include "qt/guiipcworker.h"
#include "qt/optionsmodel.h"
#include "qt/test/interfacefakes.h"
#include "qt/walletmodel.h"
#include "util.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>

#include <chrono>
#include <future>
#include <memory>
#include <thread>

namespace {

//! A WalletModel over fakes, its coin source a FakeCoinSource. The model can be
//! destroyed before the rest.
struct ModelOverFakeCoins
{
    qt_test::FakeWallet wallet;
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager sidestakes;
    OptionsModel options{node, sidestakes};
    qt_test::FakeWalletTxSource tx_source;
    qt_test::FakeCoinSource coin_source;
    std::unique_ptr<WalletModel> model{std::make_unique<WalletModel>(wallet, tx_source, coin_source, &options)};

    ~ModelOverFakeCoins()
    {
        // A held scan is let go, so the model's destruction does not wait it out.
        coin_source.m_release = true;
    }
};

//! The thread \p worker runs its jobs on.
std::thread::id ThreadOf(GuiIpcWorker& worker)
{
    std::thread::id id;
    const std::future<void> done = worker.Post([&id] { id = std::this_thread::get_id(); });
    if (!done.valid() || done.wait_for(std::chrono::seconds{10}) != std::future_status::ready) return {};
    return id;
}

} // namespace

void WalletModelTests::initTestCase()
{
    // OptionsModel reads QSettings. Redirected as OptionsModelTests does, so a
    // run cannot reach or leave anything in a real store.
    m_prev_organization = QCoreApplication::organizationName();
    m_prev_application = QCoreApplication::applicationName();
    m_prev_format = QSettings::defaultFormat();

    m_settings_root = std::make_unique<QTemporaryDir>();
    QVERIFY(m_settings_root->isValid());

    QCoreApplication::setOrganizationName("GridcoinTest");
    QCoreApplication::setApplicationName("walletmodeltests");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings_root->path());
}

void WalletModelTests::cleanupTestCase()
{
    QSettings::setDefaultFormat(m_prev_format);
    QCoreApplication::setOrganizationName(m_prev_organization);
    QCoreApplication::setApplicationName(m_prev_application);
    m_settings_root.reset();
}

void WalletModelTests::init()
{
    // A temporary datadir, so that nothing reached through the options model
    // creates the default one on the host.
    m_data_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_data_dir->isValid());
    gArgs.ForceSetArg("-datadir", m_data_dir->path().toStdString());
    gArgs.ClearPathCache();
}

void WalletModelTests::cleanup()
{
    QSettings().clear();
    gArgs.ForceSetArg("-datadir", "");
    gArgs.ClearPathCache();
    m_data_dir.reset();
}

// The wallet scan runs on the process's coin-load worker, and its completion
// is announced on the GUI thread.
void WalletModelTests::coinLoadRunsOnTheCoinLoadWorker()
{
    // Before the model, as in main(), so that it outlives the model.
    GuiIpcWorker worker(GuiIpcWorker::Role::CoinLoad);

    // Asked first, so that the worker's thread is running before the scan
    // starts: an id is unique only among threads alive at the same time.
    const std::thread::id worker_thread = ThreadOf(worker);
    QVERIFY(worker_thread != std::thread::id{});
    QVERIFY(worker_thread != std::this_thread::get_id());

    ModelOverFakeCoins fixture;

    QSignalSpy finished(fixture.model.get(), &WalletModel::coinSourceLoadFinished);
    QSignalSpy failed(fixture.model.get(), &WalletModel::coinSourceLoadFailed);

    fixture.model->ensureCoinSourceLoaded();

    QVERIFY(finished.wait(10000));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(failed.count(), 0);
    QVERIFY(fixture.model->isCoinSourceLoaded());
    QCOMPARE(fixture.coin_source.m_reloads.load(), 1);
    QVERIFY(fixture.coin_source.m_reload_thread.load() == worker_thread);
}

// A scan that throws, as one across IPC does when the core drops the
// connection, ends nothing but itself: the failure is reported on the GUI
// thread, nothing is marked loaded, and the next request scans again.
void WalletModelTests::coinLoadFailureIsContainedAndReported()
{
    GuiIpcWorker worker(GuiIpcWorker::Role::CoinLoad);
    ModelOverFakeCoins fixture;
    fixture.coin_source.m_throw = true;

    QSignalSpy finished(fixture.model.get(), &WalletModel::coinSourceLoadFinished);
    QSignalSpy failed(fixture.model.get(), &WalletModel::coinSourceLoadFailed);

    fixture.model->ensureCoinSourceLoaded();

    QVERIFY(failed.wait(10000));
    QCOMPARE(failed.count(), 1);
    const QString message = failed.at(0).at(0).toString();
    QVERIFY2(message.contains("the core dropped the connection"), qPrintable(message));
    QCOMPARE(finished.count(), 0);
    QVERIFY(!fixture.model->isCoinSourceLoaded());

    // Asked again, the model scans again, and this time the scan succeeds.
    fixture.coin_source.m_throw = false;
    fixture.model->ensureCoinSourceLoaded();

    QVERIFY(finished.wait(10000));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(failed.count(), 1);
    QCOMPARE(fixture.coin_source.m_reloads.load(), 2);
    QVERIFY(fixture.model->isCoinSourceLoaded());
}

// A model destroyed while its scan runs waits for the scan, so the scan never
// outlives the model it reports to.
void WalletModelTests::destructionWaitsForTheCoinLoad()
{
    GuiIpcWorker worker(GuiIpcWorker::Role::CoinLoad);
    ModelOverFakeCoins fixture;
    fixture.coin_source.m_hold = true;

    fixture.model->ensureCoinSourceLoaded();
    QTRY_VERIFY_WITH_TIMEOUT(fixture.coin_source.m_reload_waiting.load(), 10000);

    // The scan is let go only once the model is being destroyed.
    std::thread releaser([&fixture] {
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
        fixture.coin_source.m_release = true;
    });

    fixture.model.reset();
    const int ended_when_destroyed = fixture.coin_source.m_reloads_ended;
    releaser.join();

    // What the scan posted to the destroyed model is dropped.
    QCoreApplication::processEvents();

    QCOMPARE(ended_when_destroyed, 1);
}

// A forced reload asked for while a scan runs is owed one more pass. When the
// scan fails, that pass still runs, once, and a failure of its own owes
// nothing more.
void WalletModelTests::failureWithAForcedReloadOwedRunsItOnce()
{
    GuiIpcWorker worker(GuiIpcWorker::Role::CoinLoad);
    ModelOverFakeCoins fixture;
    fixture.coin_source.m_throw = true;
    fixture.coin_source.m_hold = true;

    QSignalSpy finished(fixture.model.get(), &WalletModel::coinSourceLoadFinished);
    QSignalSpy failed(fixture.model.get(), &WalletModel::coinSourceLoadFailed);

    fixture.model->ensureCoinSourceLoaded();
    QTRY_VERIFY_WITH_TIMEOUT(fixture.coin_source.m_reload_waiting.load(), 10000);

    fixture.model->ensureCoinSourceLoaded(/*force=*/true);

    fixture.coin_source.m_hold = false;
    fixture.coin_source.m_release = true;

    QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 2, 10000);

    // No third pass.
    QTest::qWait(300);
    QCOMPARE(fixture.coin_source.m_reloads.load(), 2);
    QCOMPARE(failed.count(), 2);
    QCOMPARE(finished.count(), 0);
    QVERIFY(!fixture.model->isCoinSourceLoaded());
}

// A coin view loading when the scan fails is told why, and stays loading.
void WalletModelTests::coinSelectionModelReportsAFailedLoad()
{
    GuiIpcWorker worker(GuiIpcWorker::Role::CoinLoad);
    ModelOverFakeCoins fixture;
    fixture.coin_source.m_throw = true;

    interfaces::WalletCoinControl coin_control;
    CoinSelectionModel selection(fixture.model.get(), &coin_control, GRC::VIEW_COIN_CONTROL);
    QVERIFY(selection.isLoading());

    QSignalSpy failed(&selection, &CoinSelectionModel::loadingFailed);
    QSignalSpy finished(&selection, &CoinSelectionModel::loadingFinished);

    QVERIFY(failed.wait(10000));
    QCOMPARE(failed.count(), 1);
    const QString message = failed.at(0).at(0).toString();
    QVERIFY2(message.contains("the core dropped the connection"), qPrintable(message));
    QCOMPARE(finished.count(), 0);
    QVERIFY(selection.isLoading());
}

//! The IPC slot holds one capability, the latest begun. An operation that
//! outlives its prompt (the MRC page's submit runs on a worker) must not end a
//! capability a later operation began, or that operation is refused after the
//! user typed the passphrase.
void WalletModelTests::anOlderContextDoesNotEndALaterOperationsCapability()
{
    qt_test::FakeLockStateWallet wallet;
    wallet.m_lock_state.crypted = true;
    wallet.m_lock_state.locked = false;
    wallet.m_lock_state.unlocked_for_staking_only = true;
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager sidestakes;
    OptionsModel options{node, sidestakes};
    qt_test::FakeWalletTxSource tx_source;
    qt_test::FakeCoinSource coin_source;
    WalletModel model{wallet, tx_source, coin_source, &options};
    QObject::connect(&model, &WalletModel::requireUnlock, &model, [&](CapabilityKind kind) {
        if (wallet.beginElevation(SecureString(), kind)) model.setElevationBegun();
    });

    auto first = std::make_unique<WalletModel::UnlockContext>(model.requestUnlock(CapabilityKind::Contract));
    QVERIFY(first->isValid());
    {
        const WalletModel::UnlockContext second = model.requestUnlock(CapabilityKind::Send);
        QVERIFY(second.isValid());

        // The first operation finishes while the second still needs its capability.
        first.reset();
        QCOMPARE(wallet.m_end_elevation_calls, 0);
    }

    // The second ends its own.
    QCOMPARE(wallet.m_end_elevation_calls, 1);
}

// The wallet reads its unbooked receiving addresses under cs_main, so the "Add
// existing" dialog asks for them on the modal worker, never on the GUI thread,
// and fills its list, sorted, when they arrive.
void WalletModelTests::addExistingListIsReadOnTheModalWorker()
{
    GuiIpcWorker worker(GuiIpcWorker::Role::Modal);

    const std::thread::id worker_thread = ThreadOf(worker);
    QVERIFY(worker_thread != std::thread::id{});
    QVERIFY(worker_thread != std::this_thread::get_id());

    ModelOverFakeCoins fixture;
    fixture.wallet.m_unbooked = {"address b", "address a"};

    EditAddressDialog dialog(EditAddressDialog::AddExistingReceivingAddress);
    dialog.setModel(fixture.model->getAddressTableModel());

    auto* const list = dialog.findChild<QComboBox*>();
    QVERIFY(list);
    QTRY_COMPARE_WITH_TIMEOUT(list->count(), 2, 10000);
    QCOMPARE(list->itemText(0), QStringLiteral("address a"));
    QCOMPARE(list->itemText(1), QStringLiteral("address b"));
    QCOMPARE(fixture.wallet.m_unbooked_calls.load(), 1);
    QVERIFY(fixture.wallet.m_unbooked_thread.load() == worker_thread);
}

// An edit of a sending entry's address books the new address first and removes the old entry only when the wallet
// holds the new one. The wallet refuses to book an address of a post-quantum form before block version 16, and its
// setAddressBook() has no result: the entry and its label then stay as they were. Removing first lost both.
void WalletModelTests::anAddressEditKeepsTheEntryWhenTheWalletRefusesTheNewAddress()
{
    // The Qt test main selects no chain, and an address string is its network's.
    SelectParams(CBaseChainParams::MAIN);

    const std::string old_address = EncodeDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x61))));
    const std::string refused_address
        = EncodeDestination(TwoPartAddressHash(uint256(std::vector<unsigned char>(32, 0x62))));
    const std::string taken_address = EncodeDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x63))));

    ModelOverFakeCoins fixture;
    fixture.wallet.m_address_book[old_address] = "exchange";
    fixture.wallet.m_refused_addresses.insert(refused_address);

    AddressTableModel* const table = fixture.model->getAddressTableModel();
    QVERIFY(table);
    table->updateEntry(QString::fromStdString(old_address), QStringLiteral("exchange"), false, CT_NEW);
    QCOMPARE(table->rowCount(QModelIndex()), 1);

    const QModelIndex cell = table->index(0, AddressTableModel::Address, QModelIndex());
    QVERIFY(cell.isValid());

    // The model's own check takes the string as an address, so the refusal that follows is the wallet's.
    QVERIFY(fixture.model->validateAddress(QString::fromStdString(refused_address)));

    // The wallet does not take the new address: nothing is removed, and the edit is refused.
    QVERIFY(!table->setData(cell, QString::fromStdString(refused_address), Qt::EditRole));
    QVERIFY(table->getEditStatus() == AddressTableModel::INVALID_ADDRESS);
    QVERIFY(fixture.wallet.m_deleted_addresses.empty());
    QCOMPARE(fixture.wallet.m_address_book.size(), size_t{1});
    QVERIFY(fixture.wallet.m_address_book.count(old_address) == 1);
    QVERIFY(fixture.wallet.m_address_book[old_address] == "exchange");

    // The wallet takes the new address: the entry moves with its label.
    QVERIFY(table->setData(cell, QString::fromStdString(taken_address), Qt::EditRole));
    QVERIFY(table->getEditStatus() == AddressTableModel::OK);
    QVERIFY(fixture.wallet.m_deleted_addresses == std::vector<std::string>{old_address});
    QCOMPARE(fixture.wallet.m_address_book.size(), size_t{1});
    QVERIFY(fixture.wallet.m_address_book.count(taken_address) == 1);
    QVERIFY(fixture.wallet.m_address_book[taken_address] == "exchange");
}

// A new sending address is added only when the wallet holds it afterwards. The wallet refuses to book an address of a
// post-quantum form before block version 16, and its setAddressBook() has no result: the add is then refused with
// the status of an address that is not valid, and answers no address. From block version 16 the wallet takes the
// same address, and the add answers it.
void WalletModelTests::aNewSendingAddressIsRefusedWhenTheWalletDoesNotBookIt()
{
    // The Qt test main selects no chain, and an address string is its network's.
    SelectParams(CBaseChainParams::MAIN);

    const QString new_form_address = QString::fromStdString(
        EncodeDestination(TwoPartAddressHash(uint256(std::vector<unsigned char>(32, 0x64)))));
    const QString key_address = QString::fromStdString(
        EncodeDestination(CKeyID(uint160(std::vector<unsigned char>(20, 0x65)))));

    ModelOverFakeCoins fixture;
    fixture.wallet.m_refused_addresses.insert(new_form_address.toStdString());

    AddressTableModel* const table = fixture.model->getAddressTableModel();
    QVERIFY(table);

    // The model's own check takes the string as an address, so the refusal that follows is the wallet's.
    QVERIFY(fixture.model->validateAddress(new_form_address));

    // The wallet does not take the address: the add answers nothing and says why.
    QVERIFY(table->addRow(AddressTableModel::Send, QStringLiteral("cold"), new_form_address).isEmpty());
    QVERIFY(table->getEditStatus() == AddressTableModel::INVALID_ADDRESS);
    QVERIFY(fixture.wallet.m_address_book.empty());

    // A key's address is taken while the new form is refused.
    QCOMPARE(table->addRow(AddressTableModel::Send, QStringLiteral("exchange"), key_address), key_address);
    QVERIFY(table->getEditStatus() == AddressTableModel::OK);
    QCOMPARE(fixture.wallet.m_address_book.size(), size_t{1});
    QVERIFY(fixture.wallet.m_address_book[key_address.toStdString()] == "exchange");

    // The wallet takes the new form, as it does from block version 16: the same add answers the address.
    fixture.wallet.m_refused_addresses.clear();

    QCOMPARE(table->addRow(AddressTableModel::Send, QStringLiteral("cold"), new_form_address), new_form_address);
    QVERIFY(table->getEditStatus() == AddressTableModel::OK);
    QCOMPARE(fixture.wallet.m_address_book.size(), size_t{2});
    QVERIFY(fixture.wallet.m_address_book[new_form_address.toStdString()] == "cold");
}
