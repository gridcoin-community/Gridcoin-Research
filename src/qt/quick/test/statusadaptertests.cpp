// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "statusadaptertests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <amount.h>
#include <interfaces/node.h>
#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <qt/bitcoinunits.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/quick/aboutinfo.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/recenttransactions.h>
#include <qt/quick/researchersummary.h>
#include <qt/quick/settingsadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/sidestakelistmodel.h>
#include <qt/quick/votingsummary.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/quick/walletsummary.h>
#include <qt/transactiontablemodel.h>
#include <qt/walletmodel.h>
#include <util.h>

#include <QChar>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QMetaObject>
#include <QMetaProperty>
#include <QModelIndex>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTranslator>
#include <QUrl>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

//! The root the front ends here are built with, as gridcoinresearch-qml loads
//! it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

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
//! serial read posted before it has been delivered too.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, 2s);
}

//! Two probes: a read in flight, and the re-post its delivery makes for a
//! trigger that arrived meanwhile, have both been delivered.
bool SettleSerial(QmlCallRunner& runner)
{
    return SerialProbe(runner) && SerialProbe(runner);
}

int64_t Now()
{
    return QDateTime::currentSecsSinceEpoch();
}

//! Joins the global pool, so no pooled read outlives the harness's fakes.
void ReapPool()
{
    QThreadPool::globalInstance()->waitForDone();
}

//! A record of `type` for `address`, with `label` as its address-book label
//! snapshot and one coin received.
TransactionRecord AddressTextRecord(TransactionRecord::Type type, const std::string& label,
                                    const std::string& address)
{
    TransactionRecord record;
    record.type = type;
    record.label = label;
    record.address = address;
    record.credit = COIN;
    return record;
}

//! At least one row of every type of record, each with a label but the second,
//! in this order: a labelled and an unlabelled receive with address, a send to
//! address whose label is markup, a receive from other, a generated row, a send
//! to self, a message, a poll, a beacon advertisement, a send to other, an
//! "other" row, a vote and an MRC request.
std::vector<TransactionRecord> AddressTextRows()
{
    return {
        AddressTextRecord(TransactionRecord::RecvWithAddress, "Alice", "addrA"),
        AddressTextRecord(TransactionRecord::RecvWithAddress, "", "addrB"),
        AddressTextRecord(TransactionRecord::SendToAddress, "<b>Bob</b>", "addrC"),
        AddressTextRecord(TransactionRecord::RecvFromOther, "Dave", "addrD"),
        AddressTextRecord(TransactionRecord::Generated, "Erin", "addrE"),
        AddressTextRecord(TransactionRecord::SendToSelf, "Grace", "addrH"),
        AddressTextRecord(TransactionRecord::Message, "Heidi", "addrI"),
        AddressTextRecord(TransactionRecord::Poll, "Frank", "addrF"),
        AddressTextRecord(TransactionRecord::BeaconAdvertisement, "Ivan", "addrG"),
        AddressTextRecord(TransactionRecord::SendToOther, "Judy", "addrJ"),
        AddressTextRecord(TransactionRecord::Other, "Ken", "addrK"),
        AddressTextRecord(TransactionRecord::Vote, "Laura", "addrL"),
        AddressTextRecord(TransactionRecord::MRC, "Mike", "addrM"),
    };
}

//! A fake wallet with an address book: the label of each address in it.
class AddressBookWallet : public qt_test::QmlFakeWallet
{
public:
    std::map<std::string, std::string> m_labels;

    bool getAddressLabel(const std::string& address, std::string& label_out) override
    {
        ++m_address_label_calls;
        const auto entry = m_labels.find(address);
        if (entry == m_labels.end()) return false;
        label_out = entry->second;
        return true;
    }
};

//! The role `recent` serves under `name`, or -1. Looked up by name, so a case
//! compiles whether or not the role exists.
int RoleNamed(const RecentTransactions& recent, const char* name)
{
    return recent.roleNames().key(QByteArray(name), -1);
}

} // namespace

void QmlStatusAdapterTests::harnessBuildsModels()
{
    // (1) No harness is alive, so the throw can come only from the
    // organization check. The saved name is put back when the block ends.
    {
        const QString previous_org = QCoreApplication::organizationName();
        qml_test::ScopeExit restore_org([previous_org] { QCoreApplication::setOrganizationName(previous_org); });
        QCoreApplication::setOrganizationName(QStringLiteral("Gridcoin"));
        QVERIFY_THROWS_EXCEPTION(std::logic_error, qml_test::ModelHarness{});
    }

    // (2) A harness is built and destroyed.
    QVERIFY_THROWS_NO_EXCEPTION(qml_test::ModelHarness{});

    {
        // (3) The harness builds the five models, and their settings and
        // datadir stay under its own roots.
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());

        fe.provider().walletSummary().setMaskValues(true);
        QVERIFY(harness.options.getMaskValues());
        const QString settings_file = QSettings().fileName();
        QVERIFY2(settings_file.startsWith(harness.isolation.settingsRoot()), qPrintable(settings_file));
        const QString data_dir = GUIUtil::boostPathToQString(GetDataDir(false));
        QVERIFY2(data_dir.startsWith(harness.isolation.dataDirRoot()), qPrintable(data_dir));

        // (4) One harness at a time: a second one throws, and leaves the live
        // harness's settings path and datadir as they were.
        QVERIFY_THROWS_EXCEPTION(std::logic_error, qml_test::ModelHarness{});
        QVERIFY2(QSettings().fileName().startsWith(harness.isolation.settingsRoot()),
                 qPrintable(QSettings().fileName()));
        QVERIFY(GUIUtil::boostPathToQString(GetDataDir(false)).startsWith(harness.isolation.dataDirRoot()));

        fe.detachModels();
    }
    QVERIFY(qml_test::g_rethrown.empty());
    QVERIFY(qml_test::g_failed.empty());

    // (5) A harness puts back the -datadir it found.
    {
        QTemporaryDir own;
        QVERIFY(own.isValid());
        const bool was_set = gArgs.IsArgSet("-datadir");
        const std::string was = gArgs.GetArg("-datadir", "");
        qml_test::ScopeExit restore_datadir([was_set, was] {
            if (was_set) {
                gArgs.ForceSetArg("-datadir", was);
            } else {
                gArgs.ClearForcedArg("-datadir");
            }
            gArgs.ClearPathCache();
        });
        gArgs.ForceSetArg("-datadir", own.path().toStdString());
        gArgs.ClearPathCache();
        {
            qml_test::ModelHarness harness;
        }
        QCOMPARE(QString::fromStdString(gArgs.GetArg("-datadir", "")), own.path());
    }
}

void QmlStatusAdapterTests::unitsFormatting()
{
    qml_test::ModelHarness harness;
    harness.researcher_context.m_snapshot.accrual = 123456789;
    harness.pushResearcher();
    QmlCallRunner runner(TestPolicy());
    Clipboard clipboard(1);
    WalletSummary summary(1, clipboard);
    ResearcherSummary researcher(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        summary.detach();
        researcher.detach();
    });
    summary.attach(harness.wallet_model, &harness.options, runner);
    researcher.attach(harness.researcher, &harness.options);
    QVERIFY(SettleSerial(runner));

    const QString thin(QChar(0x2009));
    const auto set_unit = [&](int unit) {
        harness.options.setData(harness.options.index(OptionsModel::DisplayUnit), unit, Qt::EditRole);
    };

    // 2^53 + 1 halfords: exact only in integer arithmetic.
    emit harness.wallet_model.balanceChanged(9007199254740993, 0, 0, 0);
    QCOMPARE(summary.balanceText(),
             QStringLiteral("90") + thin + QStringLiteral("071") + thin + QStringLiteral("992.54740993 GRC"));

    emit harness.wallet_model.balanceChanged(123456789, 0, 0, 0);
    QCOMPARE(summary.balanceText(), QStringLiteral("1.23456789 GRC"));
    set_unit(BitcoinUnits::mBTC);
    QCOMPARE(summary.balanceText(), QStringLiteral("1") + thin + QStringLiteral("234.56789 mGRC"));
    set_unit(BitcoinUnits::uBTC);
    QCOMPARE(summary.balanceText(), QStringLiteral("1") + thin + QStringLiteral("234") + thin +
                                        QStringLiteral("567.89 ") + QChar(0x03BC) + QStringLiteral("GRC"));

    // The accrual follows the options model's unit too.
    set_unit(BitcoinUnits::mBTC);
    QVERIFY2(researcher.accrualText().endsWith(QStringLiteral("mGRC")), qPrintable(researcher.accrualText()));
}

void QmlStatusAdapterTests::syncRuleTruthTable()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    // (connections, tip age, height, peers) -> state, through the status read
    // each signal posts. The tip time is the pushed copy's.
    const auto row = [&](int connections, int64_t tip_age, int height, int peers) {
        harness.node.m_node_count = connections;
        harness.pushTip(height, Now() - tip_age);
        emit harness.client.numConnectionsChanged(connections);
        emit harness.client.numBlocksChanged(height, peers);
        return SettleSerial(runner);
    };
    QVERIFY(row(0, 60, 100, 100));
    QCOMPARE(status.syncState(), ClientStatus::NoConnections);
    QVERIFY(!status.inSync());
    QVERIFY(row(8, 20 * 60, 100, 100));
    QCOMPARE(status.syncState(), ClientStatus::UpToDate);
    QVERIFY(status.inSync());
    QVERIFY(row(8, 91 * 60, 100, 100));
    QCOMPARE(status.syncState(), ClientStatus::CatchingUp);
    QVERIFY(row(8, 60, 99, 100));
    QCOMPARE(status.syncState(), ClientStatus::CatchingUp);
    QVERIFY(row(8, 60, 100, 0));
    QCOMPARE(status.syncState(), ClientStatus::UpToDate);

    // Last: the tip age comes from the pushed copy's tip time, which
    // GuiStateCache stores before ClientModel emits numBlocksChanged for it.
    // No test emit here: the push's own signal posts the status read.
    harness.node.m_node_count = 8;
    harness.pushTip(100, Now() - 91 * 60);
    QVERIFY2(qml_test::PumpUntil([&] { return status.syncState() == ClientStatus::CatchingUp; }, 2s),
             "a 91-minute-old tip did not read as catching up");
    QVERIFY(SettleSerial(runner));
    harness.pushTip(100, Now() - 20 * 60);
    QVERIFY2(qml_test::PumpUntil([&] { return status.syncState() == ClientStatus::UpToDate; }, 2s),
             "the status read did not take the pushed tip time");
}

void QmlStatusAdapterTests::blocksText()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));
    // Before the first push the height is the pushed copy's default.
    QCOMPARE(status.numBlocks(), -1);

    // No connections, so never in sync.
    const auto text = [&](int height, int peers) {
        emit harness.client.numBlocksChanged(height, peers);
        return SettleSerial(runner) ? status.blocksText() : QStringLiteral("<no delivery>");
    };
    QCOMPARE(text(90, 100), QStringLiteral("90 of 100 (90%)"));
    QCOMPARE(text(2, 3), QStringLiteral("2 of 3 (66%)"));
    QCOMPARE(text(100, 100), QStringLiteral("100"));
    QCOMPARE(text(5, 0), QStringLiteral("5"));
}

void QmlStatusAdapterTests::statusReadsOffGuiThreadAndCoalesce()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    // Before attach: the node's warnings, and the pushed difficulty, staking
    // flag and miner errors the rest of the warnings are formed from.
    harness.node.setWarnings("W");
    harness.push([](interfaces::GuiStateSnapshot& next) {
        next.difficulty = 0.05;
        next.staking = false;
        next.miner_errors = "E";
    });

    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    qml_test::Latch latch;
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        harness.node.m_warnings_latch = nullptr;
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    const std::thread::id gui_thread = std::this_thread::get_id();
    const int before = harness.node.m_warnings_calls;
    harness.node.m_warnings_latch = &latch;
    emit harness.client.numBlocksChanged(1, 0);
    emit harness.client.numBlocksChanged(2, 0);
    emit harness.client.numBlocksChanged(3, 0);
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_warnings_calls - before >= 2; }, 2s));
    QVERIFY(SettleSerial(runner));
    // Each status read reaches getWarnings once: the first read and one
    // re-post for the two signals that arrived while it was in flight.
    QCOMPARE(harness.node.m_warnings_calls - before, 2);
    QVERIFY(harness.node.m_warnings_thread.load() != gui_thread);

    // The parity calls below read getWarnings on the GUI thread themselves.
    QCOMPARE(status.statusBarWarnings(), harness.client.getStatusBarWarnings());
    QCOMPARE(status.statusBarWarnings(), QStringLiteral("W; Low difficulty!; Miner: E"));

    // The adapter forms the warnings with its own copy of
    // ClientModel::getStatusBarWarnings's rule. Parity over every combination
    // of the rule's three conditions: node warnings or none, a low difficulty
    // or not, staking or not. Each push moves the height, so its
    // numBlocksChanged posts a status read.
    int height = 10;
    for (const char* node_warnings : {"", "W"}) {
        for (const double difficulty : {0.05, 1.0}) {
            for (const bool staking : {false, true}) {
                harness.node.setWarnings(node_warnings);
                ++height;
                harness.push([&](interfaces::GuiStateSnapshot& next) {
                    next.height = height;
                    next.difficulty = difficulty;
                    next.staking = staking;
                    next.miner_errors = "E";
                });
                QVERIFY(SettleSerial(runner));
                const QString adapter = status.statusBarWarnings();
                const QString model = harness.client.getStatusBarWarnings();
                const QString row = QStringLiteral("warnings '%1', difficulty %2, staking %3: '%4' != '%5'")
                                        .arg(QString::fromLatin1(node_warnings))
                                        .arg(difficulty)
                                        .arg(staking ? QStringLiteral("true") : QStringLiteral("false"))
                                        .arg(adapter, model);
                QVERIFY2(adapter == model, qPrintable(row));
            }
        }
    }
}

void QmlStatusAdapterTests::connectionAndStakingStates()
{
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        status.attach(harness.client, runner);
        QVERIFY(SettleSerial(runner));

        const int counts[] = {0, 1, 2, 3, 5, 6, 9, 10};
        const int levels[] = {0, 1, 1, 2, 2, 3, 3, 4};
        for (size_t i = 0; i < std::size(counts); ++i) {
            harness.node.m_node_count = counts[i];
            emit harness.client.numConnectionsChanged(counts[i]);
            QVERIFY(SettleSerial(runner));
            QCOMPARE(status.numConnections(), counts[i]);
            QCOMPARE(status.connectionLevel(), levels[i]);
        }
        harness.node.m_node_count = 0;
        emit harness.client.numConnectionsChanged(0);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.connectionToolTip(),
                 QStringLiteral("No active connections to the Gridcoin network. If this persists more than a few "
                                "minutes, please check your configuration and your network connectivity."));

        emit harness.client.minerStatusChanged(true, 1000, 20, 86400);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.stakingState(), ClientStatus::Staking);
        QVERIFY2(status.stakingToolTip().contains(QStringLiteral("1.01 times per day")),
                 qPrintable(status.stakingToolTip()));

        emit harness.client.minerStatusChanged(false, 1000, 0, 0);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.stakingState(), ClientStatus::UnableToStake);
    }

    // The miner errors are node text in a rich-text tooltip: escaped, and
    // taken from the status read the signal posts.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        status.attach(harness.client, runner);
        QVERIFY(SettleSerial(runner));

        harness.pushMinerErrors("<b>x</b>&");
        emit harness.client.minerStatusChanged(false, 1000, 0, 0);
        QVERIFY2(qml_test::PumpUntil(
                     [&] { return status.stakingToolTip().contains(QStringLiteral("&lt;b&gt;x&lt;/b&gt;&amp;")); },
                     2s),
                 qPrintable(status.stakingToolTip()));
    }
}

void QmlStatusAdapterTests::scraperSnapshotPooled()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    interfaces::ScraperConvergenceSnapshot snapshot;
    snapshot.time = 1700000000;
    snapshot.excluded_projects = {"<i>p</i>"};
    harness.node.setScraperSnapshot(snapshot);

    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    qml_test::Latch latch;
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        ReapPool();
        harness.node.m_scraper_latch = nullptr;
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    const std::thread::id gui_thread = std::this_thread::get_id();
    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Convergence), CT_NEW);
    QVERIFY2(qml_test::PumpUntil([&] { return status.scraperState() == ClientStatus::Converged; }, 2s),
             "the convergence event did not reach the scraper state");
    QVERIFY(harness.node.m_scraper_thread.load() != gui_thread);
    QVERIFY2(status.scraperToolTip().contains(QStringLiteral("&lt;i&gt;p&lt;/i&gt;")),
             qPrintable(status.scraperToolTip()));
    QVERIFY2(status.scraperToolTip().contains(QStringLiteral("<br>")) && !status.scraperToolTip().contains(QLatin1Char('\n')), qPrintable(status.scraperToolTip()));

    // A snapshot held on the pooled lane does not hold the serial lane.
    harness.node.m_scraper_latch = &latch;
    const int before = harness.node.m_scraper_calls;
    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Convergence), CT_UPDATED);
    QVERIFY2(SerialProbe(runner), "a held scraper snapshot delayed the serial lane");
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_scraper_calls > before; }, 2s));
}

void QmlStatusAdapterTests::hydrateOnAttachAndSignalWins()
{
    // (a) The block count and the peers' height, the difficulty, the sync
    // state, the miner state with its estimated frequency, and the scraper
    // state on attach to a running node, with no signal emitted.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        // The pushed copy as a synced, staking node has it, pushed before
        // attach so no ClientModel signal reaches the adapter.
        harness.push([](interfaces::GuiStateSnapshot& next) {
            next.initial_download = false;
            next.out_of_sync = false;
            next.staking = true;
            next.coin_weight = 42;
            next.net_weight = 400;
            next.has_etts = true;
            next.height = 1234;
            next.peers_height = 1230;
            next.tip_time = Now() - 5 * 60;
            next.difficulty = 7.5;
            next.etts_seconds = 86400;
        });
        interfaces::ScraperConvergenceSnapshot snapshot;
        snapshot.time = 1700000000;
        snapshot.current_event_type = static_cast<int>(scrapereventtypes::Convergence);
        snapshot.current_event_status = CT_NEW;
        harness.node.setScraperSnapshot(snapshot);
        harness.node.m_node_count = 8;

        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        status.attach(harness.client, runner);
        QVERIFY(SettleSerial(runner));
        QVERIFY2(qml_test::PumpUntil([&] { return status.scraperState() == ClientStatus::Converged; }, 2s),
                 "the scraper snapshot's current event did not set the state");
        QCOMPARE(status.stakingState(), ClientStatus::Staking);
        QCOMPARE(status.coinWeight(), 42.0);
        // ClientModel::getNetWeight: the network weight / 80.
        QCOMPARE(status.networkWeight(), 5.0);
        QVERIFY2(status.stakingToolTip().contains(QStringLiteral("1.01 times per day")),
                 qPrintable(status.stakingToolTip()));
        QCOMPARE(status.numBlocks(), 1234);
        QCOMPARE(status.numBlocksPeers(), 1230);
        QCOMPARE(status.difficulty(), 7.5);
        QCOMPARE(status.syncState(), ClientStatus::UpToDate);
        // The tip age is well inside one unit of the age text, so a second of
        // drift changes nothing.
        QCOMPARE(status.syncToolTip(),
                 QStringLiteral("<nobr>Up to date.<br>Processed 1234 block(s) of transaction history.<br>"
                                "Last received block was generated 5 minute(s) ago.</nobr>"));
    }

    // (b) A balanceChanged received while the balance read is in flight wins.
    {
        qml_test::ModelHarness harness;
        harness.wallet().m_balance = 5 * COIN;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        qt_test::FakeLatch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_balance_latch = nullptr;
        });
        harness.wallet().m_balance_latch = &latch;
        summary.attach(harness.wallet_model, &harness.options, runner);
        emit harness.wallet_model.balanceChanged(7 * COIN, 0, 0, 0);
        latch.open = true;
        QVERIFY(SettleSerial(runner));
        QCOMPARE(summary.balance(), qint64{700000000});
    }

    // (c) A snapshot that bows out falls back to the four getters.
    {
        qml_test::ModelHarness harness;
        harness.wallet().m_balance = 5 * COIN;
        harness.wallet().m_balances_bow_out = true;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        summary.attach(harness.wallet_model, &harness.options, runner);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(summary.balance(), qint64{500000000});
    }

    // (d) Signals received while the hydrate is in flight win over the
    // pushed copy and the hydrate's own read, field by field.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.push([](interfaces::GuiStateSnapshot& next) {
            next.staking = true;
            next.has_etts = true;
            next.etts_seconds = 3600;
            next.coin_weight = 42;
            next.net_weight = 400;
            next.difficulty = 7.5;
        });
        harness.node.m_node_count = 3;

        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        qml_test::Latch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.node.m_warnings_latch = nullptr;
        });
        // The hydrate reads the node count, then waits in getWarnings.
        harness.node.m_warnings_latch = &latch;
        status.attach(harness.client, runner);
        // Behind the hydrate on the serial lane: the node now has the
        // signal's count, so the status read the signal posts finds it.
        QVERIFY(runner.postSerial([&] { harness.node.m_node_count = 8; }, [] {}));
        QSignalSpy connections_changed(&status, &ClientStatus::connectionsChanged);
        emit harness.client.numConnectionsChanged(8);
        emit harness.client.numBlocksChanged(90, 100);
        emit harness.client.difficultyChanged(2.5);
        emit harness.client.minerStatusChanged(false, 1000, 20, 86400);
        latch.open = true;
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.numBlocks(), 90);
        QCOMPARE(status.numBlocksPeers(), 100);
        QCOMPARE(status.difficulty(), 2.5);
        QCOMPARE(status.networkWeight(), 1000.0);
        QCOMPARE(status.coinWeight(), 20.0);
        QCOMPARE(status.stakingState(), ClientStatus::NotStaking);
        // The signal's estimate, one day, not the pushed copy's hour.
        QVERIFY2(status.stakingToolTip().contains(QStringLiteral("1.01 times per day")),
                 qPrintable(status.stakingToolTip()));
        // The signal's count, once: the hydrate's count was never shown.
        QCOMPARE(connections_changed.count(), 1);
    }
}

void QmlStatusAdapterTests::totalIncludesImmatureAndCopy()
{
    qml_test::ModelHarness harness;
    QmlCallRunner runner(TestPolicy());
    Clipboard clipboard(1);
    WalletSummary summary(1, clipboard);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        summary.detach();
    });
    summary.attach(harness.wallet_model, &harness.options, runner);
    QVERIFY(SettleSerial(runner));

    emit harness.wallet_model.balanceChanged(1 * COIN, 2 * COIN, 3 * COIN, 4 * COIN);
    QCOMPARE(summary.totalText(), QStringLiteral("10.00 GRC"));
    QVERIFY(summary.immatureVisible());

    emit harness.wallet_model.balanceChanged(1234 * COIN, 0, 0, 0);
    QVERIFY(summary.copyAmount(WalletSummary::Balance));
    // The offscreen clipboard round-trips text (clipboardStrips).
    QCOMPARE(clipboard.text(), QStringLiteral("1234.00"));
}

void QmlStatusAdapterTests::encryptionStatusKnownAndDedup()
{
    {
        qml_test::ModelHarness harness;
        harness.wallet().m_lock_state.crypted = true;
        harness.wallet().m_lock_state.locked = true;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        qt_test::FakeLatch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_lock_state_latch = nullptr;
        });
        QSignalSpy status_spy(&summary, &WalletSummary::encryptionStatusChanged);

        // (1) Not known while the lock-state read is held.
        harness.wallet().m_lock_state_latch = &latch;
        summary.attach(harness.wallet_model, &harness.options, runner);
        qml_test::PumpFor(50ms);
        QVERIFY(!summary.encryptionStatusKnown());
        QCOMPARE(status_spy.count(), 0);

        // (2) Known once it is delivered.
        latch.open = true;
        QVERIFY(SettleSerial(runner));
        QVERIFY(summary.encryptionStatusKnown());
        QCOMPARE(summary.encryptionStatus(), WalletSummary::Locked);

        // (3) The model repeats its signal with the current value: no NOTIFY.
        QSignalSpy repeat_spy(&summary, &WalletSummary::encryptionStatusChanged);
        emit harness.wallet_model.encryptionStatusChanged(WalletModel::Locked);
        emit harness.wallet_model.encryptionStatusChanged(WalletModel::Locked);
        QCOMPARE(repeat_spy.count(), 0);
        emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unlocked);
        QCOMPARE(repeat_spy.count(), 1);
    }

    // (4) A balanceChanged during the seed reads blocks only the balances.
    {
        qml_test::ModelHarness harness;
        harness.wallet().m_balance = 5 * COIN;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        qt_test::FakeLatch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_lock_state_latch = nullptr;
            harness.wallet().m_balance_latch = nullptr;
        });
        harness.wallet().m_lock_state_latch = &latch;
        harness.wallet().m_balance_latch = &latch;
        summary.attach(harness.wallet_model, &harness.options, runner);
        emit harness.wallet_model.balanceChanged(7 * COIN, 0, 0, 0);
        latch.open = true;
        QVERIFY(SettleSerial(runner));
        QCOMPARE(summary.balance(), qint64{700000000});
        QVERIFY(summary.encryptionStatusKnown());
        QCOMPARE(summary.encryptionStatus(), WalletSummary::Unencrypted);
    }

    // (5) An encryptionStatusChanged during the lock-state read blocks only
    // the lock state.
    {
        qml_test::ModelHarness harness;
        harness.wallet().m_lock_state.crypted = true;
        harness.wallet().m_lock_state.locked = true;
        harness.wallet().m_balance = 5 * COIN;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        qt_test::FakeLatch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_lock_state_latch = nullptr;
        });
        harness.wallet().m_lock_state_latch = &latch;
        summary.attach(harness.wallet_model, &harness.options, runner);
        QSignalSpy status_spy(&summary, &WalletSummary::encryptionStatusChanged);
        emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unlocked);
        QVERIFY(summary.encryptionStatusKnown());
        QCOMPARE(summary.encryptionStatus(), WalletSummary::Unlocked);
        latch.open = true;
        // The probe queues behind both seed reads.
        QVERIFY(SerialProbe(runner));
        QCOMPARE(summary.encryptionStatus(), WalletSummary::Unlocked);
        QCOMPARE(status_spy.count(), 1);
        QCOMPARE(summary.balance(), qint64{500000000});
    }
}

void QmlStatusAdapterTests::maskEveryAmount()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    interfaces::ResearcherSnapshot snapshot;
    snapshot.has_eligible_projects = true;
    snapshot.cpid = "0123456789abcdef0123456789abcdef";
    snapshot.magnitude_text = "12.5";
    snapshot.accrual = 1000;
    harness.researcher_context.m_snapshot = snapshot;
    harness.pushResearcher();
    // A second model over the same context, masked through its own setter:
    // what the Widgets overview would show.
    ResearcherModel widgets(harness.researcher_context, harness.gui_state, *harness.client.guiState());

    QmlCallRunner runner(TestPolicy());
    Clipboard clipboard(1);
    WalletSummary summary(1, clipboard);
    ClientStatus status(1);
    RecentTransactions recent(1);
    ResearcherSummary researcher(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        summary.detach();
        status.detach();
        recent.detach();
        researcher.detach();
    });
    summary.attach(harness.wallet_model, &harness.options, runner);
    status.attach(harness.client, runner);
    recent.attach(harness.wallet_model, &harness.options, runner);
    researcher.attach(harness.researcher, &harness.options);
    QVERIFY(SettleSerial(runner));

    bool near_limit = false;
    const int unit = BitcoinUnits::BTC;
    summary.setMaskValues(true);
    QVERIFY(harness.options.getMaskValues());

    // Every WalletSummary text is the mask.
    const QMetaObject* meta = summary.metaObject();
    int texts = 0;
    for (int i = meta->propertyOffset(); i < meta->propertyCount(); ++i) {
        const QString name = QString::fromLatin1(meta->property(i).name());
        if (!name.endsWith(QStringLiteral("Text"))) continue;
        ++texts;
        const QString expected = name == QStringLiteral("balanceRoundedText")
                                     ? BitcoinUnits::formatOverviewRounded(0, true)
                                     : BitcoinUnits::formatWithPrivacy(unit, 0, true);
        QCOMPARE(meta->property(i).read(&summary).toString(), expected);
    }
    QCOMPARE(texts, 6);
    QCOMPARE(status.coinWeightText(), QStringLiteral("#.##"));
    QVERIFY(recent.masked());
    widgets.setMaskCpidMagnitudeAccrual(true);
    QCOMPARE(researcher.cpid(), widgets.formatCpid());
    QCOMPARE(researcher.magnitudeText(), widgets.formatMagnitude());
    QCOMPARE(researcher.accrualText(), widgets.formatAccrual(unit, near_limit));
    QVERIFY(!summary.copyAmount(WalletSummary::Balance));

    // The researcher values follow each toggle.
    summary.setMaskValues(false);
    widgets.setMaskCpidMagnitudeAccrual(false);
    QCOMPARE(researcher.cpid(), widgets.formatCpid());
    QCOMPARE(researcher.magnitudeText(), widgets.formatMagnitude());
    QCOMPARE(researcher.accrualText(), widgets.formatAccrual(unit, near_limit));
    QVERIFY(researcher.cpid() != QString(32, QLatin1Char('#')));
    summary.setMaskValues(true);
    widgets.setMaskCpidMagnitudeAccrual(true);
    QCOMPARE(researcher.cpid(), widgets.formatCpid());
    QCOMPARE(researcher.magnitudeText(), widgets.formatMagnitude());
    QCOMPARE(researcher.accrualText(), widgets.formatAccrual(unit, near_limit));

    // Out of sync shows "..." whether masked or not.
    snapshot.out_of_sync = true;
    harness.researcher_context.m_snapshot = snapshot;
    harness.pushResearcher();
    for (const bool masked : {true, false}) {
        summary.setMaskValues(masked);
        widgets.setMaskCpidMagnitudeAccrual(masked);
        QCOMPARE(researcher.magnitudeText(), widgets.formatMagnitude());
        QCOMPARE(researcher.accrualText(), widgets.formatAccrual(unit, near_limit));
        QCOMPARE(researcher.magnitudeText(), QStringLiteral("..."));
    }
}

void QmlStatusAdapterTests::recentTransactionsRoles()
{
    qml_test::ModelHarness harness;

    // One row per transaction type, and one generated row per mined type.
    struct Expected {
        int type;
        int mined;
        QString icon;
    };
    const std::vector<Expected> expected{
        {TransactionRecord::Other, 0, QStringLiteral("qrc:/icons/events/ic_event_green_red.svg")},
        {TransactionRecord::SendToAddress, 0, QStringLiteral("qrc:/icons/events/ic_event_red.svg")},
        {TransactionRecord::SendToOther, 0, QStringLiteral("qrc:/icons/events/ic_event_red.svg")},
        {TransactionRecord::RecvWithAddress, 0, QStringLiteral("qrc:/icons/events/ic_event_green.svg")},
        {TransactionRecord::RecvFromOther, 0, QStringLiteral("qrc:/icons/events/ic_event_green.svg")},
        {TransactionRecord::SendToSelf, 0, QStringLiteral("qrc:/icons/events/ic_event_green_red.svg")},
        {TransactionRecord::BeaconAdvertisement, 0, QStringLiteral("qrc:/icons/events/ic_event_beacon.svg")},
        {TransactionRecord::Poll, 0, QStringLiteral("qrc:/icons/events/ic_event_voting.svg")},
        {TransactionRecord::Vote, 0, QStringLiteral("qrc:/icons/events/ic_event_voting.svg")},
        {TransactionRecord::Message, 0, QStringLiteral("qrc:/icons/events/ic_event_message.svg")},
        {TransactionRecord::MRC, 0, QStringLiteral("qrc:/icons/events/ic_event_mrc.svg")},
        {TransactionRecord::Generated, GRC::MinedType::UNKNOWN, QStringLiteral("qrc:/icons/generic/ic_help.svg")},
        {TransactionRecord::Generated, GRC::MinedType::POS, QStringLiteral("qrc:/icons/events/ic_event_yellow.svg")},
        {TransactionRecord::Generated, GRC::MinedType::POR, QStringLiteral("qrc:/icons/events/ic_event_purple.svg")},
        {TransactionRecord::Generated, GRC::MinedType::ORPHANED, QStringLiteral("qrc:/icons/generic/ic_alert.svg")},
        {TransactionRecord::Generated, GRC::MinedType::POS_SIDE_STAKE_RCV,
         QStringLiteral("qrc:/icons/events/ic_event_yellow_green.svg")},
        {TransactionRecord::Generated, GRC::MinedType::POR_SIDE_STAKE_RCV,
         QStringLiteral("qrc:/icons/events/ic_event_purple_green.svg")},
        {TransactionRecord::Generated, GRC::MinedType::POS_SIDE_STAKE_SEND,
         QStringLiteral("qrc:/icons/events/ic_event_yellow_red.svg")},
        {TransactionRecord::Generated, GRC::MinedType::POR_SIDE_STAKE_SEND,
         QStringLiteral("qrc:/icons/events/ic_event_purple_red.svg")},
        {TransactionRecord::Generated, GRC::MinedType::SUPERBLOCK, QStringLiteral("qrc:/icons/events/superblock.svg")},
        {TransactionRecord::Generated, GRC::MinedType::MRC_RCV,
         QStringLiteral("qrc:/icons/events/ic_event_purple_green.svg")},
        {TransactionRecord::Generated, GRC::MinedType::MRC_SEND,
         QStringLiteral("qrc:/icons/events/ic_event_purple_red.svg")},
    };
    std::vector<TransactionRecord> rows;
    for (size_t i = 0; i < expected.size(); ++i) {
        TransactionRecord record;
        record.type = static_cast<TransactionRecord::Type>(expected[i].type);
        record.status.generated_type = static_cast<GRC::MinedType>(expected[i].mined);
        record.address = (QStringLiteral("address") + QString::number(i)).toStdString();
        record.time = 1700000000 + static_cast<int64_t>(i);
        // Odd rows are spends.
        if (i % 2) {
            record.debit = -static_cast<int64_t>(i + 1) * COIN;
        } else {
            record.credit = static_cast<int64_t>(i + 1) * COIN;
        }
        rows.push_back(record);
    }
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    qt_test::FakeLatch latch;
    qml_test::ScopeExit unlatch([&] {
        latch.open = true;
        harness.tx_source.m_set_view_limit_latch = nullptr;
    });
    recent.attach(harness.wallet_model, &harness.options, runner);
    QCOMPARE(recent.rowCount(), static_cast<int>(expected.size()));

    // Exactly the eight names.
    QStringList names;
    for (const QByteArray& name : recent.roleNames()) names << QString::fromLatin1(name);
    names.sort();
    QCOMPARE(names, (QStringList{QStringLiteral("address"), QStringLiteral("addressText"), QStringLiteral("amount"),
                                 QStringLiteral("amountText"), QStringLiteral("confirmed"), QStringLiteral("date"),
                                 QStringLiteral("iconSource"), QStringLiteral("negative")}));

    for (int row = 0; row < recent.rowCount(); ++row) {
        const QModelIndex index = recent.index(row, 0);
        const QString icon = recent.data(index, RecentTransactions::IconSourceRole).toString();
        QCOMPARE(icon, expected[row].icon);
        // The resource path: ":" and what follows "qrc:".
        QVERIFY2(QFile::exists(QStringLiteral(":") + icon.mid(4)), qPrintable(icon));
        const qint64 amount = rows[row].credit + rows[row].debit;
        QCOMPARE(recent.data(index, RecentTransactions::AmountRole).toLongLong(), amount);
        QCOMPARE(recent.data(index, RecentTransactions::NegativeRole).toBool(), amount < 0);
        QCOMPARE(recent.data(index, RecentTransactions::AmountTextRole).toString(),
                 BitcoinUnits::format(BitcoinUnits::BTC, amount) + QStringLiteral(" GRC"));
        QCOMPARE(recent.data(index, RecentTransactions::AddressRole).toString(),
                 QString::fromStdString(rows[row].address));
        // Every served role, read: none looks up an address-book label.
        for (const int role : recent.roleNames().keys()) (void)recent.data(index, role);
    }
    QCOMPARE(harness.wallet().m_address_label_calls.load(), 0);

    // The stairstep from the attach limit 21, on the serial lane.
    const std::thread::id gui_thread = std::this_thread::get_id();
    harness.tx_source.clearRecords();
    recent.setVisibleRows(8);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(harness.tx_source.setViewLimitCalls(), 0);
    recent.setVisibleRows(30);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(harness.tx_source.viewLimits(), std::vector<int>{90});
    QCOMPARE(harness.tx_source.viewLimitViews(), std::vector<int>{GRC::VIEW_OVERVIEW});
    QVERIFY(harness.tx_source.setViewLimitThread() != gui_thread);
    recent.setVisibleRows(2);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(harness.tx_source.viewLimits(), (std::vector<int>{90, 6}));

    // Coalesced: one in flight, and one re-post with the latest limit.
    harness.tx_source.clearRecords();
    harness.tx_source.m_set_view_limit_latch = &latch;
    recent.setVisibleRows(30);
    recent.setVisibleRows(2);
    recent.setVisibleRows(40);
    latch.open = true;
    QVERIFY(SettleSerial(runner));
    QCOMPARE(harness.tx_source.viewLimits(), (std::vector<int>{90, 120}));
}

void QmlStatusAdapterTests::recentTransactionsAddressText()
{
    // Every type of record is among the rows.
    const std::vector<TransactionRecord> rows = AddressTextRows();
    for (int type = TransactionRecord::Other; type <= TransactionRecord::MRC; ++type) {
        const auto is_type = [type](const TransactionRecord& row) { return row.type == type; };
        QVERIFY2(std::any_of(rows.begin(), rows.end(), is_type), qPrintable(QString::number(type)));
    }

    // The address book holds the labels that the records carry.
    auto wallet = std::make_unique<AddressBookWallet>();
    AddressBookWallet& book = *wallet;
    for (const TransactionRecord& row : rows) {
        if (!row.label.empty()) book.m_labels[row.address] = row.label;
    }
    qml_test::ModelHarness harness(std::move(wallet));
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    recent.attach(harness.wallet_model, &harness.options, runner);
    QCOMPARE(recent.rowCount(), static_cast<int>(rows.size()));
    QVERIFY(!harness.options.getDisplayAddresses());
    const int role = RoleNamed(recent, "addressText");
    QVERIFY(role != -1);

    // Every served role of every row, read: none looks up an address-book
    // label.
    const auto served_texts = [&] {
        QStringList texts;
        for (int row = 0; row < recent.rowCount(); ++row) {
            const QModelIndex index = recent.index(row, 0);
            for (const int served : recent.roleNames().keys()) (void)recent.data(index, served);
            texts << recent.data(index, role).toString();
        }
        return texts;
    };
    // The text the Widgets overview paints for every row, whose label comes from
    // the address book.
    const auto widgets_texts = [&] {
        const QAbstractItemModel& source = *recent.sourceModel();
        QStringList texts;
        for (int row = 0; row < source.rowCount(); ++row) {
            texts << source.data(source.index(row, 0), Qt::DisplayRole).toString();
        }
        return texts;
    };

    // With the option off: the label and a space; the address alone with no
    // label, and for a receive from other and a send to other whatever their
    // label; "(n/a)" for a type with no address text.
    const QString none = TransactionTableModel::tr("(n/a)");
    const QStringList labels{QStringLiteral("Alice "), QStringLiteral("addrB"), QStringLiteral("<b>Bob</b> "),
                             QStringLiteral("addrD"), QStringLiteral("Erin "), QStringLiteral("Grace "),
                             QStringLiteral("Heidi "), none, none, QStringLiteral("addrJ"), none, none, none};
    QCOMPARE(served_texts(), labels);
    QCOMPARE(book.m_address_label_calls.load(), 0);
    QCOMPARE(widgets_texts(), labels);
    // The address role still serves the raw address.
    for (int row = 0; row < recent.rowCount(); ++row) {
        QCOMPARE(recent.data(recent.index(row, 0), RecentTransactions::AddressRole).toString(),
                 QString::fromStdString(rows[row].address));
    }

    // With the option on: the address follows each label.
    const QModelIndex option = harness.options.index(OptionsModel::DisplayAddresses);
    harness.options.setData(option, true, Qt::EditRole);
    const QStringList both{QStringLiteral("Alice addrA"), QStringLiteral("addrB"), QStringLiteral("<b>Bob</b> addrC"),
                           QStringLiteral("addrD"), QStringLiteral("Erin addrE"), QStringLiteral("Grace addrH"),
                           QStringLiteral("Heidi addrI"), none, none, QStringLiteral("addrJ"), none, none, none};
    book.m_address_label_calls = 0;
    QCOMPARE(served_texts(), both);
    QCOMPARE(book.m_address_label_calls.load(), 0);
    QCOMPARE(widgets_texts(), both);
    for (int row = 0; row < recent.rowCount(); ++row) {
        QCOMPARE(recent.data(recent.index(row, 0), RecentTransactions::AddressRole).toString(),
                 QString::fromStdString(rows[row].address));
    }
    harness.options.setData(option, false, Qt::EditRole);

    // The same records with no label, and none in the address book: the
    // address alone, with the option off and on.
    std::vector<TransactionRecord> unlabelled = rows;
    for (TransactionRecord& row : unlabelled) row.label.clear();
    book.m_labels.clear();
    runner.drain();
    recent.detach();
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, unlabelled);
    recent.attach(harness.wallet_model, &harness.options, runner);
    const QStringList addresses{QStringLiteral("addrA"), QStringLiteral("addrB"), QStringLiteral("addrC"),
                                QStringLiteral("addrD"), QStringLiteral("addrE"), QStringLiteral("addrH"),
                                QStringLiteral("addrI"), none, none, QStringLiteral("addrJ"), none, none, none};
    book.m_address_label_calls = 0;
    QCOMPARE(served_texts(), addresses);
    QCOMPARE(book.m_address_label_calls.load(), 0);
    QCOMPARE(widgets_texts(), addresses);
    harness.options.setData(option, true, Qt::EditRole);
    book.m_address_label_calls = 0;
    QCOMPARE(served_texts(), addresses);
    QCOMPARE(book.m_address_label_calls.load(), 0);
    QCOMPARE(widgets_texts(), addresses);
}

void QmlStatusAdapterTests::recentTransactionsDisplayAddresses()
{
    qml_test::ModelHarness harness;
    const std::vector<TransactionRecord> rows = AddressTextRows();
    const int last = static_cast<int>(rows.size()) - 1;
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    recent.attach(harness.wallet_model, &harness.options, runner);
    const int role = RoleNamed(recent, "addressText");
    QVERIFY(role != -1);
    QCOMPARE(recent.data(recent.index(0, 0), role).toString(), QStringLiteral("Alice "));

    const QModelIndex option = harness.options.index(OptionsModel::DisplayAddresses);
    QSignalSpy changed(&recent, &QAbstractItemModel::dataChanged);

    // The option on: one dataChanged over every row, for the address text
    // alone, and the labelled row now ends in its address.
    harness.options.setData(option, true, Qt::EditRole);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.at(0).at(0).toModelIndex(), recent.index(0, 0));
    QCOMPARE(changed.at(0).at(1).toModelIndex(), recent.index(last, 0));
    QCOMPARE(changed.at(0).at(2).value<QList<int>>(), QList<int>{role});
    QCOMPARE(recent.data(recent.index(0, 0), role).toString(), QStringLiteral("Alice addrA"));

    // Off again: the same emission, and the label alone.
    changed.clear();
    harness.options.setData(option, false, Qt::EditRole);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.at(0).at(0).toModelIndex(), recent.index(0, 0));
    QCOMPARE(changed.at(0).at(1).toModelIndex(), recent.index(last, 0));
    QCOMPARE(changed.at(0).at(2).value<QList<int>>(), QList<int>{role});
    QCOMPARE(recent.data(recent.index(0, 0), role).toString(), QStringLiteral("Alice "));

    // An options row after the display-addresses one (coin control) emits
    // nothing.
    changed.clear();
    harness.options.setData(harness.options.index(OptionsModel::CoinControlFeatures), true, Qt::EditRole);
    QCOMPARE(changed.count(), 0);

    // A range of options rows that spans the display-addresses one (from
    // the display unit to the language) emits once, like a change of that
    // row alone.
    changed.clear();
    emit harness.options.dataChanged(harness.options.index(OptionsModel::DisplayUnit),
                                     harness.options.index(OptionsModel::Language));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.at(0).at(0).toModelIndex(), recent.index(0, 0));
    QCOMPARE(changed.at(0).at(1).toModelIndex(), recent.index(last, 0));
    QCOMPARE(changed.at(0).at(2).value<QList<int>>(), QList<int>{role});
    QCOMPARE(recent.data(recent.index(0, 0), role).toString(), QStringLiteral("Alice "));

    // A detach drops the connection: after a second attach one change emits
    // once.
    runner.drain();
    recent.detach();
    recent.attach(harness.wallet_model, &harness.options, runner);
    changed.clear();
    harness.options.setData(option, true, Qt::EditRole);
    QCOMPARE(changed.count(), 1);

    // With no rows, a change emits nothing.
    runner.drain();
    recent.detach();
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, {});
    recent.attach(harness.wallet_model, &harness.options, runner);
    QCOMPARE(recent.rowCount(), 0);
    changed.clear();
    harness.options.setData(option, false, Qt::EditRole);
    QCOMPARE(changed.count(), 0);
}

void QmlStatusAdapterTests::recentTransactionsLabelEdit()
{
    qml_test::ModelHarness harness;
    const std::vector<TransactionRecord> rows = AddressTextRows();
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    recent.attach(harness.wallet_model, &harness.options, runner);
    const int role = RoleNamed(recent, "addressText");
    QVERIFY(role != -1);
    const int row = 2;
    QCOMPARE(recent.data(recent.index(row, 0), role).toString(), QStringLiteral("<b>Bob</b> "));

    // The store's change event for the row after an address-book edit: the
    // record with its new label. The seed's high-water mark is 0, so the
    // event's seqno 1 is applied.
    TransactionRecord edited = rows[row];
    edited.label = "Carol";
    QSignalSpy changed(&recent, &QAbstractItemModel::dataChanged);
    std::vector<GRC::WalletEvent> events;
    events.push_back(GRC::WalletEvent{1, 0, GRC::RowsChangedPayload{GRC::VIEW_OVERVIEW, 0, row, 1, {edited}}});
    emit harness.wallet_model.walletEventsDrained(events);

    QCOMPARE(changed.count(), 1);
    QVERIFY(changed.at(0).at(0).toModelIndex().row() <= row);
    QVERIFY(changed.at(0).at(1).toModelIndex().row() >= row);
    QCOMPARE(recent.data(recent.index(row, 0), role).toString(), QStringLiteral("Carol "));
    QCOMPARE(recent.data(recent.index(0, 0), role).toString(), QStringLiteral("Alice "));
    QCOMPARE(harness.wallet().m_address_label_calls.load(), 0);
}

void QmlStatusAdapterTests::recentTransactionsTxid()
{
    qml_test::ModelHarness harness;
    const uint256 first = uint256S("0a01");
    const uint256 second = uint256S("0a02");
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, {TransactionRecord(first, 2), TransactionRecord(second, 1)});

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    QCOMPARE(recent.txidAt(0), QString());

    recent.attach(harness.wallet_model, &harness.options, runner);
    QCOMPARE(recent.rowCount(), 2);
    QCOMPARE(recent.txidAt(0), QString::fromStdString(first.GetHex()));
    QCOMPARE(recent.txidAt(1), QString::fromStdString(second.GetHex()));
    QCOMPARE(recent.txidAt(2), QString());
    QCOMPARE(recent.txidAt(-1), QString());

    recent.detach();
    QCOMPARE(recent.txidAt(0), QString());
}

void QmlStatusAdapterTests::widgetsAddressTextStillReadsWallet()
{
    // For each record of AddressTextRows(), in its order: a label for its
    // address in the address book, never the record's own; the address text with
    // no label; whether that text takes a label; the type's text; and the whole
    // tooltip, where %1 stands for the address text.
    struct Expected {
        QString book;
        QString address;
        bool takes_label;
        QString type;
        QString tooltip;
    };
    const QString none = QStringLiteral("(n/a)");
    const std::vector<Expected> expected{
        {QStringLiteral("Ann"), QStringLiteral("addrA"), true, QStringLiteral("Received with"),
         QStringLiteral("Offline\nReceived with %1: Funds received.")},
        {QStringLiteral("Beth"), QStringLiteral("addrB"), true, QStringLiteral("Received with"),
         QStringLiteral("Offline\nReceived with %1: Funds received.")},
        {QStringLiteral("Cleo"), QStringLiteral("addrC"), true, QStringLiteral("Sent to"),
         QStringLiteral("Offline\nSent to %1: Funds sent to another address.")},
        {QStringLiteral("Dora"), QStringLiteral("addrD"), false, QStringLiteral("Received from"),
         QStringLiteral("Offline\nReceived from %1: Funds received.")},
        {QStringLiteral("Eve"), QStringLiteral("addrE"), true, QStringLiteral("Mined - Unknown"),
         QStringLiteral("Offline\nMined - Unknown: Mined transaction of unknown type.")},
        {QStringLiteral("Hugo"), QStringLiteral("addrH"), true, QStringLiteral("Payment to yourself"),
         QStringLiteral("Offline\nPayment to yourself: Payment to yourself (e.g. change consolidation).")},
        {QStringLiteral("Iris"), QStringLiteral("addrI"), true, QStringLiteral("Message"),
         QStringLiteral("Offline\nMessage: On-chain message transaction.")},
        {QStringLiteral("Finn"), none, false, QStringLiteral("Poll"),
         QStringLiteral("Offline\nPoll: On-chain poll creation transaction.")},
        {QStringLiteral("Gwen"), none, false, QStringLiteral("Beacon Advertisement"),
         QStringLiteral("Offline\nBeacon Advertisement: Beacon advertisement linking your CPID to your wallet.")},
        {QStringLiteral("Jack"), QStringLiteral("addrJ"), false, QStringLiteral("Sent to"),
         QStringLiteral("Offline\nSent to %1: Funds sent to another address.")},
        {QStringLiteral("Kim"), none, false, QString(),
         QStringLiteral("Offline\n: Transaction with mixed inputs and outputs.")},
        {QStringLiteral("Leo"), none, false, QStringLiteral("Vote"),
         QStringLiteral("Offline\nVote: On-chain vote transaction.")},
        {QStringLiteral("Mia"), none, false, QStringLiteral("Manual Rewards Claim Request"),
         QStringLiteral("Offline\nManual Rewards Claim Request: "
                        "Manual Rewards Claim request submitted to the network.")},
    };
    const std::vector<TransactionRecord> rows = AddressTextRows();
    QCOMPARE(rows.size(), expected.size());
    std::map<std::string, std::string> labels;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!expected[i].book.isEmpty()) labels[rows[i].address] = expected[i].book.toStdString();
    }
    auto wallet = std::make_unique<AddressBookWallet>();
    AddressBookWallet& book = *wallet;
    qml_test::ModelHarness harness(std::move(wallet));
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    recent.attach(harness.wallet_model, &harness.options, runner);
    QAbstractItemModel* source = recent.sourceModel();
    QVERIFY(source);
    QCOMPARE(source->rowCount(), static_cast<int>(rows.size()));

    // Every row is read four times: with the display-addresses option off and
    // on, and each time with the labels in the address book and with an empty
    // one. The records keep their own labels, and no text has one of those. A
    // text that takes a label asks the wallet for it once per read; the others
    // never ask.
    const auto calls = [&] { return book.m_address_label_calls.load(); };
    const TransactionTableModel& formatter = *harness.wallet_model.getTransactionTableModel();
    const QModelIndex option = harness.options.index(OptionsModel::DisplayAddresses);
    for (const bool display_addresses : {false, true}) {
        harness.options.setData(option, display_addresses, Qt::EditRole);
        QCOMPARE(harness.options.getDisplayAddresses(), display_addresses);
        for (const bool in_book : {true, false}) {
            book.m_labels = in_book ? labels : std::map<std::string, std::string>{};
            for (int row = 0; row < source->rowCount(); ++row) {
                const TransactionRecord& record = rows[row];
                const Expected& want = expected[row];
                QString label;
                if (in_book && want.takes_label && !want.book.isEmpty()) label = want.book + QLatin1Char(' ');
                const QString text = label + want.address;
                const int lookups = want.takes_label ? 1 : 0;
                const bool in_tooltip = want.tooltip.contains(QStringLiteral("%1"));

                // The overview model's display text, which the Widgets overview
                // paints: the address follows a label only with the option on.
                int before = calls();
                QCOMPARE(source->data(source->index(row, 0), Qt::DisplayRole).toString(),
                         label.isEmpty() || display_addresses ? text : label);
                QCOMPARE(calls(), before + lookups);

                // The option changes none of the other texts: the edit text, the
                // tooltip, which names the address of a plain send or receive
                // only, and the accessible texts of the address column and of the
                // whole row. In them the address follows a label too.
                before = calls();
                QCOMPARE(formatter.formatRole(&record, TransactionTableModel::ToAddress, Qt::EditRole).toString(), text);
                QCOMPARE(calls(), before + lookups);

                before = calls();
                QCOMPARE(formatter.formatRole(&record, TransactionTableModel::ToAddress, Qt::ToolTipRole).toString(),
                         QString(want.tooltip).replace(QStringLiteral("%1"), text));
                QCOMPARE(calls(), before + (in_tooltip ? lookups : 0));

                before = calls();
                QCOMPARE(formatter.formatRole(&record, TransactionTableModel::ToAddress, Qt::AccessibleTextRole).toString(),
                         QStringLiteral("Address: ") + text);
                QCOMPARE(calls(), before + lookups);

                before = calls();
                QCOMPARE(formatter.formatRole(&record, TransactionTableModel::Status, Qt::AccessibleTextRole).toString(),
                         QStringLiteral(", ") + want.type + QLatin1Char(' ') + text +
                             QStringLiteral(", amount [1.00], unconfirmed"));
                QCOMPARE(calls(), before + lookups);
            }
        }
    }
}

void QmlStatusAdapterTests::researcherModeAndLimit()
{
    qml_test::ModelHarness harness;
    ResearcherSummary researcher(1);
    qml_test::ScopeExit detach([&] { researcher.detach(); });
    researcher.attach(harness.researcher, &harness.options);

    const auto set = [&](const interfaces::ResearcherSnapshot& snapshot) {
        harness.researcher_context.m_snapshot = snapshot;
        harness.pushResearcher();
    };

    interfaces::ResearcherSnapshot solo;
    solo.has_eligible_projects = true;
    set(solo);
    QCOMPARE(researcher.mode(), ResearcherSummary::Solo);
    QCOMPARE(researcher.modeText(), QStringLiteral("CPID"));
    QVERIFY(researcher.showMagnitude());

    // An active beacon: the tooltip is rich text, so its lines break with
    // <br>.
    interfaces::ResearcherSnapshot active = solo;
    active.beacon_present = true;
    active.has_active_beacon = true;
    set(active);
    QVERIFY2(researcher.beaconToolTip().contains(QStringLiteral("<br>")) && !researcher.beaconToolTip().contains(QLatin1Char('\n')), qPrintable(researcher.beaconToolTip()));

    // Pool projects without the detected pool mode: the mode follows the
    // projects.
    interfaces::ResearcherSnapshot pool;
    pool.has_pool_projects = true;
    pool.detected_pool_mode = false;
    set(pool);
    QCOMPARE(researcher.mode(), ResearcherSummary::Pool);
    QCOMPARE(researcher.modeText(), QStringLiteral("Pool"));
    QVERIFY(!researcher.showMagnitude());

    set(interfaces::ResearcherSnapshot{});
    QCOMPARE(researcher.mode(), ResearcherSummary::StakingOnly);
    QCOMPARE(researcher.modeText(), QStringLiteral("Staking Only"));

    interfaces::ResearcherSnapshot near_limit;
    near_limit.accrual_near_limit = 100;
    near_limit.accrual = 150;
    set(near_limit);
    QVERIFY(researcher.accrualNearLimit());
    near_limit.accrual = 50;
    set(near_limit);
    QVERIFY(!researcher.accrualNearLimit());

    interfaces::ResearcherSnapshot noncruncher;
    noncruncher.configured_for_noncruncher_mode = true;
    set(noncruncher);
    QVERIFY(!researcher.beaconVisible());
}

void QmlStatusAdapterTests::pollTitleRefresh()
{
    qml_test::ModelHarness harness;
    harness.voting_manager.setCurrentPollTitle("first");
    // Polls wait for the sync (VotingModel::available).
    harness.pushSynced();
    QmlCallRunner runner(TestPolicy());
    VotingSummary voting(1, 50ms);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        voting.detach();
    });
    voting.attach(harness.voting, harness.voting_manager, runner);
    QVERIFY(qml_test::PumpUntil([&] { return voting.currentPollTitle() == QStringLiteral("first"); }, 2s));

    // The timer refreshes it with no newPollReceived.
    harness.voting_manager.setCurrentPollTitle("second");
    QVERIFY2(qml_test::PumpUntil([&] { return voting.currentPollTitle() == QStringLiteral("second"); }, 2s),
             "the refresh timer did not read the new title");

    // The adapter's copy of the model's rule (the cut to 80 characters and the
    // '_' mapping) against the model's own result.
    const std::string long_title = std::string(60, 'a') + "_" + std::string(39, 'b');
    harness.voting_manager.setCurrentPollTitle(long_title);
    const QString expected = harness.voting.getCurrentPollTitle();
    QCOMPARE(expected.size(), qsizetype(80));
    QVERIFY2(qml_test::PumpUntil([&] { return voting.currentPollTitle() == expected; }, 2s),
             qPrintable(voting.currentPollTitle()));
}

void QmlStatusAdapterTests::updateCheckLaneAndGates()
{
    const QString config_reason = QStringLiteral(
        "Version information and update check has been disabled by config or startup parameter.");
    const QString no_response = QStringLiteral("No response from GitHub - check network connectivity.");
    const std::thread::id gui_thread = std::this_thread::get_id();

    // Mainnet: the check runs on the pooled lane, once at a time.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        qml_test::Latch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            ReapPool();
            harness.node.m_update_check_latch = nullptr;
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return about.updateCheckAvailable(); }, 2s));

        QSignalSpy finished(&about, &AboutInfo::updateCheckFinished);
        harness.node.m_update_check_latch = &latch;
        const quint64 id = about.checkForUpdate();
        QVERIFY(id != 0);
        QVERIFY(about.updateCheckRunning());
        QCOMPARE(about.pendingRequestId(), id);
        QVERIFY2(SerialProbe(runner), "a held update check delayed the serial lane");
        QCOMPARE(about.checkForUpdate(), quint64{0});
        latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, 2s));
        ReapPool();
        QCOMPARE(harness.node.m_update_check_calls.load(), 1);
        QVERIFY(harness.node.updateCheckThread() != gui_thread);
        QCOMPARE(finished.at(0).at(0).toULongLong(), id);
        QCOMPARE(finished.at(0).at(1).toString(), no_response);
        QVERIFY(!about.updateCheckRunning());
        QCOMPARE(about.pendingRequestId(), quint64{0});
    }

    // Not mainnet: unavailable, and no check runs.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.setClientVersion("v1.0");
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return !about.fullVersion().isEmpty(); }, 2s));
        QVERIFY(!about.updateCheckAvailable());
        QCOMPARE(about.checkForUpdate(), quint64{0});
        QCOMPARE(about.updateCheckDisabledReason(), QStringLiteral("Version information is only available on mainnet."));
        ReapPool();
        QCOMPARE(harness.node.m_update_check_calls.load(), 0);
    }

    // The node's setting, set before attach.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        harness.node.m_settings["disableupdatecheck"] = "1";
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return !about.fullVersion().isEmpty(); }, 2s));
        QVERIFY(!about.updateCheckAvailable());
        QCOMPARE(about.updateCheckDisabledReason(), config_reason);
    }

    // The node's setting, flipped at run time: an empty result reads as the
    // configuration reason.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return about.updateCheckAvailable(); }, 2s));
        harness.node.m_settings["disableupdatecheck"] = "1";
        QSignalSpy finished(&about, &AboutInfo::updateCheckFinished);
        QVERIFY(about.checkForUpdate() != 0);
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, 2s));
        QCOMPARE(finished.at(0).at(1).toString(), config_reason);
    }

    // This process's flag alone.
    {
        gArgs.ForceSetArg("-disableupdatecheck", "1");
        qml_test::ScopeExit clear_arg([] { gArgs.ClearForcedArg("-disableupdatecheck"); });
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return !about.fullVersion().isEmpty(); }, 2s));
        QVERIFY(!about.updateCheckAvailable());
        QCOMPARE(about.updateCheckDisabledReason(), config_reason);
        QCOMPARE(about.checkForUpdate(), quint64{0});
        ReapPool();
        QCOMPARE(harness.node.m_update_check_calls.load(), 0);
    }

    // (f) Each About open re-reads the node's setting.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        harness.node.m_settings["disableupdatecheck"] = "1";
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil(
            [&] { return !about.updateCheckAvailable() && !about.fullVersion().isEmpty(); }, 2s));
        harness.node.m_settings["disableupdatecheck"] = "0";
        about.refreshUpdateCheck();
        QVERIFY2(qml_test::PumpUntil([&] { return about.updateCheckAvailable(); }, 2s),
                 "refreshUpdateCheck did not re-read the node's setting");
    }

    // (g) ... and this process's flag.
    {
        gArgs.ForceSetArg("-disableupdatecheck", "1");
        qml_test::ScopeExit clear_arg([] { gArgs.ClearForcedArg("-disableupdatecheck"); });
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return !about.fullVersion().isEmpty(); }, 2s));
        QVERIFY(!about.updateCheckAvailable());
        QCOMPARE(about.updateCheckDisabledReason(), config_reason);
        gArgs.ClearForcedArg("-disableupdatecheck");
        about.refreshUpdateCheck();
        QVERIFY2(qml_test::PumpUntil([&] { return about.updateCheckAvailable(); }, 2s),
                 "refreshUpdateCheck did not re-read this process's flag");
    }

    // (h) The node read is coalesced: three refreshes, two reads.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return !about.fullVersion().isEmpty(); }, 2s));
        QVERIFY(SerialProbe(runner));
        const int before = harness.node.m_disable_update_check_reads;
        about.refreshUpdateCheck();
        about.refreshUpdateCheck();
        about.refreshUpdateCheck();
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_disable_update_check_reads - before >= 2; }, 2s));
        QVERIFY(SerialProbe(runner));
        QCOMPARE(harness.node.m_disable_update_check_reads - before, 2);
    }
}

void QmlStatusAdapterTests::detachOrder()
{
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        QVERIFY(SettleSerial(fe.callRunner()));
        const int level = fe.provider().clientStatus().connectionLevel();
        QVERIFY2(qml_test::PumpUntil([&] { return fe.provider().settings().loaded(); }, 2s), "Settings");

        // detachWallet destroys the OverviewTxModel and the DetailedTxModel,
        // which unregister their views while the transaction source is alive.
        fe.detachModels();
        QCOMPARE(harness.tx_source.unregisteredViews(), (std::vector<int>{GRC::VIEW_OVERVIEW, GRC::VIEW_DETAILED}));
        QVERIFY(!fe.provider().settings().loaded());

        // A detached adapter no longer follows its model.
        emit harness.client.numConnectionsChanged(3);
        QCOMPARE(fe.provider().clientStatus().connectionLevel(), level);
    }

    // A detach() with no attach() before it returns cleanly.
    {
        Clipboard clipboard(1);
        ClientStatus status(1);
        WalletSummary summary(1, clipboard);
        ResearcherSummary researcher(1);
        RecentTransactions recent(1);
        VotingSummary voting(1);
        AboutInfo about(1);
        qml_test::QueuingFrontEnd shell_frontend;
        ShellAdapter shell(shell_frontend, 1);
        WalletPromptLatch prompt_latch;
        WalletOpGate gate(1, prompt_latch);
        SettingsAdapter settings(1, shell, gate);
        status.detach();
        summary.detach();
        researcher.detach();
        recent.detach();
        voting.detach();
        about.detach();
        settings.detach();
        QVERIFY(!settings.loaded());
    }

    // Attached with no options model, Settings stays unloaded and saves nothing.
    {
        qml_test::ModelHarness harness;
        QmlCallRunner runner(TestPolicy());
        qml_test::QueuingFrontEnd shell_frontend;
        ShellAdapter shell(shell_frontend, 1);
        WalletPromptLatch prompt_latch;
        WalletOpGate gate(1, prompt_latch);
        SettingsAdapter settings(1, shell, gate);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            settings.detach();
        });
        settings.attach(harness.client, nullptr, runner);
        settings.setContractChangeToInput(true);
        settings.reload();
        QVERIFY(SettleSerial(runner));
        QVERIFY(!settings.loaded());
        QVERIFY(!settings.apply());
        QVERIFY(harness.node.changeCalls().empty());
    }

    // Every invokable is safe on a front end that never attached.
    {
        const bool old_quit = qApp->quitOnLastWindowClosed();
        qApp->setQuitOnLastWindowClosed(false);
        qml_test::ScopeExit restore_quit([old_quit] { qApp->setQuitOnLastWindowClosed(old_quit); });
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        fe.construct();
        QVERIFY2(fe.rootObject(), "the root did not load");
        fe.showMain(false);
        qml_test::PumpFor(100ms);

        QmlProvider& provider = fe.provider();
        provider.recentTransactions().setVisibleRows(30);
        QCOMPARE(provider.aboutInfo().checkForUpdate(), quint64{0});
        QVERIFY(!provider.walletSummary().copyAmount(WalletSummary::Balance));
        provider.walletSummary().setMaskValues(true);
        provider.aboutInfo().refreshUpdateCheck();
        SettingsAdapter& settings = provider.settings();
        settings.reload();
        QVERIFY(!settings.apply());
        settings.discard();
        settings.leave();
        QVERIFY(!settings.openConfigFile());
        SideStakeListModel& side_stakes = settings.sideStakeList();
        QVERIFY(!side_stakes.add(QStringLiteral("x"), QStringLiteral("1"), QString()));
        QVERIFY(!side_stakes.edit(0, QStringLiteral("1"), QString()));
        QVERIFY(!side_stakes.remove(0));
        side_stakes.refresh();
        QVERIFY(!settings.loaded());
        qml_test::PumpFor(50ms);
        QVERIFY(qml_test::g_rethrown.empty());
        QVERIFY(qml_test::g_failed.empty());
    }
}

void QmlStatusAdapterTests::detachDropsReadsAndReattachReads()
{
    // Each part detaches an adapter while one of its reads is in flight:
    // posted, and held on a fake's latch or queued behind a held serial call.
    // The read is then released and runs to its end, and the runner delivers
    // it as it delivers any read, but detach() moved the adapter's epoch: no
    // value the delivery sets changes and none of its signals is emitted.
    // Parts 2, 3, 6, 7, 9, 10 and 11 then attach the same adapter again. The
    // dropped delivery left the read's in-flight mark, or the pending check,
    // set, so the adapter reads again only because attach() clears it; part 6
    // also needs attach() to reset the limit last posted.

    // ClientStatus's attach read (deliverHydrate).
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        // What the delivery would show: the pushed blocks, difficulty and
        // miner state, and the node's connection count and warnings.
        harness.push([](interfaces::GuiStateSnapshot& next) {
            next.height = 1234;
            next.peers_height = 1230;
            next.difficulty = 7.5;
            next.staking = true;
            next.coin_weight = 42;
            next.net_weight = 400;
        });
        harness.node.m_node_count = 8;
        harness.node.setWarnings("W");
        qml_test::Latch latch;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.node.m_warnings_latch = nullptr;
        });
        // The hydrate waits in getWarnings.
        harness.node.m_warnings_latch = &latch;
        status.attach(harness.client, runner);
        const QString warnings = status.statusBarWarnings();
        QSignalSpy blocks_changed(&status, &ClientStatus::blocksChanged);
        QSignalSpy connections_changed(&status, &ClientStatus::connectionsChanged);
        QSignalSpy weights_changed(&status, &ClientStatus::weightsChanged);
        QSignalSpy warnings_changed(&status, &ClientStatus::warningsChanged);
        QSignalSpy sync_changed(&status, &ClientStatus::syncChanged);
        QSignalSpy staking_changed(&status, &ClientStatus::stakingChanged);
        status.detach();
        latch.open = true;
        // The hydrate ran to its end.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_warnings_calls >= 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.numBlocks(), 0);
        QCOMPARE(status.numConnections(), 0);
        QCOMPARE(status.difficulty(), 0.0);
        QCOMPARE(status.stakingState(), ClientStatus::UnableToStake);
        QCOMPARE(status.statusBarWarnings(), warnings);
        QCOMPARE(blocks_changed.count(), 0);
        QCOMPARE(connections_changed.count(), 0);
        QCOMPARE(weights_changed.count(), 0);
        QCOMPARE(warnings_changed.count(), 0);
        QCOMPARE(sync_changed.count(), 0);
        QCOMPARE(staking_changed.count(), 0);
    }

    // ClientStatus's status read (deliverStatusRead).
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        qml_test::Latch latch;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.node.m_warnings_latch = nullptr;
        });
        status.attach(harness.client, runner);
        QVERIFY(SettleSerial(runner));
        // What the delivery would show: the node's count, not the signal's,
        // and the node's warnings.
        harness.node.m_node_count = 8;
        harness.node.setWarnings("W");
        harness.node.m_warnings_latch = &latch;
        const int before = harness.node.m_warnings_calls;
        // The signal sets its own count and posts the read, which waits in
        // getWarnings.
        emit harness.client.numConnectionsChanged(3);
        QCOMPARE(status.numConnections(), 3);
        const QString warnings = status.statusBarWarnings();
        QSignalSpy connections_changed(&status, &ClientStatus::connectionsChanged);
        QSignalSpy warnings_changed(&status, &ClientStatus::warningsChanged);
        QSignalSpy sync_changed(&status, &ClientStatus::syncChanged);
        status.detach();
        latch.open = true;
        // The status read ran to its end.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_warnings_calls >= before + 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.numConnections(), 3);
        QCOMPARE(status.statusBarWarnings(), warnings);
        QCOMPARE(connections_changed.count(), 0);
        QCOMPARE(warnings_changed.count(), 0);
        QCOMPARE(sync_changed.count(), 0);

        // Attached again, a connection signal posts a status read that runs
        // and sets the node's count.
        const int at_attach = harness.node.m_warnings_calls;
        status.attach(harness.client, runner);
        QVERIFY(SettleSerial(runner));
        // The hydrate's own getWarnings call.
        QCOMPARE(harness.node.m_warnings_calls.load(), at_attach + 1);
        emit harness.client.numConnectionsChanged(5);
        QCOMPARE(status.numConnections(), 5);
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_warnings_calls >= at_attach + 2; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.numConnections(), 8);
        QCOMPARE(harness.node.m_warnings_calls.load(), at_attach + 2);
    }

    // ClientStatus's scraper read (deliverScraperRead).
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        // A snapshot time, so the convergence event below would read as
        // converged.
        interfaces::ScraperConvergenceSnapshot snapshot;
        snapshot.time = 1700000000;
        harness.node.setScraperSnapshot(snapshot);
        qml_test::Latch latch;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            ReapPool();
            harness.node.m_scraper_latch = nullptr;
        });
        status.attach(harness.client, runner);
        // The attach's scraper read has been delivered: its pooled delivery
        // is queued before the probe's.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_scraper_calls >= 1; }, 2s));
        ReapPool();
        QVERIFY(SerialProbe(runner));
        // The event's read waits in getScraperConvergenceSnapshot.
        harness.node.m_scraper_latch = &latch;
        const int before = harness.node.m_scraper_calls;
        emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Convergence), CT_NEW);
        QCOMPARE(status.scraperState(), ClientStatus::Waiting);
        const QString tooltip = status.scraperToolTip();
        QSignalSpy scraper_changed(&status, &ClientStatus::scraperChanged);
        status.detach();
        latch.open = true;
        // The scraper read ran to its end, and its delivery is queued before
        // the probe's.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_scraper_calls >= before + 1; }, 2s));
        ReapPool();
        QVERIFY(SerialProbe(runner));
        QCOMPARE(status.scraperState(), ClientStatus::Waiting);
        QCOMPARE(status.scraperToolTip(), tooltip);
        QCOMPARE(scraper_changed.count(), 0);

        // Attached again, the attach's scraper read runs and shows the
        // snapshot's current event, now a convergence.
        snapshot.current_event_type = static_cast<int>(scrapereventtypes::Convergence);
        snapshot.current_event_status = CT_NEW;
        harness.node.setScraperSnapshot(snapshot);
        const int at_attach = harness.node.m_scraper_calls;
        status.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_scraper_calls >= at_attach + 1; }, 2s));
        ReapPool();
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.scraperState(), ClientStatus::Converged);
        QCOMPARE(scraper_changed.count(), 1);
    }

    // WalletSummary's lock-state read (deliverLock).
    {
        qml_test::ModelHarness harness;
        // What the delivery would show: a locked wallet.
        harness.wallet().m_lock_state.crypted = true;
        harness.wallet().m_lock_state.locked = true;
        qt_test::FakeLatch latch;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_lock_state_latch = nullptr;
        });
        // The lock-state read waits in getLockState; the balance read queues
        // behind it, with zero balances that would change nothing.
        harness.wallet().m_lock_state_latch = &latch;
        summary.attach(harness.wallet_model, &harness.options, runner);
        QVERIFY(!summary.encryptionStatusKnown());
        QSignalSpy status_changed(&summary, &WalletSummary::encryptionStatusChanged);
        QSignalSpy known_changed(&summary, &WalletSummary::encryptionStatusKnownChanged);
        summary.detach();
        latch.open = true;
        // The lock-state read ran to its end.
        QVERIFY(qml_test::PumpUntil(
            [&] { return harness.wallet().m_lock_state_thread.load() != std::thread::id{}; }, 2s));
        QVERIFY(SettleSerial(runner));
        QVERIFY(!summary.encryptionStatusKnown());
        QCOMPARE(summary.encryptionStatus(), WalletSummary::Unencrypted);
        QCOMPARE(status_changed.count(), 0);
        QCOMPARE(known_changed.count(), 0);
    }

    // WalletSummary's balance read (deliverBalances).
    {
        qml_test::ModelHarness harness;
        // What the delivery would show.
        harness.wallet().m_balance = 5 * COIN;
        harness.wallet().m_stake = 2 * COIN;
        harness.wallet().m_unconfirmed_balance = 3 * COIN;
        harness.wallet().m_immature_balance = 4 * COIN;
        qt_test::FakeLatch latch;
        QmlCallRunner runner(TestPolicy());
        Clipboard clipboard(1);
        WalletSummary summary(1, clipboard);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            summary.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_balance_latch = nullptr;
        });
        // The lock-state read is delivered; the balance read after it waits
        // in tryGetBalances.
        harness.wallet().m_balance_latch = &latch;
        summary.attach(harness.wallet_model, &harness.options, runner);
        QVERIFY(qml_test::PumpUntil([&] { return summary.encryptionStatusKnown(); }, 2s));
        QSignalSpy balances_changed(&summary, &WalletSummary::balancesChanged);
        summary.detach();
        latch.open = true;
        // The balance read ran to its end.
        QVERIFY(qml_test::PumpUntil(
            [&] { return harness.wallet().m_balance_thread.load() != std::thread::id{}; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(summary.balance(), qint64{0});
        QCOMPARE(summary.stake(), qint64{0});
        QCOMPARE(summary.unconfirmedBalance(), qint64{0});
        QCOMPARE(summary.immatureBalance(), qint64{0});
        QCOMPARE(balances_changed.count(), 0);
    }

    // RecentTransactions's limit change (deliverLimit).
    {
        qml_test::ModelHarness harness;
        qt_test::FakeLatch latch;
        QmlCallRunner runner(TestPolicy());
        RecentTransactions recent(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            recent.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.tx_source.m_set_view_limit_latch = nullptr;
        });
        recent.attach(harness.wallet_model, &harness.options, runner);
        // The change from the attach limit 21 to 90 waits in setViewLimit,
        // and a second change, to 6, marks it for a re-post at its delivery.
        harness.tx_source.m_set_view_limit_latch = &latch;
        recent.setVisibleRows(30);
        recent.setVisibleRows(2);
        QCOMPARE(harness.tx_source.setViewLimitCalls(), 0);
        recent.detach();
        latch.open = true;
        // The change ran to its end.
        QVERIFY(qml_test::PumpUntil([&] { return harness.tx_source.setViewLimitCalls() >= 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        // No re-post of the limit 6 followed it.
        QCOMPARE(harness.tx_source.viewLimits(), std::vector<int>{90});

        // Attached again at the attach limit 21, a change to 90 reaches
        // setViewLimit.
        recent.attach(harness.wallet_model, &harness.options, runner);
        recent.setVisibleRows(30);
        QVERIFY(qml_test::PumpUntil([&] { return harness.tx_source.setViewLimitCalls() >= 2; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(harness.tx_source.viewLimits(), (std::vector<int>{90, 90}));
    }

    // VotingSummary's title read (deliverRead).
    {
        qml_test::ModelHarness harness;
        // What the delivery would show: polls are available, with a title.
        harness.voting_manager.setCurrentPollTitle("first");
        harness.pushSynced();
        qt_test::FakeLatch latch;
        QmlCallRunner runner(TestPolicy());
        // The default refresh interval: no timer read falls inside the test.
        VotingSummary voting(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            voting.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.voting_manager.m_current_poll_title_latch = nullptr;
        });
        // The attach read waits in currentPollTitle.
        harness.voting_manager.m_current_poll_title_latch = &latch;
        voting.attach(harness.voting, harness.voting_manager, runner);
        QSignalSpy title_changed(&voting, &VotingSummary::currentPollTitleChanged);
        voting.detach();
        latch.open = true;
        // The title read ran to its end.
        QVERIFY(qml_test::PumpUntil([&] { return harness.voting_manager.m_current_poll_title_calls >= 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(voting.currentPollTitle(), QString());
        QCOMPARE(title_changed.count(), 0);

        // Attached again, the attach's title read runs and shows the title.
        voting.attach(harness.voting, harness.voting_manager, runner);
        QVERIFY(qml_test::PumpUntil([&] { return voting.currentPollTitle() == QStringLiteral("first"); }, 2s));
        QCOMPARE(harness.voting_manager.m_current_poll_title_calls.load(), 2);
        QCOMPARE(title_changed.count(), 1);
    }

    // AboutInfo's attach read (deliverHydrate).
    {
        qml_test::ModelHarness harness;
        // What the delivery would show: a version, on mainnet, where the
        // update check is available.
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        // No call of this read waits on a latch, so a call held on the serial
        // lane holds it, and the read queues behind that call.
        qml_test::Latch latch;
        std::atomic<bool> holding{false};
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        qml_test::ScopeExit unlatch([&] { latch.open = true; });
        QVERIFY(runner.postSerial(
            [&] {
                holding = true;
                latch.wait();
            },
            [] {}));
        QVERIFY(qml_test::PumpUntil([&] { return holding.load(); }, 2s));
        const int before = harness.node.m_disable_update_check_reads;
        about.attach(harness.client, runner);
        QSignalSpy version_changed(&about, &AboutInfo::fullVersionChanged);
        QSignalSpy available_changed(&about, &AboutInfo::updateCheckAvailableChanged);
        about.detach();
        latch.open = true;
        // The attach read ran to its end: it read the node's setting.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_disable_update_check_reads >= before + 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(about.fullVersion(), QString());
        QVERIFY(!about.updateCheckAvailable());
        QCOMPARE(version_changed.count(), 0);
        QCOMPARE(available_changed.count(), 0);
    }

    // AboutInfo's setting read (deliverSettingRead).
    {
        qml_test::ModelHarness harness;
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        // No call of this read waits on a latch either: it queues behind a
        // call held on the serial lane.
        qml_test::Latch latch;
        std::atomic<bool> holding{false};
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        qml_test::ScopeExit unlatch([&] { latch.open = true; });
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return about.updateCheckAvailable(); }, 2s));
        // What the delivery would show: the node's setting now disables the
        // check.
        harness.node.m_settings["disableupdatecheck"] = "1";
        QVERIFY(runner.postSerial(
            [&] {
                holding = true;
                latch.wait();
            },
            [] {}));
        QVERIFY(qml_test::PumpUntil([&] { return holding.load(); }, 2s));
        const int before = harness.node.m_disable_update_check_reads;
        about.refreshUpdateCheck();
        QVERIFY(about.updateCheckAvailable());
        QSignalSpy available_changed(&about, &AboutInfo::updateCheckAvailableChanged);
        about.detach();
        latch.open = true;
        // The setting read ran to its end.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_disable_update_check_reads >= before + 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        QVERIFY(about.updateCheckAvailable());
        QCOMPARE(about.updateCheckDisabledReason(), QString());
        QCOMPARE(available_changed.count(), 0);

        // Attached again, the attach read finds the check disabled; with the
        // node's setting cleared, a refresh posts a setting read that runs
        // and makes the check available.
        about.attach(harness.client, runner);
        QVERIFY(SettleSerial(runner));
        QVERIFY(!about.updateCheckAvailable());
        harness.node.m_settings["disableupdatecheck"] = "0";
        const int at_refresh = harness.node.m_disable_update_check_reads;
        about.refreshUpdateCheck();
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_disable_update_check_reads >= at_refresh + 1; }, 2s));
        QVERIFY(SettleSerial(runner));
        QVERIFY(about.updateCheckAvailable());
    }

    // AboutInfo's update check (deliverCheck).
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        // What the delivery would report: a newer version.
        interfaces::LatestVersionInfo info;
        info.version = "v2.0";
        harness.node.setLatestVersion(info);
        qml_test::Latch latch;
        QmlCallRunner runner(TestPolicy());
        AboutInfo about(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            about.detach();
        });
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            ReapPool();
            harness.node.m_update_check_latch = nullptr;
        });
        QSignalSpy running_changed(&about, &AboutInfo::updateCheckRunningChanged);
        about.attach(harness.client, runner);
        QVERIFY(qml_test::PumpUntil([&] { return about.updateCheckAvailable(); }, 2s));
        // The first attach found no check pending, so it emitted nothing.
        QCOMPARE(running_changed.count(), 0);
        // The check waits in checkForLatestUpdate, on the pooled lane.
        harness.node.m_update_check_latch = &latch;
        const quint64 id = about.checkForUpdate();
        QVERIFY(id != 0);
        QCOMPARE(running_changed.count(), 1);
        QSignalSpy finished(&about, &AboutInfo::updateCheckFinished);
        about.detach();
        latch.open = true;
        // The check ran to its end, and its delivery is queued before the
        // probe's.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_update_check_calls >= 1; }, 2s));
        ReapPool();
        QVERIFY(SerialProbe(runner));
        QCOMPARE(finished.count(), 0);
        QCOMPARE(about.pendingRequestId(), id);
        QCOMPARE(running_changed.count(), 1);

        // Attached again, the check left pending is cleared at once, and a
        // new check gets a new id and is delivered.
        about.attach(harness.client, runner);
        QCOMPARE(running_changed.count(), 2);
        QVERIFY(!about.updateCheckRunning());
        QVERIFY(SettleSerial(runner));
        const quint64 next = about.checkForUpdate();
        QVERIFY(next != 0);
        QVERIFY(next != id);
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, 2s));
        QCOMPARE(finished.at(0).at(0).toULongLong(), next);
        QVERIFY(!about.updateCheckRunning());
    }

    // Settings's seed (deliverSeed).
    {
        qml_test::ModelHarness harness;
        // What the delivery would show: a stored setting that is not the
        // default.
        harness.node.setSetting("stakingefficiency", "80");
        // No call of the seed waits on a latch: it queues behind a call held
        // on the serial lane.
        qml_test::Latch latch;
        std::atomic<bool> holding{false};
        QmlCallRunner runner(TestPolicy());
        qml_test::QueuingFrontEnd shell_frontend;
        ShellAdapter shell(shell_frontend, 1);
        WalletPromptLatch prompt_latch;
        WalletOpGate gate(1, prompt_latch);
        SettingsAdapter settings(1, shell, gate);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            settings.detach();
        });
        qml_test::ScopeExit unlatch([&] { latch.open = true; });
        QVERIFY(runner.postSerial(
            [&] {
                holding = true;
                latch.wait();
            },
            [] {}));
        QVERIFY(qml_test::PumpUntil([&] { return holding.load(); }, 2s));
        const int before = harness.node.m_disable_update_check_reads;
        settings.attach(harness.client, &harness.options, runner);
        const QString efficiency = settings.stakingEfficiency();
        QVERIFY(efficiency != QStringLiteral("80"));
        QSignalSpy changed(&settings, &SettingsAdapter::changed);
        QSignalSpy loaded_changed(&settings, &SettingsAdapter::loadedChanged);
        QSignalSpy generation_changed(&settings, &SettingsAdapter::seedGenerationChanged);
        settings.detach();
        // Attached and detached again while the first seed waits, so two seeds
        // of earlier attaches run.
        settings.attach(harness.client, &harness.options, runner);
        settings.detach();
        latch.open = true;
        // Both ran to their end: each read the node's setting.
        QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_disable_update_check_reads >= before + 2; }, 2s));
        QVERIFY(SettleSerial(runner));
        QVERIFY(!settings.loaded());
        QCOMPARE(settings.seedGeneration(), 0);
        QCOMPARE(settings.stakingEfficiency(), efficiency);
        QCOMPARE(changed.count(), 0);
        QCOMPARE(loaded_changed.count(), 0);
        QCOMPARE(generation_changed.count(), 0);

        // Attached again, it reads again. A seed of the attach before, still
        // waiting then, delivers nothing: one seed is counted, not two.
        latch.open = false;
        holding = false;
        QVERIFY(runner.postSerial(
            [&] {
                holding = true;
                latch.wait();
            },
            [] {}));
        QVERIFY(qml_test::PumpUntil([&] { return holding.load(); }, 2s));
        settings.attach(harness.client, &harness.options, runner);
        settings.detach();
        harness.node.setSetting("stakingefficiency", "85");
        settings.attach(harness.client, &harness.options, runner);
        latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return settings.loaded(); }, 2s));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(settings.seedGeneration(), 1);
        QCOMPARE(settings.stakingEfficiency(), QStringLiteral("85"));
    }
}

void QmlStatusAdapterTests::attachModelsAttachesAll()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    harness.node.setClientVersion("v1.0");
    harness.node.m_node_count = 3;
    harness.wallet().m_balance = 5 * COIN;
    harness.researcher_context.m_snapshot.has_eligible_projects = true;
    // The model caches its snapshot when it is built.
    harness.pushResearcher();
    harness.voting_manager.setCurrentPollTitle("Community poll");
    // Polls wait for the sync (VotingModel::available).
    harness.pushSynced();
    std::vector<TransactionRecord> rows(2);
    rows[0].address = "first";
    rows[1].address = "second";
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());

    // Each value differs from its adapter's unattached default.
    QmlProvider& provider = fe.provider();
    QVERIFY2(qml_test::PumpUntil([&] { return provider.clientStatus().numConnections() == 3; }, 2s), "ClientStatus");
    QVERIFY2(qml_test::PumpUntil([&] { return provider.walletSummary().balance() == 5 * COIN; }, 2s), "WalletSummary");
    QVERIFY2(qml_test::PumpUntil([&] { return provider.researcherSummary().mode() == ResearcherSummary::Solo; }, 2s),
             "ResearcherSummary");
    QVERIFY2(qml_test::PumpUntil(
                 [&] { return provider.votingSummary().currentPollTitle() == QStringLiteral("Community poll"); }, 2s),
             "VotingSummary");
    QVERIFY2(qml_test::PumpUntil([&] { return provider.aboutInfo().fullVersion() == QStringLiteral("v1.0"); }, 2s),
             "AboutInfo");
    QVERIFY2(qml_test::PumpUntil([&] { return provider.recentTransactions().rowCount() == 2; }, 2s),
             "RecentTransactions");
    QVERIFY2(qml_test::PumpUntil([&] { return provider.settings().loaded(); }, 2s), "Settings");
}

void QmlStatusAdapterTests::clipboardStrips()
{
    Clipboard clipboard(1);
    clipboard.setText(QStringLiteral("1") + QChar(0x2009) + QStringLiteral("234,5"));
    QCOMPARE(clipboard.text(), QStringLiteral("1234,5"));
}

void QmlStatusAdapterTests::statusReadSetsConnections()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    harness.node.m_node_count = 3;
    emit harness.client.numConnectionsChanged(3);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(status.numConnections(), 3);
    QCOMPARE(status.connectionToolTip(), QStringLiteral("3 active connection(s) to the Gridcoin network"));

    // No connection signal here: the block signal carries no count, so the new
    // count can arrive only with the status read that signal posts.
    harness.node.m_node_count = 7;
    emit harness.client.numBlocksChanged(1, 0);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(status.numConnections(), 7);
    QCOMPARE(status.connectionLevel(), 3);
    QCOMPARE(status.connectionToolTip(), QStringLiteral("7 active connection(s) to the Gridcoin network"));
}

void QmlStatusAdapterTests::syncProgressAndToolTip()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    // (connections, tip age, height, peers), through the status read each
    // signal posts. The tip time is the pushed copy's.
    const auto row = [&](int connections, int64_t tip_age, int height, int peers) {
        harness.node.m_node_count = connections;
        harness.pushTip(height, Now() - tip_age);
        emit harness.client.numConnectionsChanged(connections);
        emit harness.client.numBlocksChanged(height, peers);
        return SettleSerial(runner);
    };

    // The progress step: the largest of 25, 50, 75 and 90 that the height has
    // reached as a percentage of the peers' height, else 0.
    QVERIFY(row(8, 60, 10, 100));
    QCOMPARE(status.syncProgress(), 0);
    QVERIFY(row(8, 60, 25, 100));
    QCOMPARE(status.syncProgress(), 25);
    QVERIFY(row(8, 60, 49, 100));
    QCOMPARE(status.syncProgress(), 25);
    QVERIFY(row(8, 60, 50, 100));
    QCOMPARE(status.syncProgress(), 50);
    QVERIFY(row(8, 60, 75, 100));
    QCOMPARE(status.syncProgress(), 75);
    QVERIFY(row(8, 60, 89, 100));
    QCOMPARE(status.syncProgress(), 75);
    QVERIFY(row(8, 60, 90, 100));
    QCOMPARE(status.syncProgress(), 90);
    QVERIFY(row(8, 60, 100, 100));
    QCOMPARE(status.syncProgress(), 90);
    QVERIFY(row(8, 60, 5, 0));
    QCOMPARE(status.syncProgress(), 0);

    // The three tooltip forms. Each tip age is well inside one unit of the age
    // text, so a second of drift changes nothing.
    QVERIFY(row(0, 60, 100, 100));
    QCOMPARE(status.syncToolTip(), QStringLiteral("Sync: no connections."));
    QVERIFY(row(8, 5 * 60, 100, 100));
    QCOMPARE(status.syncToolTip(),
             QStringLiteral("<nobr>Up to date.<br>Processed 100 block(s) of transaction history.<br>"
                            "Last received block was generated 5 minute(s) ago.</nobr>"));
    QVERIFY(row(8, 91 * 60, 100, 100));
    QCOMPARE(status.syncToolTip(),
             QStringLiteral("<nobr>Catching up...<br>Processed 100 block(s) of transaction history.<br>"
                            "Last received block was generated 1 hour(s) ago.</nobr>"));
}

void QmlStatusAdapterTests::notStakingArm()
{
    // Before any attach the adapter reports what BitcoinGUI::setClientModel
    // starts with: not staking, with no coin weight.
    {
        ClientStatus fresh(1);
        QCOMPARE(fresh.stakingState(), ClientStatus::UnableToStake);
    }

    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    harness.pushMinerErrors("E");
    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    // Not staking with no coin weight. The estimated time to stake is 0 in
    // every step, so the frequency reads "not available".
    emit harness.client.minerStatusChanged(false, 1000, 0, 0);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(status.stakingState(), ClientStatus::UnableToStake);
    QCOMPARE(status.stakingToolTip(), QStringLiteral("Unable to stake: E"));

    // Not staking with a coin weight.
    emit harness.client.minerStatusChanged(false, 1000, 20, 0);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(status.stakingState(), ClientStatus::NotStaking);
    QCOMPARE(status.stakingToolTip(),
             QStringLiteral("Not staking currently: E, <b>Estimated</b> staking frequency is not available."));

    // Staking: the whole tooltip, with each weight in its own place.
    emit harness.client.minerStatusChanged(true, 1000, 20, 0);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(status.stakingState(), ClientStatus::Staking);
    QCOMPARE(status.stakingToolTip(),
             QStringLiteral("Staking.<br>Your weight is 20<br>Network weight is 1000<br>"
                            "<b>Estimated</b> staking frequency is not available."));
}

void QmlStatusAdapterTests::scraperStates()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    // A convergence time and no current event: every state below comes from
    // an event.
    interfaces::ScraperConvergenceSnapshot snapshot;
    snapshot.time = 1700000000;
    harness.node.setScraperSnapshot(snapshot);

    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    // Each event's tooltip marks its delivery; the state is assigned with it.
    const auto tooltip_is = [&](const QString& text) {
        return qml_test::PumpUntil([&] { return status.scraperToolTip() == text; }, 2s);
    };

    // The convergence tooltip goes on with the date and the excluded
    // projects, so only its start is compared.
    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Convergence), CT_NEW);
    QVERIFY2(qml_test::PumpUntil(
                 [&] {
                     return status.scraperToolTip().startsWith(
                         QStringLiteral("Scraper: Convergence achieved, date/time "));
                 },
                 2s),
             qPrintable(status.scraperToolTip()));
    QCOMPARE(status.scraperState(), ClientStatus::Converged);

    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Sleep), CT_NEW);
    QVERIFY2(tooltip_is(QStringLiteral("Scraper: superblock not needed - inactive.")),
             qPrintable(status.scraperToolTip()));
    QCOMPARE(status.scraperState(), ClientStatus::Inactive);

    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Stats), CT_UPDATED);
    QVERIFY2(tooltip_is(QStringLiteral("Scraper: downloading and processing stats.")),
             qPrintable(status.scraperToolTip()));
    QCOMPARE(status.scraperState(), ClientStatus::Downloading);

    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::SBContract), CT_DELETED);
    QVERIFY2(tooltip_is(QStringLiteral("Scraper: No convergence able to be achieved. Will retry in a few minutes.")),
             qPrintable(status.scraperToolTip()));
    QCOMPARE(status.scraperState(), ClientStatus::NoConvergence);

    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::OutOfSync), CT_UPDATING);
    QVERIFY2(tooltip_is(QStringLiteral("Scraper: waiting on wallet to sync.")), qPrintable(status.scraperToolTip()));
    QCOMPARE(status.scraperState(), ClientStatus::Waiting);
}

void QmlStatusAdapterTests::scraperReadsCoalesce()
{
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    interfaces::ScraperConvergenceSnapshot snapshot;
    snapshot.time = 1700000000;
    snapshot.current_event_type = static_cast<int>(scrapereventtypes::Convergence);
    snapshot.current_event_status = CT_NEW;
    harness.node.setScraperSnapshot(snapshot);

    QmlCallRunner runner(TestPolicy());
    ClientStatus status(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    status.attach(harness.client, runner);
    QVERIFY(SettleSerial(runner));

    // The attach read has been delivered, so no snapshot read is in flight.
    QVERIFY2(qml_test::PumpUntil([&] { return status.scraperState() == ClientStatus::Converged; }, 2s),
             "the attach read did not deliver the snapshot's current event");
    const int before = harness.node.m_scraper_calls;

    // Three events with no event-loop pass between them: the first posts a
    // read, and its delivery re-posts once, with the last event.
    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Sleep), CT_NEW);
    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::OutOfSync), CT_UPDATING);
    emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Stats), CT_NEW);
    QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_scraper_calls - before >= 2; }, 2s));
    ReapPool();
    QCOMPARE(harness.node.m_scraper_calls - before, 2);

    // The re-posted read carried the last event, and nothing was posted after
    // it.
    const QString downloading = QStringLiteral("Scraper: downloading and processing stats.");
    QVERIFY2(qml_test::PumpUntil([&] { return status.scraperToolTip() == downloading; }, 2s),
             qPrintable(status.scraperToolTip()));
    ReapPool();
    QCOMPARE(harness.node.m_scraper_calls - before, 2);
}

void QmlStatusAdapterTests::roundedBalanceText()
{
    qml_test::ModelHarness harness;
    QmlCallRunner runner(TestPolicy());
    Clipboard clipboard(1);
    WalletSummary summary(1, clipboard);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        summary.detach();
    });
    summary.attach(harness.wallet_model, &harness.options, runner);
    QVERIFY(SettleSerial(runner));

    // The available balance alone, cut to its leading digits as
    // BitcoinUnits::formatOverviewRounded cuts it. The other three amounts are
    // not zero, so the total or the stake would read differently.
    const QString thin(QChar(0x2009));
    emit harness.wallet_model.balanceChanged(123456789012, 1 * COIN, 2 * COIN, 3 * COIN);
    QCOMPARE(summary.balanceRoundedText(), QStringLiteral("1") + thin + QStringLiteral("234.5678"));

    // The mask state follows the options model.
    QVERIFY(!summary.maskValues());
    summary.setMaskValues(true);
    QVERIFY(summary.maskValues());
}

void QmlStatusAdapterTests::lockStatesAndToolTips()
{
    qml_test::ModelHarness harness;
    harness.wallet().m_lock_state.crypted = true;
    harness.wallet().m_lock_state.unlocked_for_staking_only = true;
    QmlCallRunner runner(TestPolicy());
    Clipboard clipboard(1);
    WalletSummary summary(1, clipboard);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        summary.detach();
    });
    summary.attach(harness.wallet_model, &harness.options, runner);
    QVERIFY(SettleSerial(runner));

    // BitcoinGUI::setEncryptionStatus's texts; the two unlocked ones end with
    // a space there too.
    const QString staking_only =
        QStringLiteral("Wallet is <b>encrypted</b> and currently <b>unlocked for staking only</b> ");
    const QString locked = QStringLiteral("Wallet is <b>encrypted</b> and currently <b>locked</b>");
    const QString unlocked = QStringLiteral("Wallet is <b>encrypted</b> and currently <b>unlocked</b> ");
    const QString unencrypted = QStringLiteral("Wallet is <b>not encrypted</b>!");

    // (a) The seed read's lock state.
    QVERIFY(summary.encryptionStatusKnown());
    QCOMPARE(summary.encryptionStatus(), WalletSummary::UnlockedForStakingOnly);
    QCOMPARE(summary.encryptionToolTip(), staking_only);

    // (b) The model's signal, for each of its four values.
    emit harness.wallet_model.encryptionStatusChanged(WalletModel::Locked);
    QCOMPARE(summary.encryptionStatus(), WalletSummary::Locked);
    QCOMPARE(summary.encryptionToolTip(), locked);
    emit harness.wallet_model.encryptionStatusChanged(WalletModel::UnlockedForStakingOnly);
    QCOMPARE(summary.encryptionStatus(), WalletSummary::UnlockedForStakingOnly);
    QCOMPARE(summary.encryptionToolTip(), staking_only);
    emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unlocked);
    QCOMPARE(summary.encryptionStatus(), WalletSummary::Unlocked);
    QCOMPARE(summary.encryptionToolTip(), unlocked);
    emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unencrypted);
    QCOMPARE(summary.encryptionStatus(), WalletSummary::Unencrypted);
    QCOMPARE(summary.encryptionToolTip(), unencrypted);
}

namespace {

//! A translator that puts "<x>" before every string of ResearcherModel's and
//! QObject's contexts, so a test can tell whether a translated string was
//! escaped before it reached rich text.
class MarkupTranslator : public QTranslator
{
public:
    QString translate(const char* context, const char* source_text, const char* disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        const QLatin1String name(context);
        if (name != QLatin1String("ResearcherModel") && name != QLatin1String("QObject")) return QString();
        return QStringLiteral("<x>") + QString::fromUtf8(source_text);
    }

    bool isEmpty() const override { return false; }
};

} // namespace

void QmlStatusAdapterTests::beaconToolTipEscapes()
{
    // The beacon status and the three durations are translated strings, so a
    // translation is the only way markup can reach them. The translator is
    // installed before the harness and removed after it.
    MarkupTranslator translator;
    QVERIFY(QCoreApplication::installTranslator(&translator));
    qml_test::ScopeExit remove_translator([&translator] { QCoreApplication::removeTranslator(&translator); });

    qml_test::ModelHarness harness;
    ResearcherSummary researcher(1);
    qml_test::ScopeExit detach([&] { researcher.detach(); });
    researcher.attach(harness.researcher, &harness.options);

    const auto set = [&](const interfaces::ResearcherSnapshot& snapshot) {
        harness.researcher_context.m_snapshot = snapshot;
        harness.pushResearcher();
    };
    // The tooltip's own line breaks are its only markup.
    const auto no_raw_markup = [](const QString& tip) {
        return !QString(tip).remove(QStringLiteral("<br>")).contains(QLatin1Char('<'));
    };

    // An active beacon: the CPID, the age, the time to expiration and the
    // status.
    interfaces::ResearcherSnapshot active;
    active.has_eligible_projects = true;
    active.cpid = "<b>c</b>&";
    active.beacon_present = true;
    active.has_active_beacon = true;
    active.beacon_status = interfaces::BeaconStatus::ACTIVE;
    active.beacon_timestamp = Now() - 100000;
    active.beacon_age = 100000;
    active.time_to_beacon_expiration = 500000;
    set(active);
    QString tip = researcher.beaconToolTip();
    QVERIFY2(tip.contains(QStringLiteral("CPID: &lt;b&gt;c&lt;/b&gt;&amp;")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("Beacon age: &lt;x&gt;")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("Expires: &lt;x&gt;")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("&lt;x&gt;Beacon is active.")), qPrintable(tip));
    QVERIFY2(no_raw_markup(tip), qPrintable(tip));

    // A pending beacon: the time left to activate.
    interfaces::ResearcherSnapshot pending = active;
    pending.has_active_beacon = false;
    pending.has_pending_beacon = true;
    pending.pending_beacon_present = true;
    pending.time_to_pending_beacon_expiration = 18060;
    pending.beacon_status = interfaces::BeaconStatus::PENDING;
    set(pending);
    tip = researcher.beaconToolTip();
    QVERIFY2(tip.contains(QStringLiteral("CPID: &lt;b&gt;c&lt;/b&gt;&amp;")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("Time left to activate: &lt;x&gt;")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("&lt;x&gt;Pending beacon is awaiting network confirmation.")),
             qPrintable(tip));
    QVERIFY2(no_raw_markup(tip), qPrintable(tip));

    // An expired beacon: the age again, in its own form.
    interfaces::ResearcherSnapshot expired = active;
    expired.has_active_beacon = false;
    expired.beacon_expired = true;
    expired.beacon_status = interfaces::BeaconStatus::NO_BEACON;
    set(expired);
    tip = researcher.beaconToolTip();
    QVERIFY2(tip.contains(QStringLiteral("Beacon age: &lt;x&gt;")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("Current beacon expired!")), qPrintable(tip));
    QVERIFY2(tip.contains(QStringLiteral("&lt;x&gt;No active beacon.")), qPrintable(tip));
    QVERIFY2(no_raw_markup(tip), qPrintable(tip));

    // No beacon: the status alone.
    interfaces::ResearcherSnapshot none;
    none.cpid = "<b>c</b>&";
    none.beacon_status = interfaces::BeaconStatus::NO_BEACON;
    set(none);
    QCOMPARE(researcher.beaconToolTip(), QStringLiteral("&lt;x&gt;No active beacon."));
}

void QmlStatusAdapterTests::unitChangeEmitsDataChanged()
{
    qml_test::ModelHarness harness;
    std::vector<TransactionRecord> rows(2);
    rows[0].address = "first";
    rows[0].credit = COIN;
    rows[1].address = "second";
    rows[1].credit = 2 * COIN;
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);

    QmlCallRunner runner(TestPolicy());
    RecentTransactions recent(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        recent.detach();
    });
    recent.attach(harness.wallet_model, &harness.options, runner);
    QCOMPARE(recent.rowCount(), 2);
    QCOMPARE(recent.data(recent.index(0, 0), RecentTransactions::AmountTextRole).toString(),
             QStringLiteral("1.00 GRC"));

    // A unit change re-reads the amount text of every row: one dataChanged
    // over all the rows, for that role alone.
    QSignalSpy changed(&recent, &QAbstractItemModel::dataChanged);
    harness.options.setData(harness.options.index(OptionsModel::DisplayUnit), BitcoinUnits::mBTC, Qt::EditRole);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.at(0).at(0).toModelIndex(), recent.index(0, 0));
    QCOMPARE(changed.at(0).at(1).toModelIndex(), recent.index(1, 0));
    QCOMPARE(changed.at(0).at(2).value<QList<int>>(), QList<int>{RecentTransactions::AmountTextRole});
    const QString thin(QChar(0x2009));
    QCOMPARE(recent.data(recent.index(0, 0), RecentTransactions::AmountTextRole).toString(),
             QStringLiteral("1") + thin + QStringLiteral("000.00 mGRC"));
}

void QmlStatusAdapterTests::pollTitleReadsCoalesce()
{
    qml_test::ModelHarness harness;
    harness.voting_manager.setCurrentPollTitle("first");
    // Polls wait for the sync (VotingModel::available).
    harness.pushSynced();
    QmlCallRunner runner(TestPolicy());
    // The default refresh interval: no timer read falls inside the test.
    VotingSummary voting(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        voting.detach();
    });
    voting.attach(harness.voting, harness.voting_manager, runner);
    // The attach read has been delivered, so no title read is in flight.
    QVERIFY(qml_test::PumpUntil([&] { return voting.currentPollTitle() == QStringLiteral("first"); }, 2s));
    harness.voting_manager.setCurrentPollTitle("second");
    const int before = harness.voting_manager.m_current_poll_title_calls;

    // Three signals with no event-loop pass between them: the first posts a
    // read, and its delivery re-posts once.
    emit harness.voting.newPollReceived();
    emit harness.voting.newPollReceived();
    emit harness.voting.newPollReceived();
    QVERIFY(qml_test::PumpUntil([&] { return harness.voting_manager.m_current_poll_title_calls - before >= 2; }, 2s));
    QVERIFY(SettleSerial(runner));
    QCOMPARE(harness.voting_manager.m_current_poll_title_calls - before, 2);
    QCOMPARE(voting.currentPollTitle(), QStringLiteral("second"));
}

void QmlStatusAdapterTests::pollTitleReadWhenAvailable()
{
    // Polls wait for the sync: the title reads empty until a push makes them
    // available, and that push reads it, with no new poll and well inside the
    // refresh interval (Widgets: BitcoinGUI::updateCurrentPollTitle runs on
    // VotingModel::availableChanged).
    qml_test::ModelHarness harness;
    harness.voting_manager.setCurrentPollTitle("first");
    QmlCallRunner runner(TestPolicy());
    // The default refresh interval: no timer read falls inside the test.
    VotingSummary voting(1);
    qml_test::ScopeExit detach([&] {
        runner.drain();
        voting.detach();
    });
    voting.attach(harness.voting, harness.voting_manager, runner);
    QVERIFY(SettleSerial(runner));
    QCOMPARE(voting.currentPollTitle(), QString());
    QCOMPARE(harness.voting_manager.m_current_poll_title_calls.load(), 0);

    harness.pushSynced();
    QVERIFY2(qml_test::PumpUntil([&] { return voting.currentPollTitle() == QStringLiteral("first"); }, 2s),
             "the push that made polls available did not read the title");

    // And the push that makes them unavailable again empties it.
    harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY2(qml_test::PumpUntil([&] { return voting.currentPollTitle().isEmpty(); }, 2s),
             "the push that made polls unavailable did not empty the title");
}

void QmlStatusAdapterTests::pollTitleEmptyWhenSyncLostInFlight()
{
    // A push that ends the polls' availability while a title read is in
    // flight: the read delivers no title, not even for a moment, and its
    // re-read finds polls unavailable.
    qml_test::ModelHarness harness;
    harness.voting_manager.setCurrentPollTitle("first");
    harness.pushSynced();
    QmlCallRunner runner(TestPolicy());
    // The default refresh interval: no timer read falls inside the test.
    VotingSummary voting(1);
    QSignalSpy title_changed(&voting, &VotingSummary::currentPollTitleChanged);
    qt_test::FakeLatch latch;
    qml_test::ScopeExit detach([&] {
        latch.open = true;
        runner.drain();
        voting.detach();
        harness.voting_manager.m_current_poll_title_latch = nullptr;
    });
    harness.voting_manager.m_current_poll_title_latch = &latch;
    voting.attach(harness.voting, harness.voting_manager, runner);
    harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    latch.open = true;
    // The attach read was made: polls were available when it was posted.
    QVERIFY(qml_test::PumpUntil([&] { return harness.voting_manager.m_current_poll_title_calls >= 1; }, 2s));
    QVERIFY(SettleSerial(runner));
    QCOMPARE(voting.currentPollTitle(), QString());
    // The title the read found was never shown.
    QCOMPARE(title_changed.count(), 0);

    // A title already shown stays until a read in flight is delivered: a
    // read is held while a push ends the polls' availability again, and the
    // title empties at that read's delivery, with no further read.
    harness.pushSynced();
    QVERIFY(qml_test::PumpUntil([&] { return voting.currentPollTitle() == QStringLiteral("first"); }, 2s));
    QVERIFY(SettleSerial(runner));
    const int calls = harness.voting_manager.m_current_poll_title_calls;
    latch.open = false;
    emit harness.voting.newPollReceived();
    harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QCOMPARE(voting.currentPollTitle(), QStringLiteral("first"));
    QCOMPARE(title_changed.count(), 1);
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return harness.voting_manager.m_current_poll_title_calls > calls; }, 2s));
    QVERIFY(SettleSerial(runner));
    QCOMPARE(voting.currentPollTitle(), QString());
    QCOMPARE(title_changed.count(), 2);
    QCOMPARE(harness.voting_manager.m_current_poll_title_calls.load(), calls + 1);
}

void QmlStatusAdapterTests::scraperStartsWaiting()
{
    const QString waiting = QStringLiteral("Scraper: waiting on wallet to sync.");

    // The fake node's snapshot as it starts: no scraper event since the node
    // started.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        // Counts the scraper group's change signal. Declared before the
        // adapter, so it outlives every delivery.
        int changes = 0;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        QCOMPARE(status.scraperToolTip(), QString());
        QObject::connect(&status, &ClientStatus::scraperChanged, &status, [&changes] { ++changes; });
        status.attach(harness.client, runner);

        // The attach read finds no event and starts as
        // BitcoinGUI::setClientModel starts the scraper icon: waiting, with
        // the waiting tooltip. The state does not change, so the one change
        // signal is the tooltip's.
        QVERIFY2(qml_test::PumpUntil([&] { return status.scraperToolTip() == waiting; }, 2s),
                 qPrintable(status.scraperToolTip()));
        QCOMPARE(status.scraperState(), ClientStatus::Waiting);
        QCOMPARE(changes, 1);
    }

    // The node's last event at attach is the out-of-sync one a node signals
    // while its tip is old: the attach read starts the same way.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        interfaces::ScraperConvergenceSnapshot snapshot;
        snapshot.current_event_type = static_cast<int>(scrapereventtypes::OutOfSync);
        snapshot.current_event_status = CT_NEW;
        harness.node.setScraperSnapshot(snapshot);
        int changes = 0;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        QObject::connect(&status, &ClientStatus::scraperChanged, &status, [&changes] { ++changes; });
        status.attach(harness.client, runner);
        QVERIFY2(qml_test::PumpUntil([&] { return status.scraperToolTip() == waiting; }, 2s),
                 qPrintable(status.scraperToolTip()));
        QCOMPARE(status.scraperState(), ClientStatus::Waiting);
        QCOMPARE(changes, 1);
    }

    // The same event as a signal, after the attach read, changes nothing, as
    // in BitcoinGUI::updateScraperIcon.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        int changes = 0;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        QObject::connect(&status, &ClientStatus::scraperChanged, &status, [&changes] { ++changes; });
        status.attach(harness.client, runner);
        QVERIFY2(qml_test::PumpUntil([&] { return status.scraperToolTip() == waiting; }, 2s),
                 qPrintable(status.scraperToolTip()));

        const QString inactive = QStringLiteral("Scraper: superblock not needed - inactive.");
        emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Sleep), CT_NEW);
        QVERIFY2(qml_test::PumpUntil([&] { return status.scraperToolTip() == inactive; }, 2s),
                 qPrintable(status.scraperToolTip()));
        QCOMPARE(status.scraperState(), ClientStatus::Inactive);

        // Two signals with no event-loop pass between them: the out-of-sync
        // one posts a read whose delivery changes nothing, and that delivery
        // posts the second, which sets the downloading state. One change.
        const int before = changes;
        const QString downloading = QStringLiteral("Scraper: downloading and processing stats.");
        emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::OutOfSync), CT_NEW);
        emit harness.client.updateScraperStatus(static_cast<int>(scrapereventtypes::Stats), CT_NEW);
        QVERIFY2(qml_test::PumpUntil([&] { return status.scraperToolTip() == downloading; }, 2s),
                 qPrintable(status.scraperToolTip()));
        QCOMPARE(status.scraperState(), ClientStatus::Downloading);
        QCOMPARE(changes - before, 1);
    }
}

void QmlStatusAdapterTests::stakingToolTipFollowsMask()
{
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.pushMinerErrors("E");
        // Counts the staking group's change signal. Declared before the
        // adapter, so it outlives every delivery.
        int changes = 0;
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        QObject::connect(&status, &ClientStatus::stakingChanged, &status, [&changes] { ++changes; });
        status.attach(harness.client, runner);
        // With the mask off at attach nothing formats the tooltip before the
        // hydrate is delivered.
        QCOMPARE(status.stakingToolTip(), QString());
        QCOMPARE(changes, 0);
        QVERIFY(SettleSerial(runner));

        // An estimated time to stake of one day reads "1.01 times per day".
        const QString shown = QStringLiteral("Staking.<br>Your weight is 20<br>Network weight is 1000<br>"
                                             "<b>Estimated</b> staking frequency is 1.01 times per day.");
        const QString masked = QStringLiteral("Staking.<br>Your weight is #.##<br>Network weight is 1000<br>"
                                              "<b>Estimated</b> staking frequency is #.##.");
        emit harness.client.minerStatusChanged(true, 1000, 20, 86400);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.stakingToolTip(), shown);

        // Each switch of the mask formats the tooltip again, with one change
        // signal.
        const int before = changes;
        harness.options.setMaskValues(true);
        QCOMPARE(status.stakingToolTip(), masked);
        QCOMPARE(changes - before, 1);
        harness.options.setMaskValues(false);
        QCOMPARE(status.stakingToolTip(), shown);
        QCOMPARE(changes - before, 2);

        // While masked, a new weight from the miner and the status read its
        // signal posts leave the tooltip as it was.
        harness.options.setMaskValues(true);
        emit harness.client.minerStatusChanged(true, 1000, 30, 86400);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.coinWeight(), 30.0);
        QCOMPARE(status.stakingToolTip(), masked);
        harness.options.setMaskValues(false);
        QCOMPARE(status.stakingToolTip(),
                 QStringLiteral("Staking.<br>Your weight is 30<br>Network weight is 1000<br>"
                                "<b>Estimated</b> staking frequency is 1.01 times per day."));

        // Not staking with a coin weight: the estimate is masked there too.
        const QString idle_shown =
            QStringLiteral("Not staking currently: E, <b>Estimated</b> staking frequency is 1.01 times per day.");
        const QString idle_masked =
            QStringLiteral("Not staking currently: E, <b>Estimated</b> staking frequency is #.##.");
        emit harness.client.minerStatusChanged(false, 1000, 30, 86400);
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.stakingToolTip(), idle_shown);
        harness.options.setMaskValues(true);
        QCOMPARE(status.stakingToolTip(), idle_masked);
        harness.options.setMaskValues(false);
        QCOMPARE(status.stakingToolTip(), idle_shown);
    }

    // The mask already on at attach: the hydrate's tooltip is masked.
    {
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.push([](interfaces::GuiStateSnapshot& next) {
            next.initial_download = false;
            next.out_of_sync = false;
            next.staking = true;
            next.coin_weight = 42;
            next.net_weight = 400;
            next.has_etts = true;
            next.etts_seconds = 86400;
        });
        harness.options.setMaskValues(true);
        QmlCallRunner runner(TestPolicy());
        ClientStatus status(1);
        qml_test::ScopeExit detach([&] {
            runner.drain();
            status.detach();
        });
        status.attach(harness.client, runner);
        // With the mask on at attach the switch formats the tooltip once,
        // from the values the adapter starts with.
        QCOMPARE(status.stakingToolTip(), QStringLiteral("Unable to stake: "));
        QVERIFY(SettleSerial(runner));
        QCOMPARE(status.coinWeight(), 42.0);
        // ClientModel::getNetWeight: the network weight / 80.
        QCOMPARE(status.stakingToolTip(),
                 QStringLiteral("Staking.<br>Your weight is #.##<br>Network weight is 5<br>"
                                "<b>Estimated</b> staking frequency is #.##."));
    }
}
