#ifndef BITCOIN_QT_BITCOINGUI_H
#define BITCOIN_QT_BITCOINGUI_H

#include <QMainWindow>
#include <QSystemTrayIcon>
#include <QMenu>
#include <stdint.h>
#include <functional>
#include <memory>
#include <vector>
#include "guiconstants.h"
#include "guiipcinfo.h"
#include "psgttoastdamp.h"
#include "interfaces/wallet.h" // CapabilityKind for unlockWalletForOperation
#include "interfaces/wallet_tx_channel.h" // GRC::WalletEvent for processDrainedTransactions

#ifdef Q_OS_MACOS
#include <qt/macos_appnap.h>

class MacDockShutdownHandler;
#endif

class TransactionTableModel;
class ClientModel;
class WalletModel;
class ResearcherModel;
class MRCModel;
class SideStakeTableModel;
class VotingModel;
class PollTableModel;
class TransactionView;
class OverviewPage;
class FavoritesPage;
class ReceiveCoinsPage;
class SendCoinsDialog;
class VotingPage;
class PSGTPoolPage;
class SignVerifyMessageDialog;
class MultisignPSGTDialog;
class Notificator;

namespace interfaces {
class Node;
class PSGTPoolContext;
} // namespace interfaces
class RPCConsole;
class DiagnosticsDialog;
class ClickLabel;
class SyncOverlay;
class UpdateDialog;

QT_BEGIN_NAMESPACE
class QFrame;
class QLabel;
class QLineEdit;
class QTableView;
class QAbstractItemModel;
class QModelIndex;
class QStackedWidget;
class QTimer;
class QUrl;
class QMessageBox;
QT_END_NAMESPACE

/**
  Bitcoin GUI main class. This class represents the main window of the Bitcoin UI. It communicates with both the client and
  wallet models to give the user an up-to-date view of the current core state.
*/
class BitcoinGUI : public QMainWindow
{
    Q_OBJECT
public:
    explicit BitcoinGUI(QWidget* parent = nullptr);

    ~BitcoinGUI();

    /** Set the client model.
        The client model represents the part of the core that communicates with the P2P network, and is wallet-agnostic.
    */
    void setClientModel(ClientModel *clientModel);
    /** Set the wallet model.
        The wallet model represents a bitcoin wallet, and offers access to the list of transactions, address book and sending
        functionality.
    */
    void setWalletModel(WalletModel *walletModel);

    //! Show a dismissible banner warning that the GUI and daemon were built from
    //! different commits (the multiprocess mixed-build soft-warning). Safe to call
    //! before the window is shown; a no-op if the banner widgets are absent.
    void showBuildMismatchWarning(const QString& gui_commit, const QString& node_commit);

    //! Provide the IPC connection facts for the About dialog's multiprocess
    //! section (populated in main() from the connect handshake; inert in the
    //! monolith build, where ipc_info.active is false).
    void setIpcConnectionInfo(const GuiIpcInfo& info);

    /** Provide the PSGT pool interface (Phase 1d-v) to the PSGT pool page and the
        multisign dialog. Set before setWalletModel(), which builds the page's
        interface-backed table model. */
    void setPSGTPoolContext(interfaces::PSGTPoolContext *context);

    /** Set the researcher model.
        The researcher model provides the BOINC context for the research reward system.
    */
    void setResearcherModel(ResearcherModel *researcherModel);

    /** Set the MRC model.
        The MRC model provides the model for MRC payment requests.
    */
    void setMRCModel(MRCModel *mrcModel);

    /** Set the voting model.
        The voting model facilitates presentation of and interaction with network polls and votes.
    */
    void setVotingModel(VotingModel *votingModel);

    /**
     * @brief Queries the state of privacy mode (mask values on overview screen).
     * @return boolean of the mask values state
     */
    bool isPrivacyModeActivated() const;

    /**
     * @brief Builds the tooltip for the staking icon in the status bar.
     * @param staking Whether the miner is currently staking.
     * @param net_weight The network weight.
     * @param coin_weight The wallet's coin weight. When it is zero and the miner
     * is not staking, the tooltip reports that staking is not possible.
     * @param etts_seconds Estimated time to stake in seconds, as
     * GetEstimatedStakingFrequency reads it.
     * @param masked Whether mask values (privacy mode) is on. When it is, the
     * coin weight and the staking frequency are shown as "#.##".
     * @param warnings The miner warnings to show when not staking.
     * @return The tooltip text.
     */
    static QString StakingToolTip(bool staking,
                                  double net_weight,
                                  double coin_weight,
                                  unsigned int etts_seconds,
                                  bool masked,
                                  const QString& warnings);

    /**
     * Whether Settings offers "Autounlock for staking": only in the split
     * (-multiprocess) build, and only when the core's store, as \p status reads
     * it, says this platform has one. \p status is called only in the split
     * build: a monolithic GUI does not ask the core at all, and its in-process
     * store, which on Windows is supported, does not count.
     */
    static bool AutoUnlockActionVisible(bool multiprocess, const std::function<AutoUnlockStoreStatus()>& status);

    /**
     * Begin an explicit application shutdown: the menu Exit / Ctrl-Q / tray
     * Exit, a snapshot or reset-blockchain restart, the post-encryption
     * restart, or a core-initiated QueueShutdown. Sets a flag so closeEvent()
     * lets the close through instead of honoring "minimize on close", then calls
     * QApplication::quit() -- which still runs the normal closeAllWindows() /
     * closeEvent() / aboutToQuit() shutdown sequence, unlike a blunt exit().
     *
     * On Qt6 quit() routes through closeAllWindows(); our closeEvent()'s
     * minimize-on-close handling would otherwise ignore that close and veto the
     * quit, so an explicit Exit only minimized the window. See issue #2995.
     *
     * Made at once, also while a QuitHold exists: a termination signal
     * (logout, system shutdown, the service manager) asks for it here.
     */
    static void requestQuit();

    //! requestQuit() for a quit the core's going asks for: the core stopped
    //! (QueueShutdown), or the connection to it was lost. While a QuitHold
    //! exists it waits, and is made when the last one goes.
    static void requestQuitForCoreStop();

    //! The quit for the end of the user's session (Windows WM_QUERYENDSESSION).
    //! In the monolith (\p multiprocess false) the node runs in this process: it
    //! is shut down, and its shutdown quits the GUI (QueueShutdown). In the split
    //! build the core is another process: the GUI posts requestQuit(), which a
    //! QuitHold does not hold, and \p node, the GUI's local one, is left alone.
    static void requestQuitForSessionEnd(interfaces::Node& node, bool multiprocess);

    //! While one exists, requestQuitForCoreStop() does not quit: the quit is
    //! made when the last one goes. For a message the user must be able to read
    //! to its end although the core may stop meanwhile: the one after an
    //! encryption in the split build. Every other quit is made at once. GUI
    //! thread only.
    class QuitHold
    {
    public:
        QuitHold();
        ~QuitHold();

        QuitHold(const QuitHold&) = delete;
        QuitHold& operator=(const QuitHold&) = delete;
    };

protected:
    void changeEvent(QEvent *e);
    void closeEvent(QCloseEvent *event);
    void showEvent(QShowEvent *event);
    void dragEnterEvent(QDragEnterEvent *event);
    void dropEvent(QDropEvent *event);

private:
    ClientModel *clientModel;
    WalletModel *walletModel;
    interfaces::PSGTPoolContext *m_psgt_pool_context = nullptr;
    //! Keeps one pending multisig spend from toasting once per co-signer's
    //! revision while this wallet's own signature is still outstanding.
    PSGTToastDamp m_psgt_toast_damp;

    //! The pool as the damp needs to see it: revision -> unsigned transaction.
    std::vector<PSGTToastDamp::Entry> currentPSGTPoolEntries() const;
    ResearcherModel *researcherModel;
    MRCModel *m_mrc_model;
    //! The side-stake table the Label column reads, cached at attach: the
    //! normal shutdown path clears clientModel before the setWalletModel
    //! (nullptr) teardown, so its owning OptionsModel is unreachable from
    //! there except through this pointer.
    SideStakeTableModel *m_sidestake_table_model = nullptr;
    VotingModel *votingModel;

    //! Once-a-minute refresh of the beacon icon's age/expiry tooltip. Created on
    //! the first setResearcherModel() with a model and stopped again when the
    //! model is detached -- it is parented to this window, so it would otherwise
    //! outlive the model it reads. Owned by Qt (parent = this).
    QTimer *m_beacon_status_update_timer = nullptr;

    QStackedWidget *centralWidget;

    //! Dismissible warning banner shown above the page stack (multiprocess
    //! mixed-build warning). Hidden until showBuildMismatchWarning().
    QFrame *m_build_warning_banner = nullptr;
    QLabel *m_build_warning_label = nullptr;

    //! IPC connection facts shown in the About dialog's multiprocess section
    //! (setIpcConnectionInfo()). Inactive/empty in the monolith build.
    GuiIpcInfo m_ipc_info;

    OverviewPage *overviewPage;
    FavoritesPage *addressBookPage;
    ReceiveCoinsPage *receiveCoinsPage;
    SendCoinsDialog *sendCoinsPage;
    TransactionView *transactionView;
    VotingPage *votingPage;
    PSGTPoolPage *psgtPoolPage;
    SignVerifyMessageDialog *signVerifyMessageDialog;
    MultisignPSGTDialog *multisignDialog;
    std::unique_ptr<UpdateDialog> updateMessageDialog;

    SyncOverlay *m_sync_overlay;
    bool m_in_sync;

    //! Set by requestQuit() so closeEvent() accepts the close on an explicit
    //! shutdown instead of minimizing; closeEvent() clears it as it reads it.
    //! Static so the core-initiated QueueShutdown and the post-encryption
    //! restart can set it without a BitcoinGUI instance. Only ever touched on
    //! the GUI thread (QueueShutdown marshals through a queued connection), so a
    //! plain bool is sufficient. See requestQuit() / issue #2995.
    static bool m_quit_requested;

    //! The QuitHolds that exist, and whether requestQuitForCoreStop() was
    //! called while one did. GUI thread only, as m_quit_requested.
    static int m_quit_holds;
    static bool m_quit_deferred;

    QLabel *statusbarAlertsLabel;
    QLabel *labelEncryptionIcon;
    QLabel *labelStakingIcon;
    ClickLabel *labelConnectionsIcon;
    QLabel *labelBlocksIcon;
    QLabel *labelScraperIcon;
    ClickLabel *labelBeaconIcon;

    // Windows and Linux: collapse the main application's menu bar into a menu
    // button. On macOS, we'll continue to use the system's separate menu bar.
#ifdef Q_OS_MACOS
    QMenuBar *appMenuBar;
#else
    QMenu *appMenuBar;
#endif
    QAction *overviewAction;
    QAction *historyAction;
    QAction *quitAction;
    QAction *sendCoinsAction;
    QAction *addressBookAction;
    QAction *signMessageAction;
    QAction *multisignAction;
    QAction *psgtPoolAction;
    QAction *bxAction;
    QAction *websiteAction;
    QAction *boincAction;
    QAction *chatAction;
    QAction *exchangeAction;
    QAction *votingAction;
    QAction *diagnosticsAction;
    QAction *verifyMessageAction;
    QAction *aboutAction;
    QAction *receiveCoinsAction;
    QAction *researcherAction;
    QAction *optionsAction;
    QAction *openConfigAction;
    QAction *toggleHideAction;
    QAction *exportAction;
    QAction *encryptWalletAction;
    QAction *backupWalletAction;
    QAction *changePassphraseAction;
    //! Settings -> "Autounlock for staking". Hidden unless AutoUnlockActionVisible().
    QAction* m_autounlock_action{nullptr};
    QAction *unlockWalletAction;
    QAction *lockWalletAction;
    QAction *openRPCConsoleAction;
    QAction *resetblockchainAction;
    QAction *m_mask_values_action;
    QAction *openWikiAction;
    QAction *openFaqAction;
    QAction *openGuidesAction;

    QSystemTrayIcon *trayIcon;
    QMenu *trayIconMenu;
    Notificator *notificator;
    RPCConsole *rpcConsole;
    DiagnosticsDialog *diagnosticsDialog;

    QMovie *syncIconMovie;

#ifdef Q_OS_MACOS
    CAppNapInhibitor* m_app_nap_inhibitor = nullptr;
    MacDockShutdownHandler* m_dock_shutdown_handler = nullptr;
#endif
    // name extension to change icons according to stylesheet
    QString sSheet;

    // The image each of these status icons shows, as its resource name without
    // the stylesheet extension, so that a theme change can redraw it.
    QString m_connections_icon;
    QString m_staking_icon;
    QString m_scraper_icon;

    /** Show \p icon, in the current theme, in \p label, and keep its name in \p shown. */
    void setStatusIcon(QLabel* label, QString& shown, const QString& icon);
    /** Redraw \p label with \p shown in the current theme, if it shows an image yet. */
    void redrawStatusIcon(QLabel* label, const QString& shown);

    /** Create the main UI actions. */
    void createActions();
    /** Create the menu bar and sub-menus. */
    void createMenuBar();
    /** Create the toolbars */
    void createToolBars();
    /** Create system tray (notification) icon */
    void createTrayIcon();
    /** Create system tray menu (or setup the dock menu) */
    void createTrayIconMenu();
    /** Set Icons */
    void setIcons();
    /** Re-check the toolbar action that matches the currently displayed page. */
    void recheckCurrentTabAction();

    /** Format the staking frequency for an estimated time to stake in seconds. */
    static QString GetEstimatedStakingFrequency(unsigned int nEstimateTime);


public slots:
    /** Set number of connections shown in the UI */
    void setNumConnections(int count);
    /** Set number of blocks shown in the UI */
    void setNumBlocks(int count, int nTotalBlocks);
    /** Set the difficulty of the block at the chain tip. */
    void setDifficulty(double difficulty);
    /** Set staking related information. */
    void setMinerStatus(bool staking, double net_weight, double coin_weight, double etts_days);
    /** Set the encryption status as shown in the UI.
       @param[in] status            current encryption status
       @see WalletModel::EncryptionStatus
    */
    void setEncryptionStatus(int status);

    /** Notify the user if there is an update available */
    void update(const QString& title, const QString& version, const int& upgrade_type, const QString& message);

    /** Notify the user of an error in the network or transaction handling code. */
    void error(const QString &title, const QString &message, bool modal);

    void handleURI(QString strURI);
    void setOptionsStyleSheet(QString qssFileName);

private slots:
    /** Switch to overview (home) page */
    void gotoOverviewPage();
    /** Switch to history (transactions) page */
    void gotoHistoryPage();
    /** Switch to address book page */
    void gotoAddressBookPage();
    /** Switch to receive coins page */
    void gotoReceiveCoinsPage();
    /** Switch to send coins page */
    void gotoSendCoinsPage();
    /** Switch to voting page */
    void gotoVotingPage();
    /** Show Sign/Verify Message dialog and switch to sign message tab */
    void gotoSignMessageTab(QString addr = "");
    /** Show Sign/Verify Message dialog and switch to verify message tab */
    void gotoVerifyMessageTab(QString addr = "");
    /** Show the Multisign (PSGT) dialog */
    void gotoMultisignDialog();
    /** Switch to the PSGT pool page (#2910) */
    void gotoPSGTPoolPage();
    /** Toast when a pooled PSGT relevant to this wallet needs a signature */
    void handlePSGTPoolChanged(QString revision_hash, quint8 change_type, int reason);
    /** Show configuration dialog */
    void optionsClicked();
    /** Switch the active light/dark theme */
    void themeToggled();
    /** Show researcher/beacon configuration dialog */
    void researcherClicked();
    /** Show about dialog */
    void aboutClicked();
    /** Open config file */
    void openConfigClicked();

    void bxClicked();
    void websiteClicked();
    void exchangeClicked();
    void boincClicked();
    void boincStatsClicked();
    void chatClicked();
    void diagnosticsClicked();
    void peersClicked();
    void resetblockchainClicked();
    void setPrivacy();
    void openWikiClicked();
    void openFaqClicked();
    void openGuidesClicked();
    bool tryQuit();

#ifndef Q_OS_MACOS
    /** Handle tray icon clicked */
    void trayIconActivated(QSystemTrayIcon::ActivationReason reason);
#endif
    /** Show incoming transaction notification for new transactions.

        The new items are those between start and end inclusive, under the given parent item.
    */
    //! Balloon-notify new wallet transactions from a drained wallet-event batch
    //! (the VIEW_FULL RowsInserted records), replacing the old full-replica
    //! TransactionTableModel::rowsInserted path.
    void processDrainedTransactions(const std::vector<GRC::WalletEvent>& events);
    /** Encrypt the wallet */
    void encryptWallet();
    /** Backup the wallet */
    void backupWallet();
    /** Change encrypted wallet passphrase */
    void changePassphrase();
    /** Set up autounlock for staking, store the passphrase again, or turn it off. */
    void autoUnlock();
    /** The Unlock BUTTON: a directive, offering the staking-only choice. */
    void unlockWallet();

    /** An operation of \p kind needs the wallet's keys: ask for the
     *  passphrase and begin a capability for it. */
    void unlockWalletForOperation(CapabilityKind kind);

    void lockWallet();

    /** Show window if hidden, unminimize when minimized, rise when obscured or show if hidden and fToggleHidden is true */
    void showNormalIfMinimized(bool fToggleHidden = false);

    void updateStakingIcon(bool staking, double net_weight, double coin_weight, double etts_days);
    void updateScraperIcon(int scraperEventtype, int status);
    void updateBeaconIcon();

    void updateCurrentPollTitle();
    void handleNewPoll();
    void extracted(QStringList& expiring_polls, QString& notification);
    void handleExpiredPoll();
};

//!
//! \brief Sets up and toggles hover states for the main toolbar icons.
//!
//! Qt stylesheets do not provide a way to manage QToolButton resting, active
//! and hover states for the button icons in a way that scales for a high-DPI
//! desktop. This class provides an event filter implementation that switches
//! the tool button icons in response to hover events.
//!
class ToolbarButtonIconFilter : public QObject
{
    Q_OBJECT

public:
    explicit ToolbarButtonIconFilter(QObject* parent, QIcon resting_icon, QIcon hover_icon);
    virtual ~ToolbarButtonIconFilter() { }

    static void apply(
        QObject* parent,
        QAction* tool_action,
        QWidget* tool_button,
        const int icon_size,
        const QString& base_icon_path);

    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QIcon m_resting_icon;
    QIcon m_hover_icon;
}; // ToolbarButtonIconFilter

#endif // BITCOIN_QT_BITCOINGUI_H
