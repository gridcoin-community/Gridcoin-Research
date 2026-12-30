// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/networkadapter.h>

#include <interfaces/node.h>
#include <qt/bantablemodel.h>
#include <qt/clientmodel.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/peertablemodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <util/time.h>

#include <QCoreApplication>
#include <QJSEngine>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <utility>

namespace {

//! The width of the traffic graph in samples, as TrafficGraphWidget's.
constexpr int TRAFFIC_SAMPLES = 800;
//! The range slider's step in minutes, and its largest value: a day.
constexpr int MINUTES_PER_STEP = 5;
constexpr int MAX_RANGE_STEPS = 288;

int64_t SteadyMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

//! kB/s, as TrafficGraphWidget::updateRates.
double Rate(quint64 delta, int64_t elapsed_ms)
{
    return static_cast<double>(delta) / 1024.0 * 1000.0 / static_cast<double>(elapsed_ms);
}

//! RPCConsole::FormatBytes.
QString FormatTotal(quint64 bytes)
{
    if (bytes < 1024) return QCoreApplication::translate("RPCConsole", "%1 B").arg(bytes);
    if (bytes < 1024 * 1024) return QCoreApplication::translate("RPCConsole", "%1 KB").arg(bytes / 1024);
    if (bytes < 1024 * 1024 * 1024) {
        return QCoreApplication::translate("RPCConsole", "%1 MB").arg(bytes / 1024 / 1024);
    }
    return QCoreApplication::translate("RPCConsole", "%1 GB").arg(bytes / 1024 / 1024 / 1024);
}

QString Since(int64_t time)
{
    return GUIUtil::formatDurationStr(static_cast<int>(GetTimeSeconds() - time));
}

QString SinceOrNever(int64_t time)
{
    return time ? Since(time) : QCoreApplication::translate("RPCConsole", "never");
}

//! RPCConsole::updateNodeDetail's texts. Its heading is markup around two node
//! strings; here each is a value of its own, for a plain-text item.
QVariantMap PeerDetail(const interfaces::PeerInfo& peer)
{
    QString subversion;
    if (!peer.subversion.empty()) {
        subversion = QString::fromStdString(peer.subversion.substr(1, peer.subversion.length() - 2));
    }
    const QString via = peer.addr_local.empty()
                            ? QString()
                            : QCoreApplication::translate("RPCConsole", "via %1")
                                  .arg(QString::fromStdString(peer.addr_local));
    return {
        {QStringLiteral("address"), QString::fromStdString(peer.addr_name)},
        {QStringLiteral("nodeIdText"),
         QCoreApplication::translate("RPCConsole", "(node id: %1)").arg(QString::number(peer.id))},
        {QStringLiteral("viaText"), via},
        {QStringLiteral("services"), GUIUtil::formatServicesStr(peer.services)},
        {QStringLiteral("lastSend"), SinceOrNever(peer.last_send)},
        {QStringLiteral("lastRecv"), SinceOrNever(peer.last_recv)},
        {QStringLiteral("bytesSent"), GUIUtil::formatBytes(peer.send_bytes)},
        {QStringLiteral("bytesRecv"), GUIUtil::formatBytes(peer.recv_bytes)},
        {QStringLiteral("connTime"), Since(peer.time_connected)},
        {QStringLiteral("pingTime"), GUIUtil::formatPingTime(peer.ping_time)},
        {QStringLiteral("pingWait"), GUIUtil::formatPingTime(peer.ping_wait)},
        {QStringLiteral("minPing"), GUIUtil::formatPingTime(peer.min_ping)},
        {QStringLiteral("timeOffset"), GUIUtil::formatTimeOffset(peer.time_offset)},
        {QStringLiteral("version"), QString::number(peer.version)},
        {QStringLiteral("subversion"), subversion},
        {QStringLiteral("direction"), peer.inbound ? QCoreApplication::translate("RPCConsole", "Inbound")
                                                   : QCoreApplication::translate("RPCConsole", "Outbound")},
        {QStringLiteral("startingHeight"), QString::number(peer.starting_height)},
        {QStringLiteral("banScore"), QString::number(peer.misbehavior)},
    };
}

QVariantList ToVariants(const std::deque<double>& samples)
{
    QVariantList list;
    list.reserve(static_cast<qsizetype>(samples.size()));
    for (const double sample : samples) list.append(sample);
    return list;
}

//! The roles, in the order of PeerTableModel::ColumnIndex.
QList<QByteArray> PeerRoles()
{
    static_assert(PeerTableModel::NetNodeId == 0 && PeerTableModel::Address == 1 && PeerTableModel::Ping == 2 &&
                  PeerTableModel::Sent == 3 && PeerTableModel::Received == 4 && PeerTableModel::Subversion == 5);
    return {QByteArrayLiteral("nodeId"), QByteArrayLiteral("address"), QByteArrayLiteral("ping"),
            QByteArrayLiteral("sent"), QByteArrayLiteral("received"), QByteArrayLiteral("userAgent")};
}

//! The roles, in the order of BanTableModel::ColumnIndex.
QList<QByteArray> BanRoles()
{
    static_assert(BanTableModel::Address == 0 && BanTableModel::Bantime == 1);
    return {QByteArrayLiteral("subnet"), QByteArrayLiteral("bannedUntil")};
}

} // namespace

TableColumnRolesProxy::TableColumnRolesProxy(QList<QByteArray> role_names, QObject* parent)
    : QAbstractListModel(parent), m_role_names(std::move(role_names))
{
}

void TableColumnRolesProxy::setSource(QAbstractItemModel* source)
{
    beginResetModel();
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    m_source = source;
    m_rows = m_source ? m_source->rowCount(QModelIndex()) : 0;
    endResetModel();
    if (!m_source) return;

    m_connections = {
        connect(m_source, &QAbstractItemModel::layoutChanged, this, [this] { updateRows(); }),
        connect(m_source, &QAbstractItemModel::modelReset, this, [this] { updateRows(); }),
        connect(m_source, &QAbstractItemModel::rowsInserted, this, [this] { updateRows(); }),
        connect(m_source, &QAbstractItemModel::rowsRemoved, this, [this] { updateRows(); }),
        connect(m_source, &QAbstractItemModel::rowsMoved, this, [this] { updateRows(); }),
        connect(m_source, &QAbstractItemModel::dataChanged, this,
                [this](const QModelIndex& top_left, const QModelIndex& bottom_right) {
                    emit dataChanged(index(top_left.row()), index(bottom_right.row()));
                }),
    };
}

void TableColumnRolesProxy::updateRows()
{
    // All of it after the source's change, not around it: a refresh that throws
    // between the source's two layout signals would leave a change open here.
    const int rows = m_source->rowCount(QModelIndex());
    const int kept = std::min(m_rows, rows);
    if (rows > m_rows) {
        beginInsertRows(QModelIndex(), m_rows, rows - 1);
        m_rows = rows;
        endInsertRows();
    } else if (rows < m_rows) {
        beginRemoveRows(QModelIndex(), rows, m_rows - 1);
        m_rows = rows;
        endRemoveRows();
    }
    if (kept > 0) emit dataChanged(index(0), index(kept - 1));
}

int TableColumnRolesProxy::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : m_rows;
}

QVariant TableColumnRolesProxy::data(const QModelIndex& index, int role) const
{
    const int column = role - (Qt::UserRole + 1);
    if (!index.isValid() || !m_source || column < 0 || column >= m_role_names.size()) return QVariant();
    return m_source->data(m_source->index(index.row(), column, QModelIndex()), Qt::DisplayRole);
}

QHash<int, QByteArray> TableColumnRolesProxy::roleNames() const
{
    QHash<int, QByteArray> names;
    for (int column = 0; column < m_role_names.size(); ++column) {
        names.insert(Qt::UserRole + 1 + column, m_role_names.at(column));
    }
    return names;
}

NetworkAdapter::NetworkAdapter(int marker)
    : QObject(nullptr),
      m_marker(marker),
      m_peers(PeerRoles()),
      m_bans(BanRoles()),
      m_sampler(new QTimer(this)),
      m_clock(SteadyMillis)
{
    m_sampler->setObjectName(QStringLiteral("trafficSampler"));
    connect(m_sampler, &QTimer::timeout, this, &NetworkAdapter::sampleTick);
}

NetworkAdapter* NetworkAdapter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("NetworkAdapter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->network(), QJSEngine::CppOwnership);
    return &provider->network();
}

void NetworkAdapter::attach(ClientModel& client, QmlCallRunner& runner)
{
    m_client = &client;
    m_runner = &runner;
    m_stopped = false;

    PeerTableModel* const peers = client.getPeerTableModel();
    BanTableModel* const bans = client.getBanTableModel();
    m_peers.setSource(peers);
    m_bans.setSource(bans);
    m_connections = {
        connect(peers, &QAbstractItemModel::layoutChanged, this, [this] { onPeersChanged(); }),
        connect(bans, &QAbstractItemModel::layoutChanged, this, [this] { updateBansVisible(); }),
        connect(&client, &ClientModel::bytesChanged, this, &NetworkAdapter::onBytesChanged),
    };
    updateBansVisible();
    if (m_visible_windows > 0) peers->startAutoRefresh();
    emit trafficSuppressedChanged();
    restartSampler();
}

void NetworkAdapter::detach()
{
    if (!m_client) return;
    m_client->getPeerTableModel()->stopAutoRefresh();
    m_sampler->stop();
    // A hidden debug window can still hold a list over a proxy when the client
    // model dies.
    m_peers.setSource(nullptr);
    m_bans.setSource(nullptr);
    clearSelection();
    if (m_bans_visible) {
        m_bans_visible = false;
        emit bansVisibleChanged();
    }
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    ++m_epoch;
    ++m_sample_epoch;
    m_client = nullptr;
    m_runner = nullptr;
    emit trafficSuppressedChanged();
}

void NetworkAdapter::stopPolling()
{
    m_stopped = true;
    m_sampler->stop();
    if (m_client) m_client->getPeerTableModel()->stopAutoRefresh();
}

void NetworkAdapter::selectPeer(qint64 id)
{
    // The table's record is read here and not kept: the next refresh frees it.
    const interfaces::PeerInfo* peer = nullptr;
    if (m_client) {
        PeerTableModel* const table = m_client->getPeerTableModel();
        const int row = table->getRowByNodeId(id);
        if (row >= 0) peer = table->getNodeStats(row);
    }
    if (peer) {
        setSelection(id, PeerDetail(*peer));
    } else {
        clearSelection();
    }
}

void NetworkAdapter::clearSelection()
{
    setSelection(-1, QVariantMap());
}

void NetworkAdapter::setSelection(qint64 id, const QVariantMap& detail)
{
    const bool id_changed = std::exchange(m_selected_peer, id) != id;
    const bool detail_changed = m_peer_detail != detail;
    m_peer_detail = detail;
    if (id_changed) emit selectedPeerIdChanged();
    if (detail_changed) emit peerDetailChanged();
}

void NetworkAdapter::onPeersChanged()
{
    if (m_selected_peer >= 0) selectPeer(m_selected_peer);
}

void NetworkAdapter::setWindowVisible(bool visible)
{
    const int before = m_visible_windows;
    m_visible_windows = std::max(0, before + (visible ? 1 : -1));
    if (m_stopped || !m_client) return;
    if (before == 0 && m_visible_windows == 1) m_client->getPeerTableModel()->startAutoRefresh();
    if (before == 1 && m_visible_windows == 0) m_client->getPeerTableModel()->stopAutoRefresh();
}

bool NetworkAdapter::disconnectPeer(qint64 id)
{
    if (!m_client || !m_runner) return false;
    interfaces::Node& node = m_client->node();
    auto disconnected = std::make_shared<bool>(false);
    const uint64_t epoch = m_epoch;
    return m_runner->postSerial([&node, disconnected, id] { *disconnected = node.disconnectNode(id); },
                                [this, disconnected, epoch, id] {
                                    if (epoch != m_epoch) return;
                                    // The user may have selected another peer meanwhile.
                                    if (*disconnected && m_selected_peer == id) clearSelection();
                                });
}

bool NetworkAdapter::banPeer(qint64 id, qint64 seconds)
{
    if (!m_client || !m_runner) return false;
    interfaces::Node& node = m_client->node();
    const uint64_t epoch = m_epoch;
    return m_runner->postSerial([&node, id, seconds] { node.banNode(id, seconds); },
                                [this, epoch, id] {
                                    if (epoch != m_epoch) return;
                                    if (m_selected_peer == id) clearSelection();
                                    refreshBans();
                                });
}

bool NetworkAdapter::unban(const QString& subnet)
{
    if (!m_client || !m_runner) return false;
    interfaces::Node& node = m_client->node();
    auto unbanned = std::make_shared<bool>(false);
    const uint64_t epoch = m_epoch;
    return m_runner->postSerial(
        [&node, unbanned, address = subnet.toStdString()] { *unbanned = node.unban(address); },
        [this, unbanned, epoch] {
            if (epoch != m_epoch) return;
            if (*unbanned) refreshBans();
        });
}

void NetworkAdapter::refreshBans()
{
    if (m_stopped || !m_client) return;
    m_client->getBanTableModel()->refresh();
}

void NetworkAdapter::updateBansVisible()
{
    const bool visible = m_client && m_client->getBanTableModel()->shouldShow();
    if (visible == m_bans_visible) return;
    m_bans_visible = visible;
    emit bansVisibleChanged();
}

void NetworkAdapter::onBytesChanged(quint64 total_in, quint64 total_out)
{
    m_bytes_in_text = FormatTotal(total_in);
    m_bytes_out_text = FormatTotal(total_out);
    emit bytesChanged();
}

void NetworkAdapter::clearTraffic()
{
    restartSampler();
}

void NetworkAdapter::setRangeSteps(int steps)
{
    const int clamped = std::clamp(steps, 1, MAX_RANGE_STEPS);
    if (clamped == m_range_steps) return;
    m_range_steps = clamped;
    emit rangeChanged();
    restartSampler();
}

QString NetworkAdapter::rangeText() const
{
    // RPCConsole::setTrafficGraphRange.
    const int minutes = m_range_steps * MINUTES_PER_STEP;
    if (minutes < 60) return QCoreApplication::translate("RPCConsole", "%1 m").arg(minutes);
    if (minutes % 60 == 0) return QCoreApplication::translate("RPCConsole", "%1 h").arg(minutes / 60);
    return QCoreApplication::translate("RPCConsole", "%1 h %2 m").arg(minutes / 60).arg(minutes % 60);
}

QVariantList NetworkAdapter::samplesIn() const
{
    return ToVariants(m_samples_in);
}

QVariantList NetworkAdapter::samplesOut() const
{
    return ToVariants(m_samples_out);
}

bool NetworkAdapter::trafficSuppressed() const
{
    OptionsModel* const options = m_client ? m_client->getOptionsModel() : nullptr;
    return options && options->getSuppressNetworkGraph();
}

void NetworkAdapter::setClockForTest(std::function<int64_t()> clock)
{
    m_clock = std::move(clock);
}

void NetworkAdapter::sampleTick()
{
    if (m_stopped || !m_client || !m_runner || m_sample_in_flight || trafficSuppressed()) return;
    interfaces::Node& node = m_client->node();
    auto result = std::make_shared<TrafficReading>();
    const uint64_t epoch = m_sample_epoch;
    // The clock is read beside the counters, so a read that waited in the lane
    // is divided by the time that really passed.
    if (!m_runner->postSerial(
            [&node, result, clock = m_clock] {
                result->in = node.getTotalBytesRecv();
                result->out = node.getTotalBytesSent();
                result->at_ms = clock();
            },
            [this, result, epoch] { deliverSample(epoch, *result); })) {
        return;
    }
    m_sample_in_flight = true;
}

void NetworkAdapter::deliverSample(uint64_t epoch, const TrafficReading& now)
{
    // A stale read leaves the in-flight flag alone: a read posted after the
    // move may own it.
    if (epoch != m_sample_epoch) return;
    m_sample_in_flight = false;
    const std::optional<TrafficReading> last = std::exchange(m_last_reading, now);
    if (!last) return;
    const int64_t elapsed_ms = now.at_ms - last->at_ms;
    if (elapsed_ms <= 0) return;
    appendSample(Rate(now.in - last->in, elapsed_ms), Rate(now.out - last->out, elapsed_ms));
}

void NetworkAdapter::appendSample(double in, double out)
{
    m_samples_in.push_front(in);
    m_samples_out.push_front(out);
    if (m_samples_in.size() > static_cast<size_t>(TRAFFIC_SAMPLES)) {
        m_samples_in.pop_back();
        m_samples_out.pop_back();
    }
    m_max_rate = std::max(*std::max_element(m_samples_in.begin(), m_samples_in.end()),
                          *std::max_element(m_samples_out.begin(), m_samples_out.end()));
    emit samplesChanged();
}

void NetworkAdapter::restartSampler()
{
    ++m_sample_epoch;
    m_sample_in_flight = false;
    m_last_reading.reset();
    m_samples_in.clear();
    m_samples_out.clear();
    m_max_rate = 0.0;
    emit samplesChanged();
    m_sampler->stop();
    if (m_stopped || !m_client || trafficSuppressed()) return;
    m_sampler->start(m_range_steps * MINUTES_PER_STEP * 60 * 1000 / TRAFFIC_SAMPLES);
}
