#ifndef BITCOIN_QT_CLIENTMODEL_H
#define BITCOIN_QT_CLIENTMODEL_H

#include "interfaces/gui_state.h"
#include "interfaces/node.h"
#include "qt/guistatecache.h"
#include "qt/notificationlifetime.h"

#include <QObject>

#include <memory>
#include <vector>

class OptionsModel;
class AddressTableModel;
class TransactionTableModel;
class BanTableModel;
class PeerTableModel;

namespace interfaces {
class Handler;
} // namespace interfaces

QT_BEGIN_NAMESPACE
class QDateTime;
class QTimer;
QT_END_NAMESPACE

/** Model for Bitcoin network client. */
class ClientModel : public QObject
{
    Q_OBJECT
public:
    explicit ClientModel(interfaces::Node& node,
                         interfaces::GuiState& gui_state,
                         OptionsModel* optionsModel,
                         QObject* parent = nullptr);
    ~ClientModel();

    interfaces::Node& node() const { return m_node; }
    //! The core's pushed chain and staking state, as the GUI last received it.
    GuiStateCache* guiState() const { return m_gui_state_cache; }
    OptionsModel *getOptionsModel();
    PeerTableModel *getPeerTableModel();
    BanTableModel *getBanTableModel();

    int getNumConnections() const;
    int getNumBlocks() const;
    quint64 getTotalBytesRecv() const;
    quint64 getTotalBytesSent() const;

    QDateTime getLastBlockDate() const;

    //! Return true if client connected to testnet
    bool isTestNet() const;
    //! Return true if client connected to mainnet. Distinct from !isTestNet(),
    //! which is also true on regtest.
    bool isMainNet() const;
    //! Return true if core is doing initial block download
    bool inInitialBlockDownload() const;
    //! Return conservative estimate of total number of blocks, or 0 if unknown
    int getNumBlocksOfPeers() const;
    //! Return the difficulty of the block at the chain tip.
    double getDifficulty() const;
    //! Return estimated network staking weight from the average of recent blocks.
    double getNetWeight() const;
    //! Return warnings to be displayed in status bar
    QString getStatusBarWarnings() const;
    //! Get miner and staking status warnings
    QString getMinerWarnings() const;

    //! Re-emit the staking state and coin weight of the pushed copy to the
    //! overview (used when a GUI-side change, e.g. privacy mode, must refresh the
    //! staking fields).
    void refreshMinerStatus();

    //! Stops the poll of the traffic totals for good. For a front end that stays
    //! open for a message after the core has stopped: the poll calls the core
    //! from a timer's slot, and the exception of a lost connection would there
    //! have to cross Qt's event delivery, which not every platform allows.
    //! Nothing starts it again, since such a front end only waits to quit.
    void stopPolling();

    QString formatFullVersion() const;
    QString clientName() const;
    QString formatClientStartupTime() const;

    QString formatBoostVersion() const;

    //! Value snapshot of the scraper convergence status (no locks cross this
    //! call; the node side takes the scraper cache lock internally).
    interfaces::ScraperConvergenceSnapshot getScraperConvergenceSnapshot() const;
private:
    interfaces::Node& m_node;
    OptionsModel *optionsModel;
    PeerTableModel *peerTableModel;
    BanTableModel *banTableModel;

    //! The core's pushed state; owned by this, GUI thread only.
    GuiStateCache* m_gui_state_cache;

    //! The snapshot the signals of the previous push were emitted for.
    interfaces::GuiStateSnapshot m_last_pushed;
    bool m_has_last_pushed{false};

    QTimer *pollTimer;

    //! Notification registrations held so they are disconnected on
    //! destruction. Each callback captures `this`; leaving them connected
    //! risked a core signal invoking a slot on a destroyed ClientModel during
    //! shutdown. interfaces::Handler disconnects on destruction.
    std::vector<std::unique_ptr<interfaces::Handler>> m_handlers;

    //! Guards those callbacks against the destruction race that disconnecting
    //! alone does not close -- neither backing implementation waits for a
    //! callback already executing on a core thread. See qt/notificationlifetime.h.
    NotificationLifetime m_notify_lifetime;

    //! Emit minerStatusChanged from the pushed copy.
    void emitMinerStatus();

    void subscribeToCoreSignals();
    void unsubscribeFromCoreSignals();
signals:
    void numConnectionsChanged(int count);
    void numBlocksChanged(int count, int countOfPeers);
    void difficultyChanged(double difficulty);
    void bytesChanged(quint64 totalBytesIn, quint64 totalBytesOut);
    void minerStatusChanged(bool staking, double netWeight, double coinWeight, double etts_seconds);
    void updateScraperLog(QString message);
    void updateScraperStatus(int ScraperEventtype, int status);

    //! The PSGT pool (#2910) changed. change_type is a ui_interface ChangeType
    //! (CT_NEW / CT_UPDATED / CT_DELETED) narrowed to quint8 for the queued
    //! connection; the affected revision hash is carried for reference. reason is
    //! a PSGTRemovalReason code (as int) on a removal (CT_DELETED) and -1 for
    //! CT_NEW / CT_UPDATED -- consumers must read it only on CT_DELETED.
    void psgtPoolChanged(QString revision_hash, quint8 change_type, int reason);

    //! Asynchronous error notification
    void error(const QString &title, const QString &message, bool modal);

public slots:
    void updateFromGuiState();
    void updateTimer();
    void updateBanlist();
    void updateNumConnections(int numConnections);
    void updateAlert(const QString &hash, int status);
    void updateScraper(int scraperEventtype, int status, const QString message);
    void updatePSGTPool(const QString &revision_hash, int status, int reason);
};

#endif // BITCOIN_QT_CLIENTMODEL_H
