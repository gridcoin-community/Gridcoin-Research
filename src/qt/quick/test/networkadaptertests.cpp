// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "networkadaptertests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <interfaces/node.h>
#include <qt/bantablemodel.h>
#include <qt/peertablemodel.h>
#include <qt/quick/networkadapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <util.h>
#include <util/time.h>

#include <QAbstractItemModel>
#include <QByteArray>
#include <QCoreApplication>
#include <QList>
#include <QMetaObject>
#include <QModelIndex>
#include <QSignalSpy>
#include <QStandardItemModel>
#include <QString>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};
const char* const SUPPRESS_ARG = "-suppressnetworkgraph";

interfaces::PeerInfo Peer(int64_t id, const std::string& address)
{
    interfaces::PeerInfo peer;
    peer.id = id;
    peer.addr_name = address;
    peer.subversion = "/Agent " + address + "/";
    peer.ping_time = 0.25;
    peer.send_bytes = 5000;
    peer.recv_bytes = 7000000;
    return peer;
}

//! A front end that was never constructed, over a harness: the adapters live,
//! and no root is loaded. Detached, and the lane released, before the harness
//! goes.
struct Bench {
    explicit Bench(bool attach = true)
    {
        if (attach) fe.attachModels(harness.bundle());
    }
    ~Bench()
    {
        lane.open = true;
        fe.detachModels();
        QThreadPool::globalInstance()->waitForDone();
    }

    NetworkAdapter& network() { return fe.provider().network(); }
    PeerTableModel& peers() { return *harness.client.getPeerTableModel(); }
    QTimer* peerTimer() { return peers().findChild<QTimer*>(); }
    QTimer* sampler() { return network().findChild<QTimer*>(QStringLiteral("trafficSampler")); }

    void setPeers(std::vector<interfaces::PeerInfo> infos)
    {
        harness.node.setPeers(std::move(infos));
        peers().refresh();
    }

    //! Holds the serial lane until `lane` opens.
    bool latchLane()
    {
        lane.open = false;
        return fe.callRunner().postSerial([this] { lane.wait(); }, [] {});
    }

    //! Runs everything posted on the serial lane so far, and its deliveries.
    //! It does not sleep between the event passes, since a case makes hundreds.
    bool settle()
    {
        auto delivered = std::make_shared<bool>(false);
        if (!fe.callRunner().postSerial([] {}, [delivered] { *delivered = true; })) return false;
        const auto deadline = std::chrono::steady_clock::now() + qml_test::WAIT_BOUND;
        while (!*delivered && std::chrono::steady_clock::now() < deadline) {
            QCoreApplication::processEvents();
            std::this_thread::yield();
        }
        return *delivered;
    }

    //! The sampler's timeout, after the clock and the received total moved.
    bool tick(int64_t ms, uint64_t bytes)
    {
        clock += ms;
        harness.node.m_total_recv += bytes;
        return QMetaObject::invokeMethod(sampler(), "timeout");
    }

    qml_test::Latch lane;
    std::atomic<int64_t> clock{0};
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
};

//! The value of the role `name` in a row of a list.
QVariant Role(QAbstractItemModel* list, int row, const char* name)
{
    return list->data(list->index(row, 0), list->roleNames().key(QByteArray(name), -1));
}

} // namespace

void QmlNetworkAdapterTests::cleanup()
{
    QVERIFY(qml_test::g_rethrown.empty());
    QVERIFY(qml_test::g_failed.empty());
}

void QmlNetworkAdapterTests::peerRoles()
{
    Bench b;
    interfaces::PeerInfo inbound = Peer(2, "10.0.0.2:32749");
    inbound.inbound = true;
    b.setPeers({Peer(1, "10.0.0.1:32749"), inbound});

    const std::pair<const char*, int> roles[] = {
        {"nodeId", PeerTableModel::NetNodeId}, {"address", PeerTableModel::Address},
        {"ping", PeerTableModel::Ping}, {"sent", PeerTableModel::Sent},
        {"received", PeerTableModel::Received}, {"userAgent", PeerTableModel::Subversion},
    };
    QAbstractItemModel* const list = b.network().peers();
    QCOMPARE(list->rowCount(), 2);
    for (int row = 0; row < 2; ++row) {
        for (const auto& [name, column] : roles) {
            const QVariant expected =
                b.peers().data(b.peers().index(row, column, QModelIndex()), Qt::DisplayRole);
            QVERIFY(expected.isValid());
            QVERIFY2(Role(list, row, name) == expected, name);
        }
    }

    // A column without a role is not shown, and neither is any other role.
    QStandardItemModel table(1, 2);
    table.setData(table.index(0, 0), QStringLiteral("first"));
    table.setData(table.index(0, 1), QStringLiteral("second"));
    TableColumnRolesProxy proxy(QList<QByteArray>{QByteArrayLiteral("only")});
    proxy.setSource(&table);
    QCOMPARE(Role(&proxy, 0, "only").toString(), QStringLiteral("first"));
    QVERIFY(!proxy.data(proxy.index(0), Qt::UserRole + 2).isValid());
    QVERIFY(!proxy.data(proxy.index(0), Qt::DisplayRole).isValid());

    // The list follows its table, and lets go of it.
    QSignalSpy reset(&proxy, &QAbstractItemModel::modelReset);
    QSignalSpy changed(&proxy, &QAbstractItemModel::dataChanged);
    table.setData(table.index(0, 0), QStringLiteral("new"));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(reset.count(), 0);
    // A row more or less: at the end, and new data in the rows that stay.
    QSignalSpy inserted(&proxy, &QAbstractItemModel::rowsInserted);
    QSignalSpy removed(&proxy, &QAbstractItemModel::rowsRemoved);
    QVERIFY(table.insertRow(0));
    QCOMPARE(proxy.rowCount(), 2);
    QCOMPARE(inserted.count(), 1);
    QCOMPARE(inserted.at(0).at(1).toInt(), 1);
    QCOMPARE(inserted.at(0).at(2).toInt(), 1);
    QCOMPARE(changed.count(), 2);
    QCOMPARE(changed.at(1).at(0).toModelIndex().row(), 0);
    QCOMPARE(changed.at(1).at(1).toModelIndex().row(), 0);
    QCOMPARE(Role(&proxy, 1, "only").toString(), QStringLiteral("new"));
    QVERIFY(table.removeRow(0));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(removed.count(), 1);
    QCOMPARE(removed.at(0).at(1).toInt(), 1);
    QCOMPARE(changed.count(), 3);
    // Every row has new data after a change of the layout.
    QVERIFY(table.insertRow(1));
    emit table.layoutChanged();
    QCOMPARE(changed.count(), 5);
    QCOMPARE(changed.at(4).at(0).toModelIndex().row(), 0);
    QCOMPARE(changed.at(4).at(1).toModelIndex().row(), 1);
    QCOMPARE(reset.count(), 0);
    proxy.setSource(nullptr);
    QCOMPARE(reset.count(), 1);
    QCOMPARE(proxy.rowCount(), 0);
    QVERIFY(table.insertRow(1));
    QCOMPARE(proxy.rowCount(), 0);
    QCOMPARE(changed.count(), 5);
}

void QmlNetworkAdapterTests::peerDetailFollowsLayout()
{
    Bench b;
    // The first connection of a node has the id 0.
    interfaces::PeerInfo second = Peer(0, "10.0.0.2:32749");
    second.addr_local = "192.0.2.1:32749";
    b.setPeers({Peer(1, "10.0.0.1:32749"), second});
    b.network().selectPeer(0);
    QCOMPARE(b.network().selectedPeerId(), qint64(0));
    const QVariantMap detail = b.network().peerDetail();
    QVERIFY(!detail.isEmpty());
    for (const QVariant& value : detail) {
        QVERIFY2(!value.toString().contains(QLatin1Char('<')), qPrintable(value.toString()));
    }
    QCOMPARE(detail.value(QStringLiteral("address")).toString(), QStringLiteral("10.0.0.2:32749"));
    QCOMPARE(detail.value(QStringLiteral("nodeIdText")).toString(), QStringLiteral("(node id: 0)"));
    QCOMPARE(detail.value(QStringLiteral("subversion")).toString(), QStringLiteral("Agent 10.0.0.2:32749"));
    QCOMPARE(detail.value(QStringLiteral("lastSend")).toString(), QStringLiteral("never"));
    QCOMPARE(detail.value(QStringLiteral("direction")).toString(), QStringLiteral("Outbound"));
    QCOMPARE(detail.value(QStringLiteral("viaText")).toString(), QStringLiteral("via 192.0.2.1:32749"));

    // A refresh brings the peer's new figures.
    second.starting_height = 77;
    QSignalSpy detail_changed(&b.network(), &NetworkAdapter::peerDetailChanged);
    b.setPeers({second, Peer(1, "10.0.0.1:32749")});
    QCOMPARE(detail_changed.count(), 1);
    QCOMPARE(b.network().selectedPeerId(), qint64(0));
    QCOMPARE(b.network().peerDetail().value(QStringLiteral("startingHeight")).toString(), QStringLiteral("77"));

    b.setPeers({Peer(1, "10.0.0.1:32749")});
    QCOMPARE(b.network().selectedPeerId(), qint64(-1));
    QVERIFY(b.network().peerDetail().isEmpty());
}

void QmlNetworkAdapterTests::peerDetailTexts()
{
    constexpr int64_t DAY = 86400;
    Bench b;
    interfaces::PeerInfo peer = Peer(3, "10.0.0.3:32749");
    peer.services = 1;
    peer.version = 180400;
    peer.starting_height = 77;
    peer.misbehavior = 12;
    peer.inbound = true;
    peer.time_offset = -3;
    peer.ping_wait = 0.5;
    peer.min_ping = 0.125;
    const int64_t now = GetTimeSeconds();
    peer.last_send = now - 2 * DAY;
    peer.last_recv = now - 3 * DAY;
    peer.time_connected = now - 4 * DAY;
    b.setPeers({peer});
    b.network().selectPeer(3);
    const QVariantMap detail = b.network().peerDetail();
    const std::pair<const char*, const char*> texts[] = {
        {"viaText", ""}, {"services", "NETWORK"}, {"bytesSent", "4 KB"}, {"bytesRecv", "6 MB"},
        {"pingTime", "250 ms"}, {"pingWait", "500 ms"}, {"minPing", "125 ms"}, {"timeOffset", "-3 s"},
        {"version", "180400"}, {"direction", "Inbound"}, {"startingHeight", "77"}, {"banScore", "12"},
    };
    for (const auto& [key, text] : texts) {
        QVERIFY2(detail.contains(QLatin1String(key)), key);
        QCOMPARE(detail.value(QLatin1String(key)).toString(), QString::fromLatin1(text));
    }
    // Seconds can follow the days when the clock moves on during the test.
    QVERIFY(detail.value(QStringLiteral("lastSend")).toString().startsWith(QLatin1String("2 d")));
    QVERIFY(detail.value(QStringLiteral("lastRecv")).toString().startsWith(QLatin1String("3 d")));
    QVERIFY(detail.value(QStringLiteral("connTime")).toString().startsWith(QLatin1String("4 d")));

    // A peer from which nothing has come yet has told no user agent either.
    peer.last_recv = 0;
    peer.subversion.clear();
    b.setPeers({peer});
    QCOMPARE(b.network().peerDetail().value(QStringLiteral("lastRecv")).toString(), QStringLiteral("never"));
    QVERIFY(b.network().peerDetail().value(QStringLiteral("subversion")).toString().isEmpty());
}

void QmlNetworkAdapterTests::bansVisibleOnlyWhenNonEmpty()
{
    {
        // A ban from an earlier run is in the table before the attach.
        Bench b(false);
        b.harness.node.setBanned({{"10.0.0.7/32", 1700000000}});
        b.harness.client.getBanTableModel()->refresh();
        QVERIFY(!b.network().bansVisible());
        QSignalSpy told(&b.network(), &NetworkAdapter::bansVisibleChanged);
        b.fe.attachModels(b.harness.bundle());
        QVERIFY2(b.network().bansVisible(), "attach did not show a ban that was there before");
        QCOMPARE(told.count(), 1);
        QCOMPARE(b.network().bans()->rowCount(), 1);
        b.fe.detachModels();
        QCOMPARE(b.network().bans()->rowCount(), 0);
        QVERIFY(!b.network().bansVisible());
        QCOMPARE(told.count(), 2);
    }
    Bench b;
    BanTableModel& bans = *b.harness.client.getBanTableModel();
    QVERIFY(!b.network().bansVisible());

    QSignalSpy visible_changed(&b.network(), &NetworkAdapter::bansVisibleChanged);
    b.harness.node.setBanned({{"10.0.0.7/32", 1700000000}});
    bans.refresh();
    QCOMPARE(visible_changed.count(), 1);
    QVERIFY(b.network().bansVisible());
    QAbstractItemModel* const list = b.network().bans();
    QCOMPARE(list->rowCount(), 1);
    QCOMPARE(Role(list, 0, "subnet").toString(), QStringLiteral("10.0.0.7/32"));
    QCOMPARE(Role(list, 0, "bannedUntil"),
             bans.data(bans.index(0, BanTableModel::Bantime, QModelIndex()), Qt::DisplayRole));

    b.harness.node.setBanned({});
    bans.refresh();
    QVERIFY(!b.network().bansVisible());
}

void QmlNetworkAdapterTests::unbanRefreshes()
{
    Bench b;
    const int before = b.harness.node.m_get_banned_calls;
    b.harness.node.m_unban_result = true;
    QVERIFY(b.network().unban(QStringLiteral("10.0.0.7/32")));
    QVERIFY(b.settle());
    const auto calls = b.harness.node.peerCalls();
    QCOMPARE(calls.size(), size_t(1));
    QCOMPARE(calls[0].name, std::string("unban"));
    QCOMPARE(calls[0].subnet, std::string("10.0.0.7/32"));
    QVERIFY(calls[0].thread != std::this_thread::get_id());
    QCOMPARE(b.harness.node.m_get_banned_calls.load(), before + 1);

    b.harness.node.m_unban_result = false;
    QVERIFY(b.network().unban(QStringLiteral("10.0.0.8/32")));
    QVERIFY(b.settle());
    QCOMPARE(b.harness.node.peerCalls().size(), size_t(2));
    QCOMPARE(b.harness.node.m_get_banned_calls.load(), before + 1);
}

void QmlNetworkAdapterTests::autoRefreshCounted()
{
    {
        Bench b(false);
        b.network().setWindowVisible(true);
        b.fe.attachModels(b.harness.bundle());
        QVERIFY(b.peerTimer());
        QVERIFY2(b.peerTimer()->isActive(), "attach did not start the refresh for a visible window");
        b.network().setWindowVisible(true);
        b.network().setWindowVisible(false);
        QVERIFY2(b.peerTimer()->isActive(), "hiding one of two windows stopped the refresh");
        b.network().setWindowVisible(false);
        QVERIFY(!b.peerTimer()->isActive());
    }
    {
        // A window hidden that was never counted does not swallow the next one.
        Bench b(false);
        b.network().setWindowVisible(false);
        b.network().setWindowVisible(true);
        b.fe.attachModels(b.harness.bundle());
        QVERIFY(b.peerTimer()->isActive());
        b.fe.detachModels();
        QVERIFY2(!b.peerTimer()->isActive(), "the refresh went on after the detach");
    }
}

void QmlNetworkAdapterTests::banForOneHour()
{
    Bench b;
    b.setPeers({Peer(7, "10.0.0.7:32749"), Peer(9, "10.0.0.9:32749")});
    const int before = b.harness.node.m_get_banned_calls;
    b.network().selectPeer(7);
    QVERIFY(b.network().banPeer(7, 3600));
    QVERIFY(b.settle());
    const auto calls = b.harness.node.peerCalls();
    QCOMPARE(calls.size(), size_t(1));
    QCOMPARE(calls[0].name, std::string("banNode"));
    QCOMPARE(calls[0].node_id, int64_t(7));
    QCOMPARE(calls[0].seconds, int64_t(3600));
    QVERIFY2(calls[0].thread != std::this_thread::get_id(), "banNode ran on the GUI thread");
    QCOMPARE(b.network().selectedPeerId(), qint64(-1));
    QCOMPARE(b.harness.node.m_get_banned_calls.load(), before + 1);

    // Another peer selected while the ban waits stays selected.
    QVERIFY(b.latchLane());
    b.network().selectPeer(7);
    QVERIFY(b.network().banPeer(7, 3600));
    b.network().selectPeer(9);
    b.lane.open = true;
    QVERIFY(b.settle());
    QCOMPARE(b.harness.node.peerCalls().size(), size_t(2));
    QCOMPARE(b.network().selectedPeerId(), qint64(9));
    QVERIFY(!b.network().peerDetail().isEmpty());
}

void QmlNetworkAdapterTests::disconnectKeepsAnotherSelection()
{
    Bench b;
    b.setPeers({Peer(7, "10.0.0.7:32749"), Peer(9, "10.0.0.9:32749")});
    b.harness.node.m_disconnect_result = true;
    QVERIFY(b.latchLane());
    b.network().selectPeer(7);
    QVERIFY(b.network().disconnectPeer(7));
    b.network().selectPeer(9);
    b.lane.open = true;
    QVERIFY(b.settle());
    const auto calls = b.harness.node.peerCalls();
    QCOMPARE(calls.size(), size_t(1));
    QCOMPARE(calls[0].name, std::string("disconnectNode"));
    QCOMPARE(calls[0].node_id, int64_t(7));
    QVERIFY(calls[0].thread != std::this_thread::get_id());
    QCOMPARE(b.network().selectedPeerId(), qint64(9));
    QVERIFY(!b.network().peerDetail().isEmpty());

    // With the peer still selected: only a disconnect that worked clears it.
    b.network().selectPeer(7);
    b.harness.node.m_disconnect_result = false;
    QVERIFY(b.network().disconnectPeer(7));
    QVERIFY(b.settle());
    QCOMPARE(b.network().selectedPeerId(), qint64(7));
    b.harness.node.m_disconnect_result = true;
    QVERIFY(b.network().disconnectPeer(7));
    QVERIFY(b.settle());
    QCOMPARE(b.network().selectedPeerId(), qint64(-1));
}

void QmlNetworkAdapterTests::trafficRates()
{
    Bench b(false);
    b.network().setClockForTest([&b] { return b.clock.load(); });
    QCOMPARE(b.network().rangeText(), QStringLiteral("30 m"));
    b.fe.attachModels(b.harness.bundle());
    QTimer* const sampler = b.sampler();
    QVERIFY(sampler);
    QVERIFY(sampler->isActive());
    QCOMPARE(sampler->interval(), 2250);
    sampler->stop();

    QVERIFY(b.tick(1000, 5000));
    QVERIFY(b.settle());
    QCOMPARE(b.network().samplesIn().size(), qsizetype(0));
    b.harness.node.m_total_sent += 5120;
    QVERIFY(b.tick(1000, 10240));
    QVERIFY(b.settle());
    QCOMPARE(b.network().samplesIn(), QVariantList{10.0});
    QCOMPARE(b.network().samplesOut(), QVariantList{5.0});
    QCOMPARE(b.network().maxRate(), 10.0);

    // The maximum is over both lists and over all their samples.
    b.harness.node.m_total_sent += 30720;
    QVERIFY(b.tick(1000, 0));
    QVERIFY(b.settle());
    QCOMPARE(b.network().maxRate(), 30.0);
    QVERIFY(b.tick(1000, 10240));
    QVERIFY(b.settle());
    QCOMPARE(b.network().maxRate(), 30.0);

    for (int i = 0; i < 800; ++i) {
        QVERIFY(b.tick(1000, 20480));
        QVERIFY(b.settle());
    }
    QCOMPARE(b.network().samplesIn().size(), qsizetype(800));
    QCOMPARE(b.network().samplesOut().size(), qsizetype(800));
    QCOMPARE(b.network().samplesIn().last().toDouble(), 20.0);
    QCOMPARE(b.network().maxRate(), 20.0);

    QSignalSpy range_changed(&b.network(), &NetworkAdapter::rangeChanged);
    b.network().setRangeSteps(12);
    QCOMPARE(range_changed.count(), 1);
    sampler->stop();
    QCOMPARE(b.network().rangeText(), QStringLiteral("1 h"));
    QCOMPARE(b.network().samplesIn().size(), qsizetype(0));
    b.network().setRangeSteps(13);
    sampler->stop();
    QCOMPARE(b.network().rangeText(), QStringLiteral("1 h 5 m"));
    b.network().setRangeSteps(289);
    QCOMPARE(b.network().rangeSteps(), 288);
    QCOMPARE(b.network().rangeText(), QStringLiteral("24 h"));
    QCOMPARE(sampler->interval(), 108000);
    b.network().setRangeSteps(0);
    QCOMPARE(b.network().rangeSteps(), 1);
    QVERIFY(sampler->isActive());
    QCOMPARE(sampler->interval(), 375);
    sampler->stop();

    for (int i = 0; i < 2; ++i) {
        QVERIFY(b.tick(1000, 10240));
        QVERIFY(b.settle());
    }
    QCOMPARE(b.network().samplesIn().size(), qsizetype(1));
    // The range it already has empties nothing.
    b.network().setRangeSteps(b.network().rangeSteps());
    QCOMPARE(b.network().samplesIn().size(), qsizetype(1));
    QSignalSpy samples_changed(&b.network(), &NetworkAdapter::samplesChanged);
    b.network().clearTraffic();
    QCOMPARE(samples_changed.count(), 1);
    QVERIFY(sampler->isActive());
    sampler->stop();
    QCOMPARE(b.network().samplesIn().size(), qsizetype(0));
    QCOMPARE(b.network().samplesOut().size(), qsizetype(0));
    QCOMPARE(b.network().maxRate(), 0.0);
    QVERIFY(b.tick(1000, 10240));
    QVERIFY(b.settle());
    QCOMPARE(b.network().samplesIn().size(), qsizetype(0));
}

void QmlNetworkAdapterTests::trafficLateReadNoSpike()
{
    Bench b;
    b.network().setClockForTest([&b] { return b.clock.load(); });
    const int interval = b.sampler()->interval();
    b.sampler()->stop();
    QCOMPARE(interval, 2250);
    QVERIFY(b.tick(interval, 0));
    QVERIFY(b.settle());
    QCOMPARE(b.network().samplesIn().size(), qsizetype(0));

    // Three intervals pass at 10 kB/s while the lane is busy.
    const int before = b.harness.node.m_sampler_reads;
    QVERIFY(b.latchLane());
    for (int i = 0; i < 3; ++i) QVERIFY(b.tick(interval, 23040));
    b.lane.open = true;
    // Twice: a read that a delivery posts would run behind the first.
    QVERIFY(b.settle());
    QVERIFY(b.settle());
    QCOMPARE(b.network().samplesIn(), QVariantList{10.0});
    QCOMPARE(b.harness.node.m_sampler_reads.load(), before + 1);

    // Two reads at one time make no sample.
    b.network().clearTraffic();
    b.sampler()->stop();
    QVERIFY(b.tick(interval, 0));
    QVERIFY(b.settle());
    QVERIFY(b.tick(0, 10240));
    QVERIFY(b.settle());
    QCOMPARE(b.network().samplesIn().size(), qsizetype(0));
}

void QmlNetworkAdapterTests::trafficClearDuringRead_data()
{
    QTest::addColumn<bool>("change_range");
    QTest::newRow("clearTraffic") << false;
    QTest::newRow("setRangeSteps") << true;
}

void QmlNetworkAdapterTests::trafficClearDuringRead()
{
    QFETCH(const bool, change_range);
    Bench b;
    b.network().setClockForTest([&b] { return b.clock.load(); });
    b.sampler()->stop();
    QVERIFY(b.tick(1000, 0));
    QVERIFY(b.settle());

    const int before = b.harness.node.m_sampler_reads;
    QVERIFY(b.latchLane());
    QVERIFY(b.tick(1000, 50000));
    if (change_range) {
        b.network().setRangeSteps(12);
    } else {
        b.network().clearTraffic();
    }
    b.sampler()->stop();
    b.lane.open = true;
    QVERIFY(b.settle());
    for (int i = 0; i < 2; ++i) {
        QVERIFY(b.tick(1000, 10240));
        QVERIFY(b.settle());
    }
    QCOMPARE(b.network().samplesIn(), QVariantList{10.0});
    QCOMPARE(b.harness.node.m_sampler_reads.load(), before + 3);
}

void QmlNetworkAdapterTests::trafficStaleReadKeepsNewOne()
{
    // A read from before Clear comes back while the read posted after it still
    // waits: the next tick is dropped all the same.
    qml_test::Latch second;
    bool stale_delivered = false;
    Bench b;
    // Before the bench goes, which waits for the lane.
    const qml_test::ScopeExit open_second([&second] { second.open = true; });
    b.sampler()->stop();
    const int before = b.harness.node.m_sampler_reads;
    QVERIFY(b.latchLane());
    QVERIFY(b.tick(1000, 0));
    b.network().clearTraffic();
    b.sampler()->stop();
    QVERIFY(b.fe.callRunner().postSerial([] {}, [&stale_delivered] { stale_delivered = true; }));
    QVERIFY(b.fe.callRunner().postSerial([&second] { second.wait(); }, [] {}));
    QVERIFY(b.tick(1000, 0));
    b.lane.open = true;
    QVERIFY(qml_test::PumpUntil([&stale_delivered] { return stale_delivered; }, qml_test::WAIT_BOUND));
    QCOMPARE(b.harness.node.m_sampler_reads.load(), before + 1);
    QVERIFY(b.tick(1000, 0));
    second.open = true;
    // Twice: a read that a delivery posts would run behind the first.
    QVERIFY(b.settle());
    QVERIFY(b.settle());
    QCOMPARE(b.harness.node.m_sampler_reads.load(), before + 2);
}

void QmlNetworkAdapterTests::trafficSteadyClock()
{
    // The clock that the application uses counts milliseconds.
    Bench b;
    b.sampler()->stop();
    const auto start = std::chrono::steady_clock::now();
    QVERIFY(b.tick(0, 0));
    QVERIFY(b.settle());
    qml_test::PumpFor(50ms);
    QVERIFY(b.tick(0, 10240));
    QVERIFY(b.settle());
    // Both reads lie within this time. One more for the rounding to whole ms.
    const double longest_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() + 1.0;
    const QVariantList samples = b.network().samplesIn();
    QCOMPARE(samples.size(), qsizetype(1));
    QVERIFY2(samples.at(0).toDouble() >= 10.0 * 1000.0 / longest_ms, qPrintable(samples.at(0).toString()));
    // 10 kB in 50 ms or more: 200 kB/s at most.
    QVERIFY2(samples.at(0).toDouble() < 1000.0, qPrintable(samples.at(0).toString()));
}

void QmlNetworkAdapterTests::trafficTotals()
{
    Bench b;
    const struct {
        quint64 in;
        quint64 out;
        const char* in_text;
        const char* out_text;
    } totals[] = {
        {1023, 1024, "1023 B", "1 KB"},
        {1048575, 1048576, "1023 KB", "1 MB"},
        {1073741823, 1073741824, "1023 MB", "1 GB"},
    };
    QSignalSpy bytes_changed(&b.network(), &NetworkAdapter::bytesChanged);
    for (const auto& total : totals) {
        emit b.harness.client.bytesChanged(total.in, total.out);
        QCOMPARE(b.network().bytesInText(), QString::fromLatin1(total.in_text));
        QCOMPARE(b.network().bytesOutText(), QString::fromLatin1(total.out_text));
    }
    QCOMPARE(bytes_changed.count(), 3);
}

void QmlNetworkAdapterTests::suppressStopsSampler_data()
{
    // ClientModel's poll takes the option's text: only "true" suppresses.
    QTest::addColumn<QString>("value");
    QTest::addColumn<bool>("suppressed");
    QTest::newRow("true") << QStringLiteral("true") << true;
    QTest::newRow("1") << QStringLiteral("1") << false;
}

void QmlNetworkAdapterTests::suppressStopsSampler()
{
    QFETCH(const QString, value);
    QFETCH(const bool, suppressed);
    gArgs.ForceSetArg(SUPPRESS_ARG, value.toStdString());
    qml_test::ScopeExit restore([] { gArgs.ClearForcedArg(SUPPRESS_ARG); });
    Bench b(false);
    QVERIFY(!b.network().trafficSuppressed());
    QSignalSpy told(&b.network(), &NetworkAdapter::trafficSuppressedChanged);
    b.fe.attachModels(b.harness.bundle());
    QCOMPARE(told.count(), 1);
    QCOMPARE(b.network().trafficSuppressed(), suppressed);
    QCOMPARE(b.sampler()->isActive(), !suppressed);
    b.sampler()->stop();
    const int before = b.harness.node.m_sampler_reads;
    QVERIFY(b.tick(1000, 0));
    QVERIFY(b.settle());
    QCOMPARE(b.harness.node.m_sampler_reads.load(), before + (suppressed ? 0 : 1));
    // Detached, the graph is not called turned off.
    b.network().detach();
    QVERIFY(!b.network().trafficSuppressed());
    QCOMPARE(told.count(), 2);
}

void QmlNetworkAdapterTests::detachEndsDeliveries()
{
    Bench b;
    b.network().setClockForTest([&b] { return b.clock.load(); });
    b.sampler()->stop();
    QVERIFY(b.tick(1000, 0));
    QVERIFY(b.settle());
    const int before = b.harness.node.m_sampler_reads;
    QVERIFY(b.tick(1000, 10240));
    // Only the adapter is detached here: the front end closes the runner too,
    // which alone would drop the read's result.
    b.network().detach();
    QSignalSpy samples_changed(&b.network(), &NetworkAdapter::samplesChanged);
    QVERIFY(b.settle());
    QCOMPARE(b.harness.node.m_sampler_reads.load(), before + 1);
    QVERIFY2(b.network().samplesIn().isEmpty(), "a read delivered its result after the detach");
    QCOMPARE(samples_changed.count(), 0);

    // The client model lives on for a while: its signals change nothing.
    QSignalSpy bytes_changed(&b.network(), &NetworkAdapter::bytesChanged);
    emit b.harness.client.bytesChanged(1024, 1024);
    QCOMPARE(bytes_changed.count(), 0);
    // Its tables live on too.
    QSignalSpy bans_visible_changed(&b.network(), &NetworkAdapter::bansVisibleChanged);
    b.harness.node.setBanned({{"10.0.0.7/32", 1700000000}});
    b.harness.client.getBanTableModel()->refresh();
    b.setPeers({Peer(7, "10.0.0.7:32749")});
    QCOMPARE(bans_visible_changed.count(), 0);
    QCOMPARE(b.network().bans()->rowCount(), 0);
    QCOMPARE(b.network().peers()->rowCount(), 0);
}

void QmlNetworkAdapterTests::networkUnattachedSafe()
{
    Bench b(false);
    const auto check = [&b] {
        NetworkAdapter& network = b.network();
        QVERIFY(!network.disconnectPeer(7));
        QVERIFY(!network.banPeer(7, 3600));
        QVERIFY(!network.unban(QStringLiteral("10.0.0.7/32")));
        network.selectPeer(7);
        network.setWindowVisible(true);
        network.setWindowVisible(false);
        network.clearTraffic();
        network.stopPolling();
        QCOMPARE(network.selectedPeerId(), qint64(-1));
        QCOMPARE(network.peers()->rowCount(), 0);
        QVERIFY(!b.sampler()->isActive());
        QVERIFY(b.harness.node.peerCalls().empty());
        QCOMPARE(b.harness.node.m_sampler_reads.load(), 0);
    };
    b.harness.node.setPeers({Peer(7, "10.0.0.7:32749")});
    b.peers().refresh();
    check();
    if (QTest::currentTestFailed()) return;
    b.fe.attachModels(b.harness.bundle());
    QCOMPARE(b.network().peers()->rowCount(), 1);
    QVERIFY2(b.sampler()->isActive(), "attach did not start the sampler after a stopPolling()");
    b.fe.detachModels();
    check();
}
