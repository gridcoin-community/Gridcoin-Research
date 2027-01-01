// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_NETWORKADAPTER_H
#define BITCOIN_QT_QUICK_NETWORKADAPTER_H

#include <QtQml/qqmlregistration.h>

#include <QAbstractItemModel>
#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QModelIndex>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <type_traits>
#include <vector>

class ClientModel;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class QTimer;

namespace interfaces {
class Node;
} // namespace interfaces

//! A list over a table model: column `c` of the source is the role
//! `role_names[c]` of the row. The peer and ban tables replace all their rows at
//! each refresh and say so with layoutChanged. The list then tells its views that
//! every row has new data, and adds or drops rows at its end, but never resets:
//! a view would jump back to its current row at each refresh.
class TableColumnRolesProxy : public QAbstractListModel
{
    Q_OBJECT

public:
    explicit TableColumnRolesProxy(QList<QByteArray> role_names, QObject* parent = nullptr);

    //! Follows `source` instead of the present one, as a model reset. Null: no
    //! rows. The source must outlive its use here.
    void setSource(QAbstractItemModel* source);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

private:
    //! Brings the list up to its source after a change of rows or layout.
    void updateRows();

    const QList<QByteArray> m_role_names;
    QAbstractItemModel* m_source{nullptr};
    //! The rows the views know of.
    int m_rows{0};
    std::vector<QMetaObject::Connection> m_connections;
};

//! One read of the node's traffic totals.
struct TrafficReading {
    quint64 in{0};
    quint64 out{0};
    int64_t at_ms{0};
};

//! The QML singleton `Network`: the debug window's peers, bans and network
//! traffic. It is owned by QmlProvider, which hands QML this instance through
//! create(). The two tables are ClientModel's own, whose refresh reads the node
//! on the GUI thread, as under Widgets. The traffic samples and the actions run
//! on the call runner's serial lane.
class NetworkAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Network)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QAbstractItemModel* peers READ peers CONSTANT)
    Q_PROPERTY(QAbstractItemModel* bans READ bans CONSTANT)
    Q_PROPERTY(bool bansVisible READ bansVisible NOTIFY bansVisibleChanged)
    Q_PROPERTY(qint64 selectedPeerId READ selectedPeerId NOTIFY selectedPeerIdChanged)
    Q_PROPERTY(QVariantMap peerDetail READ peerDetail NOTIFY peerDetailChanged)
    Q_PROPERTY(QVariantList samplesIn READ samplesIn NOTIFY samplesChanged)
    Q_PROPERTY(QVariantList samplesOut READ samplesOut NOTIFY samplesChanged)
    Q_PROPERTY(double maxRate READ maxRate NOTIFY samplesChanged)
    Q_PROPERTY(int rangeSteps READ rangeSteps NOTIFY rangeChanged)
    Q_PROPERTY(QString rangeText READ rangeText NOTIFY rangeChanged)
    Q_PROPERTY(bool trafficSuppressed READ trafficSuppressed NOTIFY trafficSuppressedChanged)
    Q_PROPERTY(QString bytesInText READ bytesInText NOTIFY bytesChanged)
    Q_PROPERTY(QString bytesOutText READ bytesOutText NOTIFY bytesChanged)

public:
    //! `marker` identifies the provider that owns this instance.
    explicit NetworkAdapter(int marker);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static NetworkAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Follows the client model's tables and starts the traffic sampler. The
    //! model and the runner must outlive the matching detach().
    void attach(ClientModel& client, QmlCallRunner& runner);
    //! Lets go of the model and its tables; a call still in flight delivers
    //! nothing. The count of visible windows is kept. A detach() before
    //! attach() does nothing.
    void detach();
    //! The core has gone while the event loop still runs. For good: only attach()
    //! polls again.
    void stopPolling();

    //! Shows the detail of the peer `id`, or clears the selection when the
    //! table has no such peer.
    Q_INVOKABLE void selectPeer(qint64 id);
    Q_INVOKABLE void clearSelection();
    //! A window that shows the peers was shown or hidden. The peer table reads
    //! the node every few seconds while at least one is visible.
    Q_INVOKABLE void setWindowVisible(bool visible);

    //! Each returns whether the call was posted; false when unattached.
    Q_INVOKABLE bool disconnectPeer(qint64 id);
    Q_INVOKABLE bool banPeer(qint64 id, qint64 seconds);
    Q_INVOKABLE bool unban(const QString& subnet);

    //! Empties the traffic graph and starts it again.
    Q_INVOKABLE void clearTraffic();
    //! The graph's range in steps of five minutes, 1 to 288. A change empties
    //! the graph.
    Q_INVOKABLE void setRangeSteps(int steps);

    int marker() const { return m_marker; }
    QAbstractItemModel* peers() { return &m_peers; }
    QAbstractItemModel* bans() { return &m_bans; }
    bool bansVisible() const { return m_bans_visible; }
    qint64 selectedPeerId() const { return m_selected_peer; }
    QVariantMap peerDetail() const { return m_peer_detail; }
    QVariantList samplesIn() const;
    QVariantList samplesOut() const;
    double maxRate() const { return m_max_rate; }
    int rangeSteps() const { return m_range_steps; }
    QString rangeText() const;
    //! -suppressnetworkgraph, by the rule ClientModel's own poll follows.
    bool trafficSuppressed() const;
    QString bytesInText() const { return m_bytes_in_text; }
    QString bytesOutText() const { return m_bytes_out_text; }

    //! Replaces the steady clock, in ms, that dates each traffic read. It is
    //! called on the serial lane.
    void setClockForTest(std::function<int64_t()> clock);

signals:
    void bansVisibleChanged();
    void selectedPeerIdChanged();
    void peerDetailChanged();
    void samplesChanged();
    void rangeChanged();
    void trafficSuppressedChanged();
    void bytesChanged();

private:
    //! Sets the selection and its detail, each signalled only on a change.
    void setSelection(qint64 id, const QVariantMap& detail);
    void onPeersChanged();
    void updateBansVisible();
    //! Reads the ban table again: a node call on the GUI thread, as in Widgets.
    //! Skipped after stopPolling(): the call would throw through Qt.
    void refreshBans();
    void onBytesChanged(quint64 total_in, quint64 total_out);

    //! The sampler's timeout. Dropped, not remembered, while a read is in
    //! flight: the next tick measures over the longer time.
    void sampleTick();
    void deliverSample(uint64_t epoch, const TrafficReading& now);
    void appendSample(double in, double out);
    //! Starts the sampler over: an earlier read never becomes a sample.
    void restartSampler();

    int m_marker;
    ClientModel* m_client{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::vector<QMetaObject::Connection> m_connections;
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};
    //! See stopPolling().
    bool m_stopped{false};

    TableColumnRolesProxy m_peers;
    TableColumnRolesProxy m_bans;
    bool m_bans_visible{false};
    qint64 m_selected_peer{-1};
    QVariantMap m_peer_detail;
    int m_visible_windows{0};

    QTimer* m_sampler; //!< Never null: a child made by the constructor.
    std::function<int64_t()> m_clock;
    int m_range_steps{6};
    //! Moved by every restart of the sampler and every detach().
    uint64_t m_sample_epoch{0};
    bool m_sample_in_flight{false};
    std::optional<TrafficReading> m_last_reading;
    //! kB/s, the newest first.
    std::deque<double> m_samples_in;
    std::deque<double> m_samples_out;
    double m_max_rate{0.0};
    QString m_bytes_in_text;
    QString m_bytes_out_text;
};

static_assert(!std::is_default_constructible_v<NetworkAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_NETWORKADAPTER_H
