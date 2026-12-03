/*
 * Qt5 bitcoin GUI.
 *
 * W.J. van der Laan 2011-2012
 * The Bitcoin Developers 2011-2012
 */


#include <QProcess>
#include "qt/guilog.h"
#include <QInputDialog>

#include "qt/decoration.h"
#include "bitcoingui.h"
#include "transactiontablemodel.h"

#include "diagnosticsdialog.h"
#include "receivecoinspage.h"
#include "sendcoinsdialog.h"
#include "favoritespage.h"
#include "signverifymessagedialog.h"
#include "multisigndialog.h"
#include "optionsdialog.h"
#include "aboutdialog.h"
#include "voting/polltab.h"
#include "voting/votingpage.h"
#include "psgtpoolpage.h"
#include "mrcpage.h"

#include "interfaces/psgt.h"
#include "clientmodel.h"
#include "walletmodel.h"
#include "researcher/researchermodel.h"
#include "editaddressdialog.h"
#include "optionsmodel.h"
#include "transactiondescdialog.h"
#include "addresstablemodel.h"
#include "transactionview.h"
#include "overviewpage.h"
#include "bitcoinunits.h"
#include "guiconstants.h"
#include "askpassphrasedialog.h"
#include "notificator.h"
#include "guiutil.h"
#include "rpcconsole.h"
#include "init.h"
#include "clicklabel.h"
#include "upgradeqt.h"
#include "voting/votingmodel.h"
#include "voting/polltablemodel.h"
#include "syncoverlay.h"
#include "updatedialog.h"

#ifdef Q_OS_MACOS
#include "macdockiconhandler.h"
#include "macos_appearance.h"
#endif

#include <QApplication>
#include <QGuiApplication>
#include <QFontDatabase>
#include <QMainWindow>
#include <QMenuBar>
#include <QMenu>
#include <QIcon>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QToolBar>
#include <QToolButton>
#include <QStatusBar>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QLocale>
#include <QMessageBox>
#include <QMimeData>
#include <QStackedWidget>
#include <QDateTime>
#include <QFileDialog>
#include <QStandardPaths>
#include <QTimer>
#include <QDragEnterEvent>
#include <QDesktopServices> // for opening URLs
#include <QUrl>
#include <QStyle>
#include <QSettings>
#include <QAction>
#include <QActionGroup>
#include <QScreen>

#include <boost/lexical_cast.hpp>

#include <boost/algorithm/string/join.hpp>
#include "util.h"
#include "interfaces/file_transfer.h"
#include "interfaces/node.h"
#include "qt/filetransferdialog.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

BitcoinGUI::BitcoinGUI(QWidget* parent)
        : QMainWindow(parent)
        , clientModel(nullptr)
        , walletModel(nullptr)
        , votingModel(nullptr)
        , m_sync_overlay(nullptr)
        , m_in_sync(false)
        , encryptWalletAction(nullptr)
        , changePassphraseAction(nullptr)
        , unlockWalletAction(nullptr)
        , lockWalletAction(nullptr)
        , trayIcon(nullptr)
        , notificator(nullptr)
        , rpcConsole(nullptr)
{
    QSettings settings;

    const QString window_geometry_key = GUIUtil::nodeSettingsKey("MainWindowGeometry");

    if (!restoreGeometry(settings.value(window_geometry_key).toByteArray())) {
        // Restore failed (perhaps missing setting), center the window
        setGeometry(QStyle::alignedRect(Qt::LeftToRight,Qt::AlignCenter,QGuiApplication::primaryScreen()->availableGeometry().size()
                                        * 0.4,QGuiApplication::primaryScreen()->availableGeometry()));
    }

    QFontDatabase::addApplicationFont(":/fonts/inter-bold");
    QFontDatabase::addApplicationFont(":/fonts/inter-medium");
    QFontDatabase::addApplicationFont(":/fonts/inter-regular");
    QFontDatabase::addApplicationFont(":/fonts/inconsolata-regular");

    // This slightly enlarges the application's base font size on Windows and
    // Linux. MacOS often uses a different reference DPI so the size used for
    // Windows and Linux causes the rendered text to appear smaller. For Mac,
    // we set an explicit application-wide font size to Qt's default value to
    // normalize text size on controls like toolbar buttons and tabs that can
    // render smaller with the Cocoa integration plugin:
    //
    QFont appFont = qApp->font();
#ifndef Q_OS_MACOS
    appFont.setPointSize(10);
#else
    appFont.setPointSize(13);
#endif
    qApp->setFont(appFont);

    // Qt paints some decorations directly and provides no stylesheet hooks to
    // customize appearance (for example: the rulers in a QWizardPage). We set
    // certain application palette colors to fully-transparent to render these
    // aspects invisible so that the painted features do not clash with visual
    // designs of the application's themes. Important display elements provide
    // the ability to customize appearances using stylesheets which override a
    // palette set for the application, so we do not risk concealing the vital
    // UI components, but consider removing the override to debug an obstinate
    // display issue. This code must run before loading a stylesheet:
    //
    QPalette pal(qApp->palette());
    pal.setColor(QPalette::Base, QColor(0, 0, 0, 0));
    pal.setColor(QPalette::Mid, pal.color(QPalette::Base));
    // Set links to a lighter shade of blue for readability in the dark theme:
    pal.setColor(QPalette::Link, QColor(73, 144, 226));
    pal.setColor(QPalette::LinkVisited, QColor(73, 144, 226));
    qApp->setPalette(pal);

    setWindowTitle(tr("Gridcoin") + " " + tr("Wallet"));

#ifndef Q_OS_MACOS
    qApp->setWindowIcon(QPixmap(":/images/gridcoin"));
    setWindowIcon(QPixmap(":/images/gridcoin"));
#else
    // No setUnifiedTitleAndToolBarOnMac(true): in Qt 6 it makes the window background translucent, so the
    // stylesheet's window color gives way to the system appearance's. The toolbar is on the left anyway.
    QApplication::setAttribute(Qt::AA_DontShowIconsInMenus);
#endif

#ifdef Q_OS_MACOS
    m_app_nap_inhibitor = new CAppNapInhibitor;
    m_app_nap_inhibitor->disableAppNap();

    m_dock_shutdown_handler = new MacDockShutdownHandler();
#endif

    // Accept D&D of URIs
    setAcceptDrops(true);

    // Create actions for the toolbar, menu bar and tray/dock icon
    createActions();

    // Create application menu bar
    createMenuBar();

    // Create the toolbars
    createToolBars();

    // Create the tray icon (or setup the dock icon)
    createTrayIcon();

    // Create tabs
    overviewPage = new OverviewPage();
    sendCoinsPage = new SendCoinsDialog(this);
    receiveCoinsPage = new ReceiveCoinsPage(this);
    mrcPage = new MRCPage(this);
    transactionView = new TransactionView(this);
    addressBookPage = new FavoritesPage(this);
    votingPage = new VotingPage(this);
    psgtPoolPage = new PSGTPoolPage(this);

    signVerifyMessageDialog = new SignVerifyMessageDialog(this);
    multisignDialog = new MultisignPSGTDialog(this);
    psgtPoolPage->setMultisignDialog(multisignDialog);

    centralWidget = new QStackedWidget(this);
    centralWidget->addWidget(overviewPage);
    centralWidget->addWidget(sendCoinsPage);
    centralWidget->addWidget(receiveCoinsPage);
    centralWidget->addWidget(mrcPage);
    centralWidget->addWidget(transactionView);
    centralWidget->addWidget(addressBookPage);
    centralWidget->addWidget(votingPage);
    centralWidget->addWidget(psgtPoolPage);

    // Dismissible warning banner above the page stack (multiprocess mixed-build
    // warning; hidden until showBuildMismatchWarning()). Wrap the stack + banner
    // in a container so the banner reflows the pages rather than overlaying them.
    m_build_warning_banner = new QFrame(this);
    m_build_warning_banner->setObjectName("buildWarningBanner");
    m_build_warning_banner->setStyleSheet(
        "#buildWarningBanner { background-color: #8a6d3b; }"
        "#buildWarningBanner QLabel { color: white; }");
    m_build_warning_banner->setVisible(false);
    QHBoxLayout *bannerLayout = new QHBoxLayout(m_build_warning_banner);
    bannerLayout->setContentsMargins(8, 4, 8, 4);
    m_build_warning_label = new QLabel(m_build_warning_banner);
    m_build_warning_label->setWordWrap(true);
    QToolButton *bannerDismiss = new QToolButton(m_build_warning_banner);
    bannerDismiss->setText(tr("Dismiss"));
    connect(bannerDismiss, &QToolButton::clicked, m_build_warning_banner, &QWidget::hide);
    bannerLayout->addWidget(m_build_warning_label, 1);
    bannerLayout->addWidget(bannerDismiss, 0);

    QWidget *centralContainer = new QWidget(this);
    QVBoxLayout *centralContainerLayout = new QVBoxLayout(centralContainer);
    centralContainerLayout->setContentsMargins(0, 0, 0, 0);
    centralContainerLayout->setSpacing(0);
    centralContainerLayout->addWidget(m_build_warning_banner);
    centralContainerLayout->addWidget(centralWidget);
    setCentralWidget(centralContainer);

    // Create sync overlay — sits on top of the central widget and blocks
    // interaction until the wallet is in sync (or the user dismisses it).
    m_sync_overlay = new SyncOverlay(centralWidget);
    m_sync_overlay->setVisible(true);

    // Create status bar
    statusBar();

    // Disable size grip because it looks ugly and nobody needs it
    statusBar()->setSizeGripEnabled(false);

    // Clicking on a transaction on the overview page simply sends you to transaction history page
    connect(overviewPage, &OverviewPage::transactionClicked, this, &BitcoinGUI::gotoHistoryPage);
    connect(overviewPage, &OverviewPage::transactionClicked, transactionView, &TransactionView::focusTransaction);
    // MRC history rows jump to their transaction the same way.
    connect(mrcPage, &MRCPage::transactionClicked, this, &BitcoinGUI::gotoHistoryPage);
    connect(mrcPage, &MRCPage::transactionClicked, transactionView, &TransactionView::focusTransaction);

    // Clicking on the current poll label on the overview page simply sends you to the voting page
    connect(overviewPage, &OverviewPage::pollLabelClicked, this, &BitcoinGUI::gotoVotingPage);

    // Double-clicking on a transaction on the transaction history page shows details
    connect(transactionView, &TransactionView::doubleClicked, transactionView, &TransactionView::showDetails);

    rpcConsole = new RPCConsole(this);
    connect(openRPCConsoleAction, &QAction::triggered, rpcConsole, &QWidget::show);

    diagnosticsDialog = new DiagnosticsDialog(this);

    // Clicking on "Verify Message" in the address book sends you to the verify message tab
    connect(addressBookPage, &FavoritesPage::verifyMessage, this, &BitcoinGUI::gotoVerifyMessageTab);
    // Clicking on "Sign Message" in the receive coins page sends you to the sign message tab
    connect(receiveCoinsPage, &ReceiveCoinsPage::signMessage, this, &BitcoinGUI::gotoSignMessageTab);

    connect(openConfigAction, &QAction::triggered, this, &BitcoinGUI::openConfigClicked);

    gotoOverviewPage();
}

BitcoinGUI::~BitcoinGUI()
{
    QSettings settings;

    const QString window_geometry_key = GUIUtil::nodeSettingsKey("MainWindowGeometry");

    settings.setValue(window_geometry_key, saveGeometry());
    if(trayIcon) // Hide tray icon, as deleting will let it linger until quit (on Ubuntu)
        trayIcon->hide();
#ifdef Q_OS_MACOS
    delete m_app_nap_inhibitor;
    delete m_dock_shutdown_handler;
    delete appMenuBar;
#endif
}

void BitcoinGUI::setOptionsStyleSheet(QString qssFileName)
{
    // Applying a stylesheet can be rather expensive on a wallet with many
    // transactions. Avoid reloading styles if the theme didn't change:
    if (qssFileName == sSheet) {
        return;
    }

    // setting the style sheets for the app
    QFile qss(":/stylesheets/"+qssFileName);
    if (qss.open(QIODevice::ReadOnly)){
        QTextStream qssStream(&qss);
        QString sMainWindowHTML = qssStream.readAll();
        qss.close();

#ifdef Q_OS_MACOS
        // Draw the title bars and other native window parts in the theme's appearance, not the system's:
        SetMacAppearance(qssFileName == "dark");
#endif
        qApp->setStyleSheet(sMainWindowHTML);
#ifdef Q_OS_MACOS
        // The first stylesheet installs a new application style, which reloads Qt's per-class fonts from the
        // platform theme: 11 pt toolbar buttons and table headers on macOS. Each later theme change repolishes
        // with them and shrinks that text. Set the application font again to drop them, as the constructor does.
        qApp->setFont(qApp->font());
#endif
    }

    sSheet=qssFileName;
    setIcons();

    // reset encryption status to apply icon color changes
    if (walletModel) {
        setEncryptionStatus(walletModel->getEncryptionStatus());
    }

    // Reapply the appropriate beacon icon color scheme:
    if (researcherModel) {
        researcherModel->setTheme(sSheet);
    }

    // The connection, staking and scraper icons otherwise change their image
    // only in their own updates, which can be minutes away. (The sync icons are
    // the same in both themes.)
    redrawStatusIcon(labelConnectionsIcon, m_connections_icon);
    redrawStatusIcon(labelStakingIcon, m_staking_icon);
    redrawStatusIcon(labelScraperIcon, m_scraper_icon);
}

void BitcoinGUI::setStatusIcon(QLabel* label, QString& shown, const QString& icon)
{
    shown = icon;
    redrawStatusIcon(label, shown);
}

void BitcoinGUI::redrawStatusIcon(QLabel* label, const QString& shown)
{
    if (!shown.isEmpty()) {
        label->setPixmap(GRC::ScaleStatusIcon(this, shown + "_" + sSheet));
    }
}


void BitcoinGUI::createActions()
{
    QActionGroup *tabGroup = new QActionGroup(this);

    overviewAction = new QAction(tr("&Overview"), tabGroup);
    overviewAction->setToolTip(tr("Show general overview of wallet"));
    overviewAction->setCheckable(true);
    overviewAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_1));

    sendCoinsAction = new QAction(tr("&Send"), tabGroup);
    sendCoinsAction->setToolTip(tr("Send coins to a Gridcoin address"));
    sendCoinsAction->setCheckable(true);
    sendCoinsAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_2));

    receiveCoinsAction = new QAction(tr("&Receive"), tabGroup);
    receiveCoinsAction->setToolTip(tr("Show the list of addresses for receiving payments"));
    receiveCoinsAction->setCheckable(true);
    receiveCoinsAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_3));

    // The MRC tab. No tooltip: only the nav word is approved copy (the dialog
    // already carries the descriptive strings).
    mrcAction = new QAction(tr("&MRC"), tabGroup);
    mrcAction->setCheckable(true);

    historyAction = new QAction(tr("&History"), tabGroup);
    historyAction->setToolTip(tr("Browse transaction history"));
    historyAction->setCheckable(true);
    historyAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_4));

    addressBookAction = new QAction(tr("&Favorites"), tabGroup);
    addressBookAction->setToolTip(tr("Edit the list of stored addresses and labels"));
    addressBookAction->setCheckable(true);
    addressBookAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_5));

    votingAction = new QAction(tr("&Voting"), tabGroup);
    votingAction->setToolTip(tr("Voting"));
    votingAction->setCheckable(true);
    votingAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_6));

    bxAction = new QAction(tr("&Block Explorer"), this);
    bxAction->setStatusTip(tr("Block Explorer"));
    bxAction->setMenuRole(QAction::TextHeuristicRole);

    exchangeAction = new QAction(tr("&Exchange"), this);
    exchangeAction->setStatusTip(tr("Web Site"));
    exchangeAction->setMenuRole(QAction::TextHeuristicRole);

    websiteAction = new QAction(tr("&Web Site"), this);
    websiteAction->setStatusTip(tr("Web Site"));
    websiteAction->setMenuRole(QAction::TextHeuristicRole);

    chatAction = new QAction(tr("&GRC Chat Room"), this);
    chatAction->setStatusTip(tr("GRC Chatroom"));
    chatAction->setMenuRole(QAction::TextHeuristicRole);

    boincAction = new QAction(tr("&BOINC"), this);
    boincAction->setStatusTip(tr("Gridcoin rewards distributed computing with BOINC"));
    boincAction->setMenuRole(QAction::TextHeuristicRole);

    openWikiAction = new QAction(tr("Gridcoin &Wiki"), this);
    openWikiAction->setStatusTip(tr("Open the Gridcoin Wiki"));
    openWikiAction->setMenuRole(QAction::TextHeuristicRole);

    openFaqAction = new QAction(tr("&FAQ"), this);
    openFaqAction->setStatusTip(tr("Open the Gridcoin FAQ"));
    openFaqAction->setMenuRole(QAction::TextHeuristicRole);

    openGuidesAction = new QAction(tr("&Guides"), this);
    openGuidesAction->setStatusTip(tr("Open the Gridcoin Guides"));
    openGuidesAction->setMenuRole(QAction::TextHeuristicRole);

    // Drive tab navigation from QAction::toggled (the checked-state transition)
    // rather than QAction::triggered. A screen reader activates these checkable
    // toolbar buttons through the accessibility "toggle" path, which flips the
    // checked state and emits toggled() but never triggered() -- so a
    // triggered-based connection left assistive-technology users able to move
    // the tab highlight but not actually change pages (issue #2604).
    // toggled() fires for mouse, keyboard shortcut and accessibility activation
    // alike; the checked-true filter ensures only the newly-selected tab (not
    // the one being unchecked by the exclusive QActionGroup) navigates.
    auto connectTabAction = [this](QAction* action, void (BitcoinGUI::*gotoPage)()) {
        connect(action, &QAction::toggled, this, [this, gotoPage](bool checked) {
            if (!checked) return;
            this->showNormalIfMinimized();
            (this->*gotoPage)();
        });
    };
    connectTabAction(overviewAction, &BitcoinGUI::gotoOverviewPage);
    connectTabAction(sendCoinsAction, &BitcoinGUI::gotoSendCoinsPage);
    connectTabAction(receiveCoinsAction, &BitcoinGUI::gotoReceiveCoinsPage);
    connectTabAction(mrcAction, &BitcoinGUI::gotoMRCPage);
    connectTabAction(historyAction, &BitcoinGUI::gotoHistoryPage);
    connectTabAction(addressBookAction, &BitcoinGUI::gotoAddressBookPage);
    connectTabAction(votingAction, &BitcoinGUI::gotoVotingPage);

    connect(websiteAction, &QAction::triggered, this, &BitcoinGUI::websiteClicked);
    connect(bxAction, &QAction::triggered, this, &BitcoinGUI::bxClicked);
    connect(exchangeAction, &QAction::triggered, this, &BitcoinGUI::exchangeClicked);
    connect(boincAction, &QAction::triggered, this, &BitcoinGUI::boincStatsClicked);
    connect(chatAction, &QAction::triggered, this, &BitcoinGUI::chatClicked);
    connect(openWikiAction, &QAction::triggered, this, &BitcoinGUI::openWikiClicked);
    connect(openFaqAction, &QAction::triggered, this, &BitcoinGUI::openFaqClicked);
    connect(openGuidesAction, &QAction::triggered, this, &BitcoinGUI::openGuidesClicked);

    quitAction = new QAction(tr("E&xit"), this);
    quitAction->setToolTip(tr("Quit application"));
    quitAction->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Q));
    quitAction->setMenuRole(QAction::QuitRole);

    aboutAction = new QAction(tr("&About Gridcoin"), this);
    aboutAction->setToolTip(tr("Show information about Gridcoin"));
    // No more than one action should be given this role to avoid overwriting actions
    // on platforms which move the actions based on the menu role (ex. macOS)
    aboutAction->setMenuRole(QAction::AboutRole);
    aboutAction->setEnabled(false);

    diagnosticsAction = new QAction(tr("&Diagnostics"), this);
    diagnosticsAction->setStatusTip(tr("Diagnostics"));
    diagnosticsAction->setMenuRole(QAction::TextHeuristicRole);
    diagnosticsAction->setEnabled(false);

    optionsAction = new QAction(tr("&Options..."), this);
    optionsAction->setToolTip(tr("Modify configuration options for Gridcoin"));
    // No more than one action should be given this role to avoid overwriting actions
    // on platforms which move the actions based on the menu role (ex. macOS)
    optionsAction->setMenuRole(QAction::PreferencesRole);
    optionsAction->setEnabled(false);
    openConfigAction = new QAction(tr("Open config &file..."), this);
    optionsAction->setToolTip(tr("Open the config file in your standard editor"));
    researcherAction = new QAction(tr("&Researcher Wizard..."), this);
    researcherAction->setToolTip(tr("Open BOINC and beacon settings for Gridcoin"));
    toggleHideAction = new QAction(tr("&Show / Hide"), this);
    encryptWalletAction = new QAction(tr("&Encrypt Wallet..."), this);
    encryptWalletAction->setToolTip(tr("Encrypt wallet"));
    encryptWalletAction->setCheckable(true);
    backupWalletAction = new QAction(tr("&Back Up Wallet and Settings..."), this);
    backupWalletAction->setToolTip(tr("Back up the wallet and its settings to another location"));
    changePassphraseAction = new QAction(tr("&Change Passphrase..."), this);
    changePassphraseAction->setToolTip(tr("Change the passphrase used for wallet encryption"));
    m_autounlock_action = new QAction(tr("&Autounlock for staking..."), this);
    m_autounlock_action->setToolTip(tr("Store the wallet passphrase so that the Gridcoin core unlocks the wallet "
                                       "for staking when it starts, or turn that off"));
    // Shown once the wallet model is set, if the core's store says the platform has one.
    m_autounlock_action->setVisible(false);
    unlockWalletAction = new QAction(tr("&Unlock Wallet..."), this);
    unlockWalletAction->setToolTip(tr("Unlock wallet"));
    lockWalletAction = new QAction(tr("&Lock Wallet"), this);
    lockWalletAction->setToolTip(tr("Lock wallet"));
    signMessageAction = new QAction(tr("Sign &message..."), this);
    verifyMessageAction = new QAction(tr("&Verify message..."), this);
    multisignAction = new QAction(tr("&Multisign (PSGT)..."), this);

    exportAction = new QAction(tr("&Export..."), this);
    exportAction->setToolTip(tr("Export the data in the current tab to a file"));
    openRPCConsoleAction = new QAction(tr("&Debug window"), this);
    openRPCConsoleAction->setToolTip(tr("Open debugging and diagnostic console"));
    // initially disable the debug window menu item
    openRPCConsoleAction->setEnabled(false);
    resetblockchainAction = new QAction(tr("&Reset blockchain data"), this);
    resetblockchainAction->setToolTip(tr("Remove blockchain data and start chain from zero"));

    m_mask_values_action = new QAction(tr("&Mask values"), this);
    m_mask_values_action->setShortcut(QKeySequence((Qt::CTRL | Qt::SHIFT) | Qt::Key_M));
    m_mask_values_action->setStatusTip(tr("Mask the values in the Overview screen"));
    m_mask_values_action->setCheckable(true);

    connect(quitAction, &QAction::triggered, this, &BitcoinGUI::tryQuit);
    connect(aboutAction, &QAction::triggered, this, &BitcoinGUI::aboutClicked);
    connect(optionsAction, &QAction::triggered, this, &BitcoinGUI::optionsClicked);
    connect(researcherAction, &QAction::triggered, this, &BitcoinGUI::researcherClicked);
    connect(toggleHideAction, &QAction::triggered, this, [this]{ this->showNormalIfMinimized(true); });
    connect(encryptWalletAction, &QAction::triggered, this, &BitcoinGUI::encryptWallet);
    connect(backupWalletAction, &QAction::triggered, this, &BitcoinGUI::backupWallet);
    connect(changePassphraseAction, &QAction::triggered, this, &BitcoinGUI::changePassphrase);
    connect(m_autounlock_action, &QAction::triggered, this, &BitcoinGUI::autoUnlock);
    connect(unlockWalletAction, &QAction::triggered, this, &BitcoinGUI::unlockWallet);
    connect(lockWalletAction, &QAction::triggered, this, &BitcoinGUI::lockWallet);
    connect(signMessageAction, &QAction::triggered, this, [this]{ this->gotoSignMessageTab(QString {}); });
    connect(verifyMessageAction, &QAction::triggered, this, [this]{ this->gotoVerifyMessageTab(QString {}); });
    connect(multisignAction, &QAction::triggered, this, &BitcoinGUI::gotoMultisignDialog);

    psgtPoolAction = new QAction(tr("PSGT &pool..."), this);
    psgtPoolAction->setStatusTip(tr("Multisig transactions awaiting signatures (PSGT pool)"));
    psgtPoolAction->setMenuRole(QAction::NoRole);
    connect(psgtPoolAction, &QAction::triggered, this, &BitcoinGUI::gotoPSGTPoolPage);
    connect(diagnosticsAction, &QAction::triggered, this, &BitcoinGUI::diagnosticsClicked);
    connect(resetblockchainAction, &QAction::triggered, this, &BitcoinGUI::resetblockchainClicked);
}

void BitcoinGUI::setIcons()
{
    const QToolBar* toolbar = findChild<QToolBar*>();
    const int toolbar_icon_size = GRC::ScalePx(this, 16);

    ToolbarButtonIconFilter::apply(
        this,
        overviewAction,
        toolbar->widgetForAction(overviewAction),
        toolbar_icon_size,
        ":/icons/overview_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        sendCoinsAction,
        toolbar->widgetForAction(sendCoinsAction),
        toolbar_icon_size,
        ":/icons/send_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        receiveCoinsAction,
        toolbar->widgetForAction(receiveCoinsAction),
        toolbar_icon_size,
        ":/icons/receive_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        historyAction,
        toolbar->widgetForAction(historyAction),
        toolbar_icon_size,
        ":/icons/history_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        addressBookAction,
        toolbar->widgetForAction(addressBookAction),
        toolbar_icon_size,
        ":/icons/address-book_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        votingAction,
        toolbar->widgetForAction(votingAction),
        toolbar_icon_size,
        ":/icons/voting_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        unlockWalletAction,
        toolbar->widgetForAction(unlockWalletAction),
        toolbar_icon_size,
        ":/icons/lock_open_" + sSheet);
    ToolbarButtonIconFilter::apply(
        this,
        lockWalletAction,
        toolbar->widgetForAction(lockWalletAction),
        toolbar_icon_size,
        ":/icons/lock_closed_" + sSheet);

    encryptWalletAction->setIcon(QPixmap(":/icons/lock_closed_"+sSheet));
    // The MRC nav reuses the claim-contract icon the transaction table gives
    // TransactionRecord::MRC rows (no new asset; no hover-filter variant to
    // author either, so it takes the plain icon path like the other actions).
    mrcAction->setIcon(QPixmap(":/icons/tx_contract_mrc"));
    bxAction->setIcon(QPixmap(":/icons/block"));
    exchangeAction->setIcon(QPixmap(":/icons/ex"));
    websiteAction->setIcon(QPixmap(":/icons/www"));
    chatAction->setIcon(QPixmap(":/icons/chat"));
    boincAction->setIcon(QPixmap(":/images/boinc"));
    quitAction->setIcon(QPixmap(":/icons/quit"));
    aboutAction->setIcon(QPixmap(":/images/gridcoin"));
    diagnosticsAction->setIcon(QPixmap(":/images/gridcoin"));
    optionsAction->setIcon(QPixmap(":/icons/options"));
    researcherAction->setIcon(QPixmap(":/images/gridcoin"));
    toggleHideAction->setIcon(QPixmap(":/images/gridcoin"));
    backupWalletAction->setIcon(QPixmap(":/icons/filesave"));
    changePassphraseAction->setIcon(QPixmap(":/icons/key"));
    signMessageAction->setIcon(QPixmap(":/icons/edit"));
    verifyMessageAction->setIcon(QPixmap(":/icons/transaction_0"));
    multisignAction->setIcon(QPixmap(":/icons/edit"));
    exportAction->setIcon(QPixmap(":/icons/export"));
    openRPCConsoleAction->setIcon(QPixmap(":/icons/debugwindow"));
    openConfigAction->setIcon(QPixmap(":/icons/edit"));
    resetblockchainAction->setIcon(QPixmap(":/images/gridcoin"));
}

void BitcoinGUI::showEvent(QShowEvent *event)
{
    // enable the debug window when the main window shows up
    openRPCConsoleAction->setEnabled(true);
    aboutAction->setEnabled(true);
    diagnosticsAction->setEnabled(true);
    optionsAction->setEnabled(true);
}

void BitcoinGUI::createMenuBar()
{
#ifdef Q_OS_MACOS
    // Create a decoupled menu bar on Mac which stays even if the window is closed
    appMenuBar = new QMenuBar();
    QMenu *file = appMenuBar->addMenu(tr("&File"));
#else
    // Windows and Linux: collapse the main application's menu bar into a menu
    // button. On macOS, we'll continue to use the system's separate menu bar.
    appMenuBar = new QMenu();
    QMenu *file = appMenuBar;
#endif

    // Configure the menus
    file->addAction(backupWalletAction);
    file->addAction(exportAction);
    QMenu *signMenu = file->addMenu(tr("Sign &message"));
    signMenu->addAction(signMessageAction);
    signMenu->addAction(verifyMessageAction);
    QMenu *multisigMenu = file->addMenu(tr("MultiSig &Txns"));
    multisigMenu->addAction(multisignAction);
    multisigMenu->addAction(psgtPoolAction);
    file->addSeparator();

    file->addAction(resetblockchainAction);

    file->addSeparator();
#ifdef Q_OS_MACOS
    file->addAction(quitAction);
#endif

    QMenu *settings = appMenuBar->addMenu(tr("&Settings"));
    settings->addAction(encryptWalletAction);
    settings->addAction(changePassphraseAction);
    settings->addAction(m_autounlock_action);

    settings->addAction(unlockWalletAction);
    settings->addAction(lockWalletAction);
    settings->addSeparator();
    settings->addAction(researcherAction);
    settings->addSeparator();
    settings->addAction(optionsAction);
    settings->addAction(openConfigAction);
    settings->addSeparator();
    settings->addAction(m_mask_values_action);

    QMenu *community = appMenuBar->addMenu(tr("&Community"));
    community->addAction(bxAction);
    community->addAction(exchangeAction);
    community->addAction(boincAction);
    community->addAction(chatAction);
    community->addSeparator();
    community->addAction(websiteAction);

    QMenu *help = appMenuBar->addMenu(tr("&Help"));
    help->addAction(openWikiAction);
    help->addAction(openFaqAction);
    help->addAction(openGuidesAction);
    help->addSeparator();
    help->addAction(openRPCConsoleAction);
    help->addSeparator();
    help->addAction(diagnosticsAction);
    help->addSeparator();
    help->addAction(aboutAction);

#ifndef Q_OS_MACOS
    file->addSeparator();
    file->addAction(quitAction);
#endif
}

void BitcoinGUI::createToolBars()
{
    ClickLabel *logoLabel = new ClickLabel();
    logoLabel->setObjectName("toolbarLogoLabel");
    QSizePolicy logoLabelSizePolicy = logoLabel->sizePolicy();
    logoLabelSizePolicy.setHorizontalStretch(2);
    logoLabel->setSizePolicy(logoLabelSizePolicy);
    connect(logoLabel, &ClickLabel::clicked, this, &BitcoinGUI::websiteClicked);

    QHBoxLayout *logoWrapperLayout = new QHBoxLayout();
    logoWrapperLayout->setContentsMargins(2, 0, 2, 0);
    logoWrapperLayout->setSpacing(0);

    QWidget *logoWrapper = new QWidget();
    logoWrapper->setObjectName("toolbarLogoWrapper");
    logoWrapper->setLayout(logoWrapperLayout);

#ifndef Q_OS_MACOS
    // Windows and Linux: collapse the main application's menu bar into a menu
    // button. On macOS, we'll continue to use the system's separate menu bar.
    QPushButton *menuButton = new QPushButton();
    menuButton->setObjectName("toolbarMenuButton");
    menuButton->setToolTip(tr("Open menu."));
    menuButton->setMenu(appMenuBar);
    QSizePolicy menuButtonSizePolicy = menuButton->sizePolicy();
    menuButtonSizePolicy.setHorizontalStretch(1);
    menuButton->setSizePolicy(menuButtonSizePolicy);
    logoWrapperLayout->addWidget(menuButton);
    logoWrapperLayout->setAlignment(menuButton, Qt::AlignHCenter | Qt::AlignVCenter);
#else
    logoWrapperLayout->addStretch(1);
#endif

    logoWrapperLayout->addWidget(logoLabel);

    QPushButton *themeToggleButton = new QPushButton();
    themeToggleButton->setObjectName("themeToggleButton");
    themeToggleButton->setToolTip(tr("Toggle light/dark mode."));
    QSizePolicy themeToggleButtonSizePolicy = themeToggleButton->sizePolicy();
    themeToggleButtonSizePolicy.setHorizontalStretch(1);
    themeToggleButton->setSizePolicy(themeToggleButtonSizePolicy);
    connect(themeToggleButton, &QPushButton::clicked, this, &BitcoinGUI::themeToggled);
    logoWrapperLayout->addWidget(themeToggleButton);
    logoWrapperLayout->setAlignment(themeToggleButton, Qt::AlignHCenter | Qt::AlignVCenter);

    QWidget *boincLabelSpacer = new QWidget();
    boincLabelSpacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    ClickLabel *boincLabel = new ClickLabel();
    boincLabel->setObjectName("toolbarBoincLabel");
    connect(boincLabel, &ClickLabel::clicked, this, &BitcoinGUI::boincClicked);

    // "Tabs" toolbar (vertical, aligned on left side of overview screen).
    QToolBar *toolbar = addToolBar("Tabs toolbar");
    toolbar->setObjectName("toolbar");
    addToolBar(Qt::LeftToolBarArea, toolbar);
    toolbar->setOrientation(Qt::Vertical);
    toolbar->setMovable(false);
    toolbar->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
    toolbar->setContextMenuPolicy(Qt::PreventContextMenu);
    // Setting a taller height than the rendered icon provides additional
    // padding between the icon and the button text:
    toolbar->setIconSize(GRC::ScaleSize(this, 16, 24));
    toolbar->addWidget(logoWrapper);
    toolbar->addAction(overviewAction);
    toolbar->addAction(sendCoinsAction);
    toolbar->addAction(receiveCoinsAction);
    toolbar->addAction(mrcAction);
    toolbar->addAction(historyAction);
    toolbar->addAction(addressBookAction);
    toolbar->addAction(votingAction);
    toolbar->addSeparator();
    toolbar->addAction(unlockWalletAction);
    toolbar->addAction(lockWalletAction);
    toolbar->addWidget(boincLabelSpacer);
    toolbar->addWidget(boincLabel);
    toolbar->layout()->setAlignment(boincLabel, Qt::AlignHCenter | Qt::AlignBottom);

    addToolBarBreak(Qt::LeftToolBarArea);

    // Status bar notification icons (Status toolbar)
    QFrame *frameBlocks = new QFrame();

    // Show a red label in the status bar for testnet:
    if (gArgs.GetBoolArg("-testnet")) {
        QLabel *testnetLabel = new QLabel();
        testnetLabel->setObjectName("testnetStatusLabel");
        testnetLabel->setText("TESTNET");

        statusBar()->addWidget(testnetLabel);
    }

    statusbarAlertsLabel = new QLabel();
    statusBar()->addWidget(statusbarAlertsLabel);
    statusBar()->layout()->setAlignment(statusbarAlertsLabel, Qt::AlignLeft | Qt::AlignVCenter);

    frameBlocks->setContentsMargins(0,0,0,0);

    QHBoxLayout *frameBlocksLayout = new QHBoxLayout(frameBlocks);
    frameBlocks->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    frameBlocksLayout->setContentsMargins(5, 0, 5, 0);
    frameBlocksLayout->setSpacing(3);
    labelEncryptionIcon = new QLabel();
    labelStakingIcon = new QLabel();
    labelConnectionsIcon = new ClickLabel();
    connect(labelConnectionsIcon, &ClickLabel::clicked, this, &BitcoinGUI::peersClicked);
    labelBlocksIcon = new QLabel();
    labelScraperIcon = new QLabel();
    labelBeaconIcon = new ClickLabel();
    connect(labelBeaconIcon, &ClickLabel::clicked, this, &BitcoinGUI::researcherClicked);

    frameBlocksLayout->addWidget(labelBeaconIcon);
    frameBlocksLayout->addWidget(labelBlocksIcon);
    frameBlocksLayout->addWidget(labelStakingIcon);
    frameBlocksLayout->addWidget(labelConnectionsIcon);
    frameBlocksLayout->addWidget(labelScraperIcon);
    frameBlocksLayout->addWidget(labelEncryptionIcon);

    //12-21-2015 Prevent Lock from falling off the page
    frameBlocksLayout->addStretch();

    // Placeholder until setClientModel() pushes the node's miner status, which also reports a node that
    // does not stake ("Disabled by configuration").
    labelStakingIcon->setToolTip(tr("Not staking: Miner is not initialized."));

    statusBar()->addPermanentWidget(frameBlocks);

    addToolBarBreak(Qt::TopToolBarArea);
}

void BitcoinGUI::showBuildMismatchWarning(const QString& gui_commit, const QString& node_commit)
{
    if (!m_build_warning_banner || !m_build_warning_label) return;
    m_build_warning_label->setText(tr("The GUI (%1) and the Gridcoin daemon (%2) were built from "
                                      "different commits. Mixed builds can behave unexpectedly.")
                                       .arg(gui_commit, node_commit));
    m_build_warning_banner->setVisible(true);
}

void BitcoinGUI::setIpcConnectionInfo(const GuiIpcInfo& info)
{
    m_ipc_info = info;
    rpcConsole->setIpcInfo(info);

    // Reset blockchain data cannot work from this process in the split build.
    // resetblockchainClicked() only sets fResetBlockchainRequest and calls
    // requestQuit(); the deletion itself happens as THIS process exits
    // (UpgradeQt::ResetBlockchain in bitcoin.cpp). In -multiprocess the blockchain
    // belongs to the core, which keeps running when the GUI closes and holds those
    // files open -- so the GUI would either delete data underneath a live node or
    // quietly do nothing, depending on the platform's unlink semantics. Neither is
    // an outcome to offer behind a confirmation dialog that promises a resync.
    //
    // Disabled rather than hidden so the entry does not silently differ between
    // builds, and the reason goes in the TEXT rather than a tooltip: QMenu does not
    // show action tooltips unless setToolTipsVisible(true) is set on the menu, which
    // it is not here, so a tooltip alone would be invisible.
    if (m_ipc_info.active && resetblockchainAction) {
        resetblockchainAction->setEnabled(false);
        resetblockchainAction->setText(tr("&Reset blockchain data (not available in multiprocess mode)"));
        resetblockchainAction->setToolTip(tr("The blockchain data belongs to the separate Gridcoin core "
                                             "process. Stop the core and reset it there."));
    }
}

void BitcoinGUI::setClientModel(ClientModel *clientModel)
{
    this->clientModel = clientModel;
    if(clientModel)
    {
        // Replace some strings and icons, when using the testnet
        if(clientModel->isTestNet())
        {
            setWindowTitle(windowTitle() + QString(" ") + tr("[testnet]"));
#ifndef Q_OS_MACOS
            qApp->setWindowIcon(QPixmap(":/images/gridcoin_testnet"));
            setWindowIcon(QPixmap(":/images/gridcoin_testnet"));
#endif
            if(trayIcon)
            {
                trayIcon->setToolTip(tr("Gridcoin client") + QString(" ") + tr("[testnet]"));
                trayIcon->setIcon(QPixmap(":/images/gridcoin_testnet"));
                toggleHideAction->setIcon(QPixmap(":/images/gridcoin_testnet"));
            }

            aboutAction->setIcon(QPixmap(":/images/gridcoin_testnet"));
        }

        // set stylesheet
        setOptionsStyleSheet(this->clientModel->getOptionsModel()->getCurrentStyle());
        connect(this->clientModel->getOptionsModel(), &OptionsModel::walletStylesheetChanged,
                this, &BitcoinGUI::setOptionsStyleSheet);

        // Keep up to date with client
        setNumConnections(clientModel->getNumConnections());
        connect(clientModel, &ClientModel::numConnectionsChanged, this, &BitcoinGUI::setNumConnections);

        setNumBlocks(clientModel->getNumBlocks(), clientModel->getNumBlocksOfPeers());
        connect(clientModel, &ClientModel::numBlocksChanged, this, &BitcoinGUI::setNumBlocks);

        setDifficulty(clientModel->getDifficulty());
        connect(clientModel, &ClientModel::difficultyChanged, this, &BitcoinGUI::setDifficulty);

        setMinerStatus(false, 0.0, 0.0, 0.0);
        connect(clientModel, &ClientModel::minerStatusChanged, this, &BitcoinGUI::setMinerStatus);
        // Hydrate the miner status from the core's current staking state now that
        // the signal is connected. Otherwise the fields sit at the false/0 default
        // until the next MinerStatusChanged push -- which, when the GUI attaches to
        // an already-running node (-multiprocess), may be a long way off.
        clientModel->refreshMinerStatus();

        // Initialize the scraper icon from the core's current scraper status. We
        // subscribe to future NotifyScraperEvent pushes below, but the last event
        // may have fired before we connected (e.g. attaching to an already-
        // converged node in -multiprocess mode), so hydrate now rather than
        // leaving the icon on a stale out-of-sync default.
        int scraper_event_type = (int)scrapereventtypes::OutOfSync;
        int scraper_event_status = CT_UPDATING;
        {
            const interfaces::ScraperConvergenceSnapshot snapshot = clientModel->getScraperConvergenceSnapshot();
            if (snapshot.current_event_type >= 0) {
                scraper_event_type = snapshot.current_event_type;
                scraper_event_status = snapshot.current_event_status;
            }
        }
        updateScraperIcon(scraper_event_type, scraper_event_status);
        connect(clientModel, &ClientModel::updateScraperStatus, this, &BitcoinGUI::updateScraperIcon);

        // Report errors from network/worker thread
        connect(clientModel, &ClientModel::error, this, &BitcoinGUI::error);

        // Ensure the checkbox for mask values action matches the retrieved state from the optionsModel.
        m_mask_values_action->setChecked(isPrivacyModeActivated());

        // Connect the action to the setPrivacy function. (This has to be done after the setting of the
        // checkbox state instead of in the createActions above.
        connect(m_mask_values_action, &QAction::toggled, this, &BitcoinGUI::setPrivacy);

        rpcConsole->setClientModel(clientModel);
        diagnosticsDialog->setClientModel(clientModel);
        addressBookPage->setOptionsModel(clientModel->getOptionsModel());
        receiveCoinsPage->setOptionsModel(clientModel->getOptionsModel());
        votingPage->setOptionsModel(clientModel->getOptionsModel());

        psgtPoolPage->setClientModel(clientModel);
        sendCoinsPage->setClientModel(clientModel);
        // PSGT pool notifications (#2910): drive the page's table model and the
        // signature-requested toast off the core PSGTPoolChanged signal.
        connect(clientModel, &ClientModel::psgtPoolChanged,
                this, &BitcoinGUI::handlePSGTPoolChanged);
    }
    else
    {
        // Shutdown teardown: propagate the cleared model so the RPC console
        // stops its executor thread before the interfaces::Node it references
        // is destroyed. The diagnostics dialog likewise drops its node pointer.
        rpcConsole->setClientModel(nullptr);
        diagnosticsDialog->setClientModel(nullptr);

        // Every child handed the model above must be cleared here too, or it
        // keeps a raw pointer to a ClientModel that is about to be destroyed.
        // The send page dereferences its copy whenever the message field's
        // visibility is refreshed, which user interaction can still trigger
        // while the window is coming down. The pool page was already missing
        // from this branch before the send page joined it; both take the model
        // by raw pointer and both clear it correctly when handed nullptr, so
        // the fix is simply to hand it to them.
        psgtPoolPage->setClientModel(nullptr);
        sendCoinsPage->setClientModel(nullptr);
    }
}

void BitcoinGUI::setPSGTPoolContext(interfaces::PSGTPoolContext *context)
{
    m_psgt_pool_context = context;
    psgtPoolPage->setPSGTPoolContext(context);
    multisignDialog->setPSGTPoolContext(context);
}

void BitcoinGUI::setWalletModel(WalletModel *walletModel)
{
    this->walletModel = walletModel;
    if(walletModel)
    {
        // Create system tray menu (or setup the dock menu) that late to prevent users from calling actions,
        // while the client has not yet fully loaded
        createTrayIconMenu();

        // Report errors from wallet thread
        connect(walletModel, &WalletModel::error, this, &BitcoinGUI::error);

        // Put transaction list in tabs
        transactionView->setModel(walletModel);

        overviewPage->setWalletModel(walletModel);
        addressBookPage->setAddressTableModel(walletModel->getAddressTableModel());
        receiveCoinsPage->setAddressTableModel(walletModel->getAddressTableModel());
        sendCoinsPage->setModel(walletModel);
        signVerifyMessageDialog->setModel(walletModel);
        rpcConsole->setWalletModel(walletModel);
        multisignDialog->setModel(walletModel);
        psgtPoolPage->setWalletModel(walletModel);
        mrcPage->setWalletModel(walletModel);

        setEncryptionStatus(walletModel->getEncryptionStatus());
        connect(walletModel, &WalletModel::encryptionStatusChanged, this, &BitcoinGUI::setEncryptionStatus);

        // setIpcConnectionInfo() has run by now.
        m_autounlock_action->setVisible(AutoUnlockActionVisible(m_ipc_info.active, [walletModel] {
            return walletModel->getAutoUnlockStatus();
        }));

        // Balloon pop-up for new transactions: driven off the drained wallet-event
        // stream (VIEW_FULL RowsInserted records), not a full-replica model row
        // insertion — the GUI holds no full transaction replica.
        connect(walletModel, &WalletModel::walletEventsDrained,
                this, &BitcoinGUI::processDrainedTransactions);

        // Ask for passphrase if needed
        connect(walletModel, &WalletModel::requireUnlock, this, &BitcoinGUI::unlockWalletForOperation);
    }
    else
    {
        // Teardown (Phase 1c-ii-c): drive the tx-table view holders to detach
        // their per-view models (OverviewTxModel / DetailedTxModel) NOW, while
        // the previous WalletModel and its node-side WalletTxSource are still
        // alive. bitcoin.cpp calls setWalletModel(nullptr) before destroying the
        // model and the source; without this propagation those view models would
        // instead be destroyed later with this window — after the source is gone
        // — and their destructors' unregisterView() would dereference freed
        // state. Only the two tx-table holders own such views.
        transactionView->setModel(nullptr);
        overviewPage->setWalletModel(nullptr);
        // The MRC page unregisters its VIEW_MRC cursor on this detach, which
        // must happen while the previous source is still alive (idempotent,
        // so a never-attached page is a no-op).
        mrcPage->setWalletModel(nullptr);

        // The console may hold a capability for a command it is running
        // again; it ends it now, while the model it ends it through lives.
        rpcConsole->setWalletModel(nullptr);
    }
}

void BitcoinGUI::setResearcherModel(ResearcherModel *researcherModel)
{
    this->researcherModel = researcherModel;

    // Propagate BEFORE the detach early-return below. OverviewPage and the
    // diagnostics dialog each keep their own raw copy of this pointer, and
    // bitcoin.cpp calls setResearcherModel(nullptr) while ResearcherModel is
    // still alive but about to leave scope. Returning early on nullptr (as this
    // used to) left both copies dangling for the rest of the window's life --
    // asymmetric with setVotingModel() / setPSGTPoolContext(), which already
    // propagate first and only then decide whether there is anything to wire up.
    overviewPage->setResearcherModel(researcherModel);
    diagnosticsDialog->SetResearcherModel(researcherModel);

    if (!researcherModel) {
        // The tooltip-refresh timer is parented to this window, so it outlives
        // the detach. Stop it: otherwise any nested event loop entered after
        // teardown (a modal, a progress dialog) would let it fire
        // updateBeaconIcon() with no model attached.
        if (m_beacon_status_update_timer) {
            m_beacon_status_update_timer->stop();
        }

        return;
    }

    updateBeaconIcon();

    // Qt::UniqueConnection: this runs on EVERY call with a non-null model, so a
    // second attach would otherwise stack a duplicate connection and fire
    // updateBeaconIcon() once per attach for every beaconChanged signal. Only one
    // call site exists today -- this is closing the latent edge, not fixing a live
    // duplicate -- so that a future re-attach path cannot introduce one silently.
    // (Valid here only because the slot is a member-function pointer;
    // UniqueConnection is not supported for lambda targets.)
    connect(researcherModel, &ResearcherModel::beaconChanged, this, &BitcoinGUI::updateBeaconIcon,
            Qt::UniqueConnection);

    if (!m_beacon_status_update_timer) {
        m_beacon_status_update_timer = new QTimer(this);

        // This timer trigger is to support updating the beacon age and time to expiration in the tooltip.
        // Once a minute is sufficient.
        connect(m_beacon_status_update_timer, &QTimer::timeout, this, &BitcoinGUI::updateBeaconIcon);
    }

    // Check every minute
    m_beacon_status_update_timer->start(1000 * 60);
}

void BitcoinGUI::setMRCModel(MRCModel *mrcModel)
{
    m_mrc_model = mrcModel;

    // Propagate unconditionally, including the nullptr detach: OverviewPage holds
    // its own copy and MRCModel is a stack object in StartGridcoinQt that is
    // destroyed right after teardown. OverviewPage::onMRCRequestClicked's null
    // check would otherwise pass on a freed model.
    overviewPage->setMRCModel(mrcModel);
    mrcPage->setMRCModel(mrcModel);
}

void BitcoinGUI::setVotingModel(VotingModel *votingModel)
{
    this->votingModel = votingModel;
    votingPage->setVotingModel(votingModel);

    if (!votingModel) {
        return;
    }

    updateCurrentPollTitle();

    // Polls wait for the sync: the title is read again when they become
    // available, and not only by the expiry check a minute on.
    connect(votingModel, &VotingModel::availableChanged, this, &BitcoinGUI::updateCurrentPollTitle);

    connect(votingModel, &VotingModel::newPollReceived, this, &BitcoinGUI::handleNewPoll);

    QTimer *expiry_check_timer = new QTimer(this);

    // A call to handle possible expired poll on a timer will update the current polls section of the overview screen
    // to remove a current poll that has expired.
    connect(expiry_check_timer, &QTimer::timeout, this, &BitcoinGUI::handleExpiredPoll);

    // Check every minute
    expiry_check_timer->start(1000 * 60);
}

void BitcoinGUI::createTrayIcon()
{
#ifndef Q_OS_MACOS
    trayIcon = new QSystemTrayIcon(this);
    trayIcon->setToolTip(tr("Gridcoin client"));
    trayIcon->setIcon(QPixmap(":/images/gridcoin"));
    trayIcon->show();
#endif

    notificator = new Notificator(qApp->applicationName(), trayIcon, this);
}

bool BitcoinGUI::isPrivacyModeActivated() const
{
    if (!clientModel || !clientModel->getOptionsModel()) return false;

    return clientModel->getOptionsModel()->getMaskValues();
}

void BitcoinGUI::createTrayIconMenu()
{
#ifndef Q_OS_MACOS
    // return if trayIcon is unset (only on non-Mac OSes)
    if (!trayIcon)
        return;

    trayIconMenu = new QMenu(this);
    trayIcon->setContextMenu(trayIconMenu);

    connect(trayIcon, &QSystemTrayIcon::activated, this, &BitcoinGUI::trayIconActivated);
#else
    // Note: On Mac, the dock icon is used to provide the tray's functionality.
    MacDockIconHandler *dockIconHandler = MacDockIconHandler::instance();
    dockIconHandler->setMainWindow((QMainWindow *)this);

    // We have to set up the icons here late for the macOS
    if (this->clientModel && this->clientModel->isTestNet()) {
        dockIconHandler->setIcon(QPixmap(":/images/gridcoin_testnet"));
    } else {
    dockIconHandler->setIcon(QPixmap(":/images/gridcoin"));
    }

    trayIconMenu = dockIconHandler->dockMenu();
#endif

    // Configuration of the tray icon (or dock icon) icon menu
    trayIconMenu->addAction(toggleHideAction);
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(sendCoinsAction);
    trayIconMenu->addAction(receiveCoinsAction);
    trayIconMenu->addAction(mrcAction);
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(signMessageAction);
    trayIconMenu->addAction(verifyMessageAction);
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(researcherAction);
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(optionsAction);
    trayIconMenu->addAction(openRPCConsoleAction);
#ifndef Q_OS_MACOS // This is built-in on Mac
    trayIconMenu->addSeparator();
    trayIconMenu->addAction(quitAction);
#endif
}

#ifndef Q_OS_MACOS
void BitcoinGUI::trayIconActivated(QSystemTrayIcon::ActivationReason reason)
{
    if(reason == QSystemTrayIcon::Trigger)
    {
        // Click on system tray icon triggers show/hide of the main window
        toggleHideAction->trigger();
    }
}
#endif

void BitcoinGUI::optionsClicked()
{
    if(!clientModel || !clientModel->getOptionsModel())
        return;
    OptionsDialog dlg;
    dlg.setModel(clientModel->getOptionsModel());
    dlg.exec();
}

void BitcoinGUI::themeToggled()
{
    clientModel->getOptionsModel()->setCurrentStyle(sSheet == "light" ? "dark" : "light");
}

void BitcoinGUI::openConfigClicked()
{
    // The core's own config file: the core can run under another account, so
    // this process's idea of the path is not necessarily the core's.
    GUIUtil::openCoreFile(m_ipc_info, tr("config file"), m_ipc_info.core_paths.config_file, this);
}

void BitcoinGUI::researcherClicked()
{
    if (!researcherModel || !walletModel) {
        return;
    }

    researcherModel->showWizard(walletModel);
}

void BitcoinGUI::aboutClicked()
{
    AboutDialog dlg;
    dlg.setModel(clientModel);
    dlg.setIpcConnectionInfo(m_ipc_info);
    dlg.exec();
}

void BitcoinGUI::setNumConnections(int n)
{
    QString icon;
    switch (n)
    {
        case 0: icon = ":/icons/status_connection_0"; break;
        case 1: case 2: icon = ":/icons/status_connection_1"; break;
        case 3: case 4: case 5: icon = ":/icons/status_connection_2"; break;
        case 6: case 7: case 8: case 9: icon = ":/icons/status_connection_3"; break;
        default: icon = ":/icons/status_connection_4"; break;
    }

    setStatusIcon(labelConnectionsIcon, m_connections_icon, icon);

    if (n == 0)
    {
        setNumBlocks(0, 0); // Counts don't matter--just make it red
        labelConnectionsIcon->setToolTip(tr("No active connections to the Gridcoin network. "
                                            "If this persists more than a few minutes, please check your configuration "
                                            "and your network connectivity."));
    }
    else
    {
        labelConnectionsIcon->setToolTip(tr("%n active connection(s) to the Gridcoin network", "", n));
    }
}

void BitcoinGUI::setNumBlocks(int count, int nTotalBlocks)
{
    // Note: It is a really good question why the GUI uses a different standard than the core for determining whether
    // the client is in sync.
    // TODO: Review this and decide whether to converge the sync standards.

    // return if we have no connection to the network
    if (!clientModel || clientModel->getNumConnections() == 0)
    {
        labelBlocksIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_sync_stalled_" + sSheet));
        labelBlocksIcon->setToolTip(tr("Sync: no connections."));
        m_in_sync = false;
        m_sync_overlay->setSyncState(true, 0, 0);
        return;
    }

    QString tooltip(tr("Processed %n block(s) of transaction history.", "", count));

    QDateTime lastBlockDate = clientModel->getLastBlockDate();
    int secs = lastBlockDate.secsTo(QDateTime::currentDateTime());
    QString text;

    // Represent time from last generated block in human readable text
    if(secs <= 0)
    {
        // Fully up to date. Leave text empty.
    }
    else if(secs < 60)
    {
         text = tr("%n second(s) ago", "", secs);
    }
    else if(secs < 60*60)
    {
        text = tr("%n minute(s) ago", "", secs/60);
    }
    else if(secs < 24*60*60)
    {
        text = tr("%n hour(s) ago", "", secs/(60*60));
    }
    else
    {
        text = tr("%n day(s) ago", "", secs/(60*60*24));
    }

    // Set icon state: not synced icon if catching up, tick otherwise
    if(secs < 90*60 && count >= nTotalBlocks)
    {
        tooltip = tr("Up to date") + QString(".<br>") + tooltip;
        labelBlocksIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_sync_done_" + sSheet));

        overviewPage->showOutOfSyncWarning(false);
        m_in_sync = true;
        statusbarAlertsLabel->setText(clientModel->getStatusBarWarnings());
    }
    else
    {
        labelBlocksIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_sync_syncing_" + sSheet));
        tooltip = tr("Catching up...") + QString("<br>") + tooltip;

        overviewPage->showOutOfSyncWarning(true);
        m_in_sync = false;
    }

    m_sync_overlay->setSyncState(!m_in_sync, count, nTotalBlocks);

    if(!text.isEmpty())
    {
        tooltip += QString("<br>");
        tooltip += tr("Last received block was generated %1.").arg(text);
    }

    // Don't word-wrap this (fixed-width) tooltip
    tooltip = QString("<nobr>") + tooltip + QString("</nobr>");

    labelBlocksIcon->setToolTip(tooltip);
    overviewPage->setHeight(count, nTotalBlocks, m_in_sync);
}

void BitcoinGUI::setDifficulty(double difficulty)
{
    overviewPage->setDifficulty(difficulty, clientModel->getNetWeight());
}

void BitcoinGUI::setMinerStatus(
    bool staking,
    double net_weight,
    double coin_weight,
    double etts_days)
{
    overviewPage->setCoinWeight(coin_weight);
    statusbarAlertsLabel->setText(clientModel->getStatusBarWarnings());

    updateStakingIcon(staking, net_weight, coin_weight, etts_days);

#ifdef Q_OS_MACOS
    if (staking) {
        m_app_nap_inhibitor->disableAppNap();
    } else if (!clientModel->node().isOutOfSyncByAge()) {
        m_app_nap_inhibitor->enableAppNap();
    }
#endif
}

void BitcoinGUI::error(const QString &title, const QString &message, bool modal)
{
    // Report errors from network/worker thread
    if(modal)
    {
        QMessageBox::critical(this, title, message, QMessageBox::Ok, QMessageBox::Ok);
    } else {
        notificator->notify(Notificator::Critical, title, message);
    }
}

void BitcoinGUI::update(const QString &title, const QString& version, const int& upgrade_type, const QString &message)
{
    updateMessageDialog.reset(new UpdateDialog);

    updateMessageDialog->setWindowTitle(title);
    updateMessageDialog->setVersion(version);
    updateMessageDialog->setUpgradeType(upgrade_type);
    updateMessageDialog->setDetails(message);
    updateMessageDialog->setModal(false);

    connect(updateMessageDialog.get(), &QDialog::finished, this, [this]() { updateMessageDialog.reset(); });

    // Due to slight delay in gui load this could appear behind the gui ui
    // The only other option available would make the message box stay on top of all applications
    QTimer::singleShot(5000, updateMessageDialog.get(), [this]() { updateMessageDialog->show(); });
}

void BitcoinGUI::changeEvent(QEvent *e)
{
    QMainWindow::changeEvent(e);
#ifndef Q_OS_MACOS // Ignored on Mac
    if(e->type() == QEvent::WindowStateChange)
    {
        if(clientModel && clientModel->getOptionsModel()->getMinimizeToTray())
        {
            QWindowStateChangeEvent *wsevt = static_cast<QWindowStateChangeEvent*>(e);
            if(!(wsevt->oldState() & Qt::WindowMinimized) && isMinimized())
            {
                QTimer::singleShot(0, this, &BitcoinGUI::hide);
                e->ignore();
            }
        }
    }
#endif
}

void BitcoinGUI::closeEvent(QCloseEvent *event)
{
#ifndef Q_OS_MACOS // Ignored on Mac
    // An explicit shutdown -- requestQuit(): menu Exit / Ctrl-Q / tray Exit, a
    // snapshot or reset-blockchain restart, the post-encryption restart, or a
    // core-initiated QueueShutdown -- calls qApp->quit(), which on Qt6 lands
    // here via closeAllWindows(). Accept the close so the application actually
    // exits, rather than honoring "minimize on close" and vetoing the quit.
    // The X window button leaves m_quit_requested false and still minimizes.
    // See issue #2995.
    if (m_quit_requested)
    {
        // Consume the latch as it is read. A requestQuit() always terminates the
        // process today, but clearing it here keeps the design self-healing: if a
        // quit were ever vetoed (e.g. a future close-vetoing dialog left the app
        // alive), the flag would not stay stuck true and silently disable
        // minimize-on-close for the next X-button close.
        m_quit_requested = false;
        QMainWindow::closeEvent(event);
        return;
    }

    if(clientModel && clientModel->getOptionsModel())
    {
        if(!clientModel->getOptionsModel()->getMinimizeOnClose())
        {
            // This part differs from Bitcoin which immediately quits if the
            // user has disabled minimize-on-quit. Gridcoin added tryQuit which
            // will check if quit confirmation has been enabled, and if so ask
            // the user before exiting.
            if(!tryQuit())
            {
                event->ignore();
            }
        }
        else
        {
            QMainWindow::showMinimized();
            event->ignore();
        }
    }
#else
    QMainWindow::closeEvent(event);
#endif
}


void BitcoinGUI::processDrainedTransactions(const std::vector<GRC::WalletEvent>& events)
{
    if(!walletModel || !clientModel)
        return;

    // Make an info balloon per new wallet transaction — unless the initial block
    // download is in progress OR transaction notifications are disabled, to
    // prevent balloon-spam.
    if(clientModel->inInitialBlockDownload() || walletModel->getOptionsModel()->getDisableTrxNotifications())
        return;

    TransactionTableModel *ttm = walletModel->getTransactionTableModel();
    if(!ttm)
        return;

    const int unit = walletModel->getOptionsModel()->getDisplayUnit();
    for(const GRC::WalletEvent& ev : events)
    {
        // Only the native unfiltered VIEW_FULL stream, and one balloon per new tx
        // (its first, representative part) — matching the old rowsInserted path.
        const auto* ins = std::get_if<GRC::RowsInsertedPayload>(&ev.payload);
        if(!ins || ins->viewId != GRC::VIEW_FULL || ins->records.empty())
            continue;

        const TransactionRecord& rec = ins->records.front();
        const qint64 amount   = ttm->formatRole(&rec, TransactionTableModel::Amount, Qt::EditRole).toLongLong();
        const QString date    = ttm->formatRole(&rec, TransactionTableModel::Date, Qt::DisplayRole).toString();
        const QString type    = ttm->formatRole(&rec, TransactionTableModel::Type, Qt::DisplayRole).toString();
        const QString address = ttm->formatRole(&rec, TransactionTableModel::ToAddress, Qt::DisplayRole).toString();
        const QIcon icon      = qvariant_cast<QIcon>(ttm->formatRole(&rec, TransactionTableModel::ToAddress, Qt::DecorationRole));

        notificator->notify(Notificator::Information,
                            (amount) < 0 ? tr("Sent transaction") :
                                           tr("Incoming transaction"),
                              tr("Date: %1\n"
                                 "Amount: %2\n"
                                 "Type: %3\n"
                                 "Address: %4")
                              .arg(date,
                                   BitcoinUnits::formatWithUnit(unit, amount, true),
                                   type,
                                   address),
                              icon);
    }
}

void BitcoinGUI::resetblockchainClicked()
{
    // The menu entry is disabled in the split build (see setIpcConnectionInfo), but
    // a QAction can still be triggered programmatically, and menus get rearranged.
    // Refuse here too rather than rely on the entry being unreachable.
    if (m_ipc_info.active) {
        QMessageBox::information(this, tr("Reset blockchain data"),
            tr("This is not available in multiprocess mode. The blockchain data belongs to the "
               "separate Gridcoin core process, which keeps running when this window closes. "
               "Stop the core and reset its data directly."));
        return;
    }

    QMessageBox Msg;

    Msg.setIcon(QMessageBox::Question);
    Msg.setText(tr("Do you want to delete blockchain data and sync from zero?"));
    Msg.setInformativeText(tr("Warning: After the blockchain data is deleted, the wallet will shutdown and when restarted will begin syncing from zero. Your balance will temporarily show as 0 GRC while syncing."));
    Msg.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
    Msg.setDefaultButton(QMessageBox::No);

    int result = Msg.exec();
    bool fProceed;

    switch (result)
    {
        case QMessageBox::Yes    :    fProceed = true;     break;
        case QMessageBox::No     :    fProceed = false;    break;
        default                  :    fProceed = false;    break;
    }

    if (!fProceed)
    {
        Msg.close();

        return;
    }

    else
    {
        fResetBlockchainRequest = true;

        requestQuit();
    }
}

void BitcoinGUI::setPrivacy()
{
    if (!clientModel || !clientModel->getOptionsModel()) return;

    bool privacy_mode(!clientModel->getOptionsModel()->getMaskValues());

    clientModel->getOptionsModel()->setMaskValues(privacy_mode);

    // Need to refresh the miner status from here to feed back in the Coin Weight to the overview screen.
    // Not ideal, but the normal trigger to update the Staking fields on the overview screen normally comes from
    // the core, not the GUI. Here the privacy state change is coming from the GUI.
    clientModel->refreshMinerStatus();
}

bool BitcoinGUI::tryQuit()
{
    if(clientModel &&
       clientModel->getOptionsModel() &&
       clientModel->getOptionsModel()->getConfirmOnClose() &&
       QMessageBox::question(
           this,
           tr("Close Confirmation"),
           tr("Exit the Gridcoin wallet?"),
           QMessageBox::Yes | QMessageBox::No) == QMessageBox::No)
    {
        return false;
    }

    requestQuit();
    return true;
}

bool BitcoinGUI::m_quit_requested = false;
int BitcoinGUI::m_quit_holds = 0;
bool BitcoinGUI::m_quit_deferred = false;

void BitcoinGUI::requestQuit()
{
    // Mark the shutdown as explicit so closeEvent() accepts the close instead of
    // minimizing, then quit() the normal way. On Qt6 quit() runs the full
    // closeAllWindows() / closeEvent() / aboutToQuit() sequence -- unlike a blunt
    // exit() that would short-circuit it; on Qt5 quit() is exit(0) and skips that
    // sequence, which is fine because Qt5 never hits the minimize-on-close veto.
    // See the requestQuit() doc and issue #2995.
    m_quit_requested = true;
    QApplication::quit();
}

void BitcoinGUI::requestQuitForCoreStop()
{
    // A message that must stay up until the user closes it holds the quit until
    // then (QuitHold).
    if (m_quit_holds > 0) {
        m_quit_deferred = true;
        return;
    }

    requestQuit();
}

void BitcoinGUI::requestQuitForSessionEnd(interfaces::Node& node, bool multiprocess)
{
    if (!multiprocess) {
        node.startShutdown();
        return;
    }

    // Posted, as the node's shutdown would post its quit, rather than made inside
    // the native event that asked for it.
    if (QCoreApplication* app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, [] { requestQuit(); }, Qt::QueuedConnection);
    }
}

BitcoinGUI::QuitHold::QuitHold()
{
    ++m_quit_holds;
}

BitcoinGUI::QuitHold::~QuitHold()
{
    if (--m_quit_holds == 0 && std::exchange(m_quit_deferred, false)) requestQuit();
}

void BitcoinGUI::diagnosticsClicked()
{
    diagnosticsDialog->show();
    diagnosticsDialog->raise();
    diagnosticsDialog->activateWindow();
}

// links to websites and services outside the Gridcoin client
void BitcoinGUI::bxClicked()
{
    QDesktopServices::openUrl(QUrl("https://www.gridcoinstats.eu/block#pk_campaign=GridcoinWallet&pk_kwd=" + QString::fromStdString(FormatFullVersion())));
}


void BitcoinGUI::chatClicked()
{
    QDesktopServices::openUrl(QUrl("https://gridcoin.us/contact.htm#GridcoinWallet"));
}

void BitcoinGUI::boincClicked()
{
    QDesktopServices::openUrl(QUrl("https://boinc.berkeley.edu"));
}

void BitcoinGUI::boincStatsClicked()
{
    QDesktopServices::openUrl(QUrl("https://boincstats.com/en/stats/-1/team/detail/118094994/overview"));
}

void BitcoinGUI::websiteClicked()
{
    QDesktopServices::openUrl(QUrl("https://www.gridcoin.us#GridcoinWallet"));
}

void BitcoinGUI::exchangeClicked()
{
    QDesktopServices::openUrl(QUrl("https://gridcoin.us/exchange.htm#GridcoinWallet"));
}

void BitcoinGUI::openWikiClicked()
{
    QDesktopServices::openUrl(QUrl("https://gridcoin.us/wiki/"));
}

void BitcoinGUI::openFaqClicked()
{
    QDesktopServices::openUrl(QUrl("https://gridcoin.us/wiki/faq.html"));
}

void BitcoinGUI::openGuidesClicked()
{
    QDesktopServices::openUrl(QUrl("https://gridcoin.us/guides/"));
}

void BitcoinGUI::peersClicked()
{
    if (rpcConsole != nullptr)
        rpcConsole->showPeersTab();
}

void BitcoinGUI::recheckCurrentTabAction()
{
    QWidget* current = centralWidget->currentWidget();

    if (current == overviewPage)        overviewAction->setChecked(true);
    else if (current == sendCoinsPage)  sendCoinsAction->setChecked(true);
    else if (current == receiveCoinsPage) receiveCoinsAction->setChecked(true);
    else if (current == mrcPage)        mrcAction->setChecked(true);
    else if (current == transactionView) historyAction->setChecked(true);
    else if (current == addressBookPage) addressBookAction->setChecked(true);
    else if (current == votingPage)     votingAction->setChecked(true);
}

void BitcoinGUI::gotoOverviewPage()
{
    overviewAction->setChecked(true);
    centralWidget->setCurrentWidget(overviewPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoHistoryPage()
{
    historyAction->setChecked(true);
    centralWidget->setCurrentWidget(transactionView);

    transactionView->resizeTableColumns();

    exportAction->setEnabled(true);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
    connect(exportAction, &QAction::triggered, transactionView, &TransactionView::exportClicked);

}

void BitcoinGUI::gotoAddressBookPage()
{
    addressBookAction->setChecked(true);
    centralWidget->setCurrentWidget(addressBookPage);

    addressBookPage->resizeTableColumns();

    exportAction->setEnabled(true);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
    connect(exportAction, &QAction::triggered, addressBookPage, &FavoritesPage::exportClicked);
}

void BitcoinGUI::gotoReceiveCoinsPage()
{
    receiveCoinsAction->setChecked(true);
    centralWidget->setCurrentWidget(receiveCoinsPage);

    receiveCoinsPage->resizeTableColumns();

    exportAction->setEnabled(true);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
    connect(exportAction, &QAction::triggered, receiveCoinsPage, &ReceiveCoinsPage::exportClicked);
}

void BitcoinGUI::gotoMRCPage()
{
    mrcAction->setChecked(true);
    centralWidget->setCurrentWidget(mrcPage);

    // No CSV export surface on this page (the dialog's precedent and the
    // PSGT pool page both disable export for the same reason).
    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoSendCoinsPage()
{
    if (!m_in_sync) {
        QMessageBox::StandardButton reply = QMessageBox::warning(this,
            tr("Wallet Not In Sync"),
            tr("The wallet is not yet in sync with the network. Your balance "
               "may be inaccurate, and transactions created while out of sync "
               "may not confirm properly.\n\n"
               "Are you sure you want to proceed?"),
            QMessageBox::Yes | QMessageBox::No,
            QMessageBox::No);

        if (reply != QMessageBox::Yes) {
            recheckCurrentTabAction();
            return;
        }
    }

    sendCoinsAction->setChecked(true);
    centralWidget->setCurrentWidget(sendCoinsPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoVotingPage()
{
    if (!m_in_sync) {
        QMessageBox::warning(this,
            tr("Wallet Not In Sync"),
            tr("The wallet must be in sync to access the voting system. "
               "Please wait for synchronization to complete."));
        recheckCurrentTabAction();
        return;
    }

    votingAction->setChecked(true);
    centralWidget->setCurrentWidget(votingPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

void BitcoinGUI::gotoSignMessageTab(QString addr)
{
    // call show() in showTab_SM()
    signVerifyMessageDialog->showTab_SM(true);

    if(!addr.isEmpty())
        signVerifyMessageDialog->setAddress_SM(addr);
}

void BitcoinGUI::gotoVerifyMessageTab(QString addr)
{
    // call show() in showTab_VM()
    signVerifyMessageDialog->showTab_VM(true);

    if(!addr.isEmpty())
        signVerifyMessageDialog->setAddress_VM(addr);
}

void BitcoinGUI::gotoMultisignDialog()
{
    multisignDialog->show();
    multisignDialog->raise();
    multisignDialog->activateWindow();
}

void BitcoinGUI::gotoPSGTPoolPage()
{
    centralWidget->setCurrentWidget(psgtPoolPage);

    exportAction->setEnabled(false);
    disconnect(exportAction, &QAction::triggered, nullptr, nullptr);
}

std::vector<PSGTToastDamp::Entry> BitcoinGUI::currentPSGTPoolEntries() const
{
    std::vector<PSGTToastDamp::Entry> pool;

    for (const auto& row : m_psgt_pool_context->entries()) {
        pool.push_back({row.revision_hex, row.tx_hash_hex});
    }

    return pool;
}

void BitcoinGUI::handlePSGTPoolChanged(QString revision_hash, quint8 change_type, int reason)
{
    // The removal reason is unused here; the table model consumes it (to label
    // the history row).
    Q_UNUSED(reason);

    if (!clientModel || !m_psgt_pool_context) {
        return;
    }

    const std::string revision_hex = revision_hash.toStdString();

    // A removal is the only point at which the pool shrinks. Forget the spends
    // that left with it. Every GUI wallet sees every network PSGT leave the
    // pool, so skip the pool fetch when there is nothing remembered.
    if (change_type == CT_DELETED) {
        if (m_psgt_toast_damp.AnnouncedCount() > 0) {
            m_psgt_toast_damp.Prune(currentPSGTPoolEntries());
        }
        return;
    }

    // Toast only for an entry that needs THIS wallet's signature.
    if (!m_psgt_pool_context->walletMustSignRevision(revision_hex) || !notificator) {
        return;
    }

    // Every co-signer's revision fires this handler, and walletMustSignRevision
    // answers true for all of them until this wallet signs, so the predicate
    // alone would announce the same request once per co-signer ahead of this
    // wallet (at most m-1 times for an m-of-n; never twice for a 2-of-3). The
    // damp keys on the unsigned transaction, so an initiator superseding the
    // pending spend with a different transaction (delivered as an update under
    // the same image) is announced as the new request it is. CT_NEW means the
    // pool's image slot was empty when this revision arrived, i.e. a new
    // request by the pool's own definition: it is announced regardless of what
    // the damp remembers, so the decision does not depend on the order in
    // which a removal and a resubmission reach this thread.
    if (!m_psgt_toast_damp.ShouldToastRevision(currentPSGTPoolEntries(), revision_hex,
                                               /*first_revision=*/change_type == CT_NEW)) {
        return;
    }

    notificator->notify(
        Notificator::Information,
        tr("Multisig signature requested"),
        tr("A multisig transaction is waiting for your signature. Open the "
           "PSGT pool to review and sign it."));
}

void BitcoinGUI::dragEnterEvent(QDragEnterEvent *event)
{
    // Accept only URIs
    if(event->mimeData()->hasUrls())
        event->acceptProposedAction();
}

void BitcoinGUI::dropEvent(QDropEvent *event)
{
    if(event->mimeData()->hasUrls())
    {
        int nValidUrisFound = 0;
        QList<QUrl> uris = event->mimeData()->urls();
        for (const QUrl& uri : std::as_const(uris)) {
            if (sendCoinsPage->handleURI(uri.toString()))
                nValidUrisFound++;
        }

        // if valid URIs were found
        if (nValidUrisFound)
            gotoSendCoinsPage();
        else
            notificator->notify(Notificator::Warning, tr("URI handling"), tr("URI can not be parsed! This can be caused by an invalid Gridcoin address or malformed URI parameters."));
    }

    event->acceptProposedAction();
}

void BitcoinGUI::handleURI(QString strURI)
{
    // URI has to be valid
    if (sendCoinsPage->handleURI(strURI))
    {
        showNormalIfMinimized();
        gotoSendCoinsPage();
    }
    else
        notificator->notify(Notificator::Warning, tr("URI handling"), tr("URI can not be parsed! This can be caused by an invalid Gridcoin address or malformed URI parameters."));
}

void BitcoinGUI::setEncryptionStatus(int status)
{
    switch(status)
    {
    case WalletModel::Unencrypted:
        labelEncryptionIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_encryption_none_" + sSheet));
        labelEncryptionIcon->setToolTip(tr("Wallet is <b>not encrypted</b>!"));
        encryptWalletAction->setChecked(false);
        changePassphraseAction->setEnabled(false);
        // Autounlock stores the passphrase of an encrypted wallet.
        m_autounlock_action->setEnabled(false);
        unlockWalletAction->setVisible(false);
        lockWalletAction->setVisible(false);
        encryptWalletAction->setEnabled(true);
        break;
    case WalletModel::Unlocked:
    case WalletModel::UnlockedForStakingOnly:
    {
        // The status carries the scope now, so this paints from the value it
        // was handed. It used to make a SECOND call here at paint time, which
        // could disagree with the status that selected this arm: a relock
        // racing the queued delivery painted the wrong frame either way. One
        // read cannot disagree with itself.
        const bool staking_only = (status == WalletModel::UnlockedForStakingOnly);

        if (staking_only) {
            labelEncryptionIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_encryption_unlocked_" + sSheet));
        } else {
            labelEncryptionIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_encryption_none_" + sSheet));
        }

        labelEncryptionIcon->setToolTip(tr("Wallet is <b>encrypted</b> and currently %1 ").arg(staking_only ? tr("<b>unlocked for staking only</b>") :
                                                                                               tr("<b>unlocked</b>")));
        encryptWalletAction->setChecked(true);
        changePassphraseAction->setEnabled(true);
        m_autounlock_action->setEnabled(true);
        unlockWalletAction->setVisible(false);
        unlockWalletAction->setShortcut(QKeySequence());
        lockWalletAction->setVisible(true);
        lockWalletAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_7));
        encryptWalletAction->setEnabled(false);
        break;
    }
    case WalletModel::Locked:
        labelEncryptionIcon->setPixmap(GRC::ScaleStatusIcon(this, ":/icons/status_encryption_locked_" + sSheet));
        labelEncryptionIcon->setToolTip(tr("Wallet is <b>encrypted</b> and currently <b>locked</b>"));
        encryptWalletAction->setChecked(true);
        changePassphraseAction->setEnabled(true);
        m_autounlock_action->setEnabled(true);
        unlockWalletAction->setVisible(true);
        unlockWalletAction->setShortcut(QKeySequence(Qt::ALT | Qt::Key_7));
        lockWalletAction->setVisible(false);
        lockWalletAction->setShortcut(QKeySequence());
        encryptWalletAction->setEnabled(false);
        break;
    }
}

void BitcoinGUI::encryptWallet()
{
    if (!walletModel) return;

    AskPassphraseDialog dlg(AskPassphraseDialog::Encrypt, this);

    dlg.setModel(walletModel);
    // GuiIpcInfo::active is true only in the -multiprocess split build, where the
    // wallet lives in a separate core process; the dialog uses it to guide the
    // user to restart the core (this GUI closing would not) after encryption.
    dlg.setMultiprocess(m_ipc_info.active);
    dlg.exec();

    setEncryptionStatus(walletModel->getEncryptionStatus());
}

namespace {
//! One file named twice: the same path as written, or one file under two names.
bool SameBackupPath(const fs::path& a, const fs::path& b)
{
    if (a.lexically_normal() == b.lexically_normal()) return true;

    boost::system::error_code ec;
    const bool same = fs::equivalent(a, b, ec);

    return same && !ec;
}

//! Ask where to save one file of a backup, starting at \p suggestion. A destination
//! the guard refuses (interfaces::CheckDestination), or one already chosen for another
//! file of this backup, is explained and asked for again. False when the user cancels.
bool AskBackupDestination(QWidget* parent, const QString& title, QString suggestion, const QString& filter,
                          const std::vector<fs::path>& core_files, const fs::path& core_datadir,
                          const std::vector<fs::path>& taken, fs::path& dest)
{
    for (;;) {
        const QString chosen = QFileDialog::getSaveFileName(parent, title, suggestion, filter);

        if (chosen.isEmpty()) return false;

        const fs::path path = GUIUtil::qstringToBoostPath(chosen);
        std::string error;

        if (!interfaces::CheckDestination(path, core_files, core_datadir, error)) {
            GUIUtil::MakeCoreFileBox(QMessageBox::Warning, parent, title,
                                     QObject::tr("The backup cannot be saved there: %1").arg(QString::fromStdString(error)))
                ->exec();
        } else if (std::any_of(taken.begin(), taken.end(), [&path](const fs::path& t) { return SameBackupPath(path, t); })) {
            GUIUtil::MakeCoreFileBox(QMessageBox::Warning, parent, title,
                                     QObject::tr("%1 is already chosen for another file of this backup.").arg(chosen))
                ->exec();
        } else {
            dest = path;
            return true;
        }

        suggestion = chosen;
    }
}
} // namespace

void BitcoinGUI::backupWallet()
{
    if (!walletModel) return;

    // The core's own paths, as the core sees them, read now: the monolith fills
    // GuiIpcInfo before its wallet is loaded, so the wallet file is missing there.
    const interfaces::CorePaths core_paths = clientModel ? clientModel->node().getCorePaths() : m_ipc_info.core_paths;
    const std::vector<fs::path> core_files = BackupGuardFiles(core_paths);
    const fs::path core_datadir(core_paths.datadir);

    // Pass a full suggested path, not a bare directory. getSaveFileName treats its
    // dir argument as a starting *file* name when the directory does not exist,
    // so under Flatpak -- where the sandbox has no ~/Documents -- both dialogs
    // opened pre-filled with the name "Documents". On a native build the
    // directory does exist, so the effect is milder but still wrong: no filename
    // was ever suggested.
    const QString saveDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);

    // Suggest the names actually in use, taking only the filename component so a
    // configured path cannot leak into the suggestion. boostPathToQString keeps a
    // non-ASCII name, which a wallet or conf file is perfectly entitled to have.
    // writableLocation() returns empty when neither XDG_DOCUMENTS_DIR nor HOME is
    // set. Joining onto that would suggest "/wallet.dat" at the filesystem root,
    // so fall back to offering the bare name and letting the dialog choose where
    // to open.
    const auto suggest = [&saveDir](const std::string& core_path, const char* fallback) {
        const QString name = GUIUtil::boostPathToQString(core_path.empty() ? fs::path(fallback)
                                                                           : fs::path(core_path).filename());
        return saveDir.isEmpty() ? name : saveDir + "/" + name;
    };

    fs::path wallet_dest;

    if (!AskBackupDestination(this, tr("Backup Wallet"), suggest(core_paths.wallet_file, "wallet.dat"),
                              tr("Wallet Data (*.dat)"), core_files, core_datadir, {}, wallet_dest)) {
        return;
    }

    // When the core runs as another account, its configuration file holds the RPC
    // password and is the administrator's, and the core will not send it
    // (wallet::ConfigBackupPermitted). The settings file is backed up instead.
    const bool settings_instead = m_ipc_info.core_other_account;
    fs::path second_dest;

    if (settings_instead) {
        QMessageBox::information(this, tr("Backup Settings"),
                                 tr("The configuration file belongs to the administrator in this mode; the settings "
                                    "file is backed up instead."));

        if (!AskBackupDestination(this, tr("Backup Settings"),
                                  suggest(core_paths.settings_file, GRIDCOIN_SETTINGS_FILENAME),
                                  tr("Wallet Settings (*.json)"), core_files, core_datadir, {wallet_dest}, second_dest)) {
            return;
        }
    } else if (!AskBackupDestination(this, tr("Backup Config"), suggest(core_paths.config_file, GRIDCOIN_CONF_FILENAME),
                                     tr("Wallet Config (*.conf)"), core_files, core_datadir, {wallet_dest},
                                     second_dest)) {
        return;
    }

    const uint8_t items = static_cast<uint8_t>(interfaces::BackupItem::Wallet) |
                          static_cast<uint8_t>(settings_instead ? interfaces::BackupItem::Settings
                                                                : interfaces::BackupItem::Config);

    // One prompt at most. A locked wallet, or one unlocked for staking only, asks for
    // the passphrase and begins a Backup capability; an unencrypted or fully unlocked
    // one asks nothing and needs none. The core ends the capability before
    // beginBackup() returns and the source holds none, so the context has nothing
    // left to end when the backup is over.
    std::vector<interfaces::BackupEntryResult> results;
    std::string error;
    bool begun = false;

    {
        WalletModel::UnlockContext ctx(walletModel->requestUnlock(CapabilityKind::Backup));

        if (!ctx.isValid()) return;

        // beginBackup() makes the core copy the wallet and the second file before it
        // returns, which takes as long as the wallet is large. So it runs on the modal
        // worker under the progress dialog, with the downloads and the source's
        // destruction after it, and the window stays responsive meanwhile.
        WalletModel* const model = walletModel;

        begun = RunBackupWithProgress(
            this, tr("Backup Wallet"),
            [model, items](std::string& begin_error) { return model->beginBackup(items, begin_error); },
            {wallet_dest, second_dest}, results, error);
    }

    // The texts below carry what the core reported (an error, a note, a path), so they are shown as
    // plain text, never rendered as rich text.
    if (!begun) {
        GUIUtil::MakeCoreFileBox(QMessageBox::Warning, this, tr("Backup Failed"), QString::fromStdString(error))->exec();
        return;
    }

    bool failed = false;
    const QString text = BackupResultText(results, failed);

    if (failed) {
        GUIUtil::MakeCoreFileBox(QMessageBox::Warning, this, tr("Backup Failed"), text)->exec();
    } else {
        GUIUtil::MakeCoreFileBox(QMessageBox::Information, this, tr("Backup Wallet"), text)->exec();
    }
}

void BitcoinGUI::changePassphrase()
{
    AskPassphraseDialog dlg(AskPassphraseDialog::ChangePass, this);
    dlg.setModel(walletModel);
    dlg.exec();
}

bool BitcoinGUI::AutoUnlockActionVisible(bool multiprocess, const std::function<AutoUnlockStoreStatus()>& status)
{
    return multiprocess && status().supported;
}

void BitcoinGUI::autoUnlock()
{
    if (!walletModel) return;

    // Read again now: the file may have been stored or removed since the menu was built.
    const AutoUnlockStoreStatus status = walletModel->getAutoUnlockStatus();
    const QString title = tr("Autounlock for staking");

    // A status that could not be read says why in its problem.
    if (!status.supported) {
        GUIUtil::MakeCoreFileBox(QMessageBox::Warning, this, title,
                                 status.problem.empty()
                                     ? tr("Autounlock setup is not available on this platform.")
                                     : tr("The autounlock status could not be read: %1")
                                           .arg(QString::fromStdString(status.problem)))
            ->exec();
        return;
    }

    AskPassphraseDialog::Mode mode = AskPassphraseDialog::SetupAutoUnlock;

    // Already set up: turn it off, or store the passphrase again, as after the core
    // refused the file it found.
    if (status.configured) {
        QString text = tr("Autounlock for staking is set up. The passphrase is stored in %1.")
                           .arg(QString::fromStdString(status.location));

        if (!status.problem.empty()) {
            text += "\n\n" + tr("The core would not use it: %1").arg(QString::fromStdString(status.problem));
        }

        QMessageBox box(QMessageBox::Question, title, text, QMessageBox::Cancel, this);
        box.setTextFormat(Qt::PlainText);
        QPushButton* const turn_off = box.addButton(tr("Turn off..."), QMessageBox::DestructiveRole);
        QPushButton* const store_again = box.addButton(tr("Store again..."), QMessageBox::AcceptRole);
        box.setDefaultButton(QMessageBox::Cancel);
        box.exec();

        if (box.clickedButton() == turn_off) {
            mode = AskPassphraseDialog::ClearAutoUnlock;
        } else if (box.clickedButton() != store_again) {
            return;
        }
    }

    AskPassphraseDialog dlg(mode, this);
    dlg.setModel(walletModel);
    dlg.setAutoUnlockStatus(status);
    dlg.exec();

    // Turning autounlock off locks the wallet.
    setEncryptionStatus(walletModel->getEncryptionStatus());
}

void BitcoinGUI::unlockWallet()
{
    if(!walletModel)
        return;
    // The Unlock BUTTON. A directive, so it offers the staking-only choice and
    // what the user picks outlives this dialog. Only shown while locked.
    if(walletModel->getEncryptionStatus() == WalletModel::Locked)
    {
        AskPassphraseDialog dlg(AskPassphraseDialog::UnlockStaking, this);
        dlg.setModel(walletModel);
        dlg.exec();
    }
}

void BitcoinGUI::unlockWalletForOperation(CapabilityKind kind)
{
    if(!walletModel)
        return;

    // One question whatever the wallet's state: the passphrase begins a
    // capability for this operation, on a locked wallet and on one unlocked
    // for staking alike, and widens nothing. So an unlock that expires while
    // the prompt is open makes no difference to what is asked. On success the
    // dialog tells the model, which hands the capability to the operation.
    AskPassphraseDialog dlg(AskPassphraseDialog::Elevate, this);
    dlg.setModel(walletModel);
    dlg.setCapabilityKind(kind);
    dlg.exec();
}

void BitcoinGUI::lockWallet()
{
    if(!walletModel)
        return;

    walletModel->setWalletLocked(true);
}

void BitcoinGUI::showNormalIfMinimized(bool fToggleHidden)
{
    if(!clientModel)
        return;

    // activateWindow() (sometimes) helps with keyboard focus on Windows
    if (isHidden())
    {
        show();
        activateWindow();
    }
    else if (isMinimized())
    {
        showNormal();
        activateWindow();
    }
    else if (GUIUtil::isObscured(this))
    {
        raise();
        activateWindow();
    }
    else if(fToggleHidden)
        hide();
}

QString BitcoinGUI::GetEstimatedStakingFrequency(unsigned int nEstimateTime)
{
    QString text;

    if (!nEstimateTime)
    {
        text = tr("not available");

        return text;
    }

    // Start with 1/yr
    double frequency = 3600.0 * 24.0 * 365.0 / nEstimateTime;
    QString unit = tr("year");

    if (frequency >= 12.0 /* times per year */)
    {
        frequency /= 12.0;
        unit = tr("month");

        if (frequency >= 30.0 /* times per month */)
        {
            frequency /= 30.0;
            unit = tr("day");

            if (frequency >= 24.0 /* times per day */)
            {
                frequency /= 24.0;
                unit = tr("hour");
            }
        }
    }

    text = tr("%1 times per %2").arg(QString(RoundToString(frequency, 2).c_str()),
                                     unit);

    return text;
}

void BitcoinGUI::updateStakingIcon(
    bool staking,
    double net_weight,
    double coin_weight,
    double etts_days)
{
    GUILogPrint(GUILogCategory::MISC, "BitcoinGUI::updateStakingIcon()");

    if (staking)
    {
        setStatusIcon(labelStakingIcon, m_staking_icon, ":/icons/status_staking_yes");
    }
    else if (coin_weight == 0.0)
    {
        setStatusIcon(labelStakingIcon, m_staking_icon, ":/icons/status_staking_problem");
    }
    else
    {
        setStatusIcon(labelStakingIcon, m_staking_icon, ":/icons/status_staking_no");
    }

    labelStakingIcon->setToolTip(StakingToolTip(staking,
                                                net_weight,
                                                coin_weight,
                                                etts_days,
                                                isPrivacyModeActivated(),
                                                clientModel->getMinerWarnings()));
}

QString BitcoinGUI::StakingToolTip(
    bool staking,
    double net_weight,
    double coin_weight,
    unsigned int etts_seconds,
    bool masked,
    const QString& warnings)
{
    // Mask values shows "#.##" for the coin weight on the overview page. The
    // staking estimate is computed from the wallet's stakeable balance, so it
    // is masked along with the coin weight. The network weight is not wallet
    // data and stays visible.
    const QString mask = QStringLiteral("#.##");

    if (staking)
    {
        return tr("Staking.<br>Your weight is %1<br>Network weight is %2<br><b>Estimated</b> staking frequency is %3.")
            .arg(masked ? mask : QString::number(coin_weight, 'f', 0),
                 QString::number(net_weight, 'f', 0),
                 masked ? mask : GetEstimatedStakingFrequency(etts_seconds));
    }
    else if (coin_weight == 0.0)
    {
        return tr("Unable to stake: %1")
            .arg(warnings);
    }
    else
    {
        return tr("Not staking currently: %1, <b>Estimated</b> staking frequency is %2.")
            .arg(warnings,
                 masked ? mask : GetEstimatedStakingFrequency(etts_seconds));
    }
}


void BitcoinGUI::updateScraperIcon(int scraperEventtype, int status)
{
    GUILogPrint(GUILogCategory::MISC, "BitcoinGUI::updateScraperIcon()");

    // Value snapshot through the node interface; the scraper cache lock is
    // taken node-side and never held here.
    const interfaces::ScraperConvergenceSnapshot snapshot = clientModel->getScraperConvergenceSnapshot();

    int64_t nConvergenceTime = snapshot.time;

    QString qsExcludedProjects;
    QString qsIncludedScrapers;
    QString qsExcludedScrapers;
    QString qsScrapersNotPublishing;

    bool bDisplayScrapers = false;

    // Note that the translation macro tr is applied in the setToolTip call below.
    // If the convergence cache has excluded projects...
    if (!snapshot.excluded_projects.empty())
    {
        qsExcludedProjects = QString(((std::string)boost::algorithm::join(snapshot.excluded_projects, ", ")).c_str());
    }
    else
    {
        qsExcludedProjects = tr("none");
    }

    // If scraper logging category is turned on then show scrapers in tooltip...
    if (GUILog::WillLogCategory(GUILogCategory::SCRAPER))
    {
        bDisplayScrapers = true;

        // No need to include "none" for included scrapers, because if no scrapers there will not be a convergence.
        qsIncludedScrapers = QString(((std::string)boost::algorithm::join(snapshot.included_scrapers, ", ")).c_str());

        if (!snapshot.excluded_scrapers.empty())
        {
            qsExcludedScrapers = QString(((std::string)boost::algorithm::join(snapshot.excluded_scrapers, ", ")).c_str());
        }
        else
        {
            qsExcludedScrapers = tr("none");
        }

        if (!snapshot.scrapers_not_publishing.empty())
        {
            qsScrapersNotPublishing = QString(((std::string)boost::algorithm::join(snapshot.scrapers_not_publishing, ", ")).c_str());
        }
        else
        {
            qsScrapersNotPublishing = tr("none");
        }
    }

    if (scraperEventtype == (int)scrapereventtypes::OutOfSync && status == CT_UPDATING)
    {
        setStatusIcon(labelScraperIcon, m_scraper_icon, ":/icons/status_scraper_waiting");
        labelScraperIcon->setToolTip(tr("Scraper: waiting on wallet to sync."));
    }
    else if (scraperEventtype == (int)scrapereventtypes::Sleep && status == CT_NEW)
    {
        setStatusIcon(labelScraperIcon, m_scraper_icon, ":/icons/status_scraper_inactive");
        labelScraperIcon->setToolTip(tr("Scraper: superblock not needed - inactive."));
    }
    else if (scraperEventtype == (int)scrapereventtypes::Stats && (status == CT_NEW || status == CT_UPDATED || status == CT_UPDATING))
    {
        setStatusIcon(labelScraperIcon, m_scraper_icon, ":/icons/status_scraper_waiting");
        labelScraperIcon->setToolTip(tr("Scraper: downloading and processing stats."));
    }
    else if ((scraperEventtype == (int)scrapereventtypes::Convergence  || scraperEventtype == (int)scrapereventtypes::SBContract)
             && (status == CT_NEW || status == CT_UPDATED) && nConvergenceTime)
    {
        setStatusIcon(labelScraperIcon, m_scraper_icon, ":/icons/status_scraper_ok");

        if (bDisplayScrapers)
        {
            labelScraperIcon->setToolTip(tr("Scraper: Convergence achieved, date/time %1 UTC. \n"
                                            "Project(s) excluded: %2. \n"
                                            "Scrapers included: %3. \n"
                                            "Scraper(s) excluded: %4. \n"
                                            "Scraper(s) not publishing: %5.")
                                         .arg(QString(DateTimeStrFormat("%x %H:%M:%S", nConvergenceTime).c_str()),
                                              qsExcludedProjects,
                                              qsIncludedScrapers,
                                              qsExcludedScrapers,
                                              qsScrapersNotPublishing));
        }
        else
        {
            labelScraperIcon->setToolTip(tr("Scraper: Convergence achieved, date/time %1 UTC. \n"
                                            " Project(s) excluded: %2.")
                                         .arg(QString(DateTimeStrFormat("%x %H:%M:%S", nConvergenceTime).c_str()),
                                              qsExcludedProjects));
        }
    }
    else if ((scraperEventtype == (int)scrapereventtypes::Convergence  || scraperEventtype == (int)scrapereventtypes::SBContract)
             && status == CT_DELETED)
    {
        setStatusIcon(labelScraperIcon, m_scraper_icon, ":/icons/status_scraper_no_convergence");
        labelScraperIcon->setToolTip(tr("Scraper: No convergence able to be achieved. Will retry in a few minutes."));
    }

}

void BitcoinGUI::updateBeaconIcon()
{
    GUILogPrint(GUILogCategory::MISC, "BitcoinGUI::updateBeaconIcon()");

    // Every sibling slot null-checks its model (see OverviewPage). This one is
    // additionally driven by a window-parented timer, so it can still be reached
    // after setResearcherModel(nullptr) has detached the model.
    if (!researcherModel) {
        return;
    }

    if (researcherModel->configuredForNoncruncherMode()
        || researcherModel->detectedPoolMode())
    {
        labelBeaconIcon->hide();
        return;
    }

    labelBeaconIcon->show();
    labelBeaconIcon->setPixmap(GRC::ScaleStatusIcon(this, researcherModel->getBeaconStatusIcon()));

    if (researcherModel->hasPendingBeacon()) {
        labelBeaconIcon->setToolTip(tr("CPID: %1\n"
                                       "Time left to activate: %2\n"
                                       "%3")
                                    .arg(researcherModel->formatCpid(),
                                         researcherModel->formatTimeToPendingBeaconExpiration(),
                                         researcherModel->formatBeaconStatus()));
    } else if (researcherModel->beaconExpired()) {
        labelBeaconIcon->setToolTip(tr("CPID: %1\n"
                                       "Beacon age: %2\n"
                                       "Current beacon expired!\n"
                                       "%3")
                                    .arg(researcherModel->formatCpid(),
                                         researcherModel->formatBeaconAge(),
                                         researcherModel->formatBeaconStatus()));
    } else if (researcherModel->hasActiveBeacon()) {
        labelBeaconIcon->setToolTip(tr("CPID: %1\n"
                                       "Beacon age: %2\n"
                                       "Expires: %3\n"
                                       "%4")
                                    .arg(researcherModel->formatCpid(),
                                         researcherModel->formatBeaconAge(),
                                         researcherModel->formatTimeToBeaconExpiration(),
                                         researcherModel->formatBeaconStatus()));
    } else {
        labelBeaconIcon->setToolTip(researcherModel->formatBeaconStatus());
    }
}

void BitcoinGUI::updateCurrentPollTitle()
{
    if (!votingModel) {
        return;
    }

    // While polls are unavailable the title is not read; say why it is not
    // there. Once available, an empty title means there is no current poll.
    overviewPage->setCurrentPollTitle(votingModel->available()
        ? votingModel->getCurrentPollTitle()
        : tr("Available once the wallet is in sync"));
}

void BitcoinGUI::handleNewPoll()
{
    if (!clientModel || !clientModel->getOptionsModel()) {
        return;
    }

    if (!clientModel->getOptionsModel()->getDisablePollNotifications()) {
        notificator->notify(
            Notificator::Information,
            tr("New Poll"),
            tr("A new poll is available. Open Gridcoin to vote."));
    }

    if (!votingModel) {
        return;
    }

    updateCurrentPollTitle();
}

//!
//! \brief BitcoinGUI::extracted. Helper function to avoid container detach on range loop warning.
//! \param expiring_polls
//! \param notification
//!
void BitcoinGUI::extracted(QStringList& expiring_polls, QString& notification)
{
    for (const auto& expiring_poll : expiring_polls) {
        notification += expiring_poll + "\n";
    }
}

void BitcoinGUI::handleExpiredPoll()
{
    if (!clientModel) {
        return;
    }

    if (!clientModel->getOptionsModel()) {
        return;
    }

    if (!votingModel) {
        return;
    }

    // Only do if in sync (polls and votes wait for the sync, VotingModel::available()).
    if (votingModel->available() && votingPage->getActiveTab()) {

        // First refresh the active poll tab and underlying table
        votingPage->getActiveTab()->refresh();

        if (!clientModel->getOptionsModel()->getDisablePollNotifications()) {
            QStringList expiring_polls = votingModel->getExpiringPollsNotNotified();

            if (!expiring_polls.isEmpty()) {
                QString notification = tr("The following poll(s) are about to expire:\n");

                extracted(expiring_polls, notification);

                notification += tr("Open Gridcoin to vote.");

                notificator->notify(
                    Notificator::Information,
                    tr("Poll(s) about to expire"),
                    notification);
            }
        }
    }

    updateCurrentPollTitle();
}

// -----------------------------------------------------------------------------
// Class: ToolbarButtonIconFilter
// -----------------------------------------------------------------------------

ToolbarButtonIconFilter::ToolbarButtonIconFilter(
    QObject* parent,
    QIcon resting_icon,
    QIcon hover_icon)
    : QObject(parent)
    , m_resting_icon(std::move(resting_icon))
    , m_hover_icon(std::move(hover_icon))
{
}

void ToolbarButtonIconFilter::apply(
    QObject* parent,
    QAction* tool_action,
    QWidget* tool_button,
    const int icon_size,
    const QString& base_icon_path)
{
    const QPixmap inactive_pixmap = QIcon(base_icon_path).pixmap(icon_size, icon_size);
    const QPixmap active_pixmap = QIcon(base_icon_path + "_active").pixmap(icon_size, icon_size);

    QIcon hover_icon(active_pixmap);
    QIcon resting_icon;
    resting_icon.addPixmap(inactive_pixmap, QIcon::Normal, QIcon::Off);
    resting_icon.addPixmap(active_pixmap, QIcon::Normal, QIcon::On);

    tool_action->setIcon(resting_icon);
    tool_button->installEventFilter(new ToolbarButtonIconFilter(
        parent,
        std::move(resting_icon),
        std::move(hover_icon)));
}

bool ToolbarButtonIconFilter::eventFilter(QObject* target, QEvent* event)
{
    QToolButton* button = qobject_cast<QToolButton*>(target);

    if (!button || button->isChecked()) {
        return false;
    }

    if (event->type() == QEvent::Enter) {
        button->setIcon(m_hover_icon);
        return true;
    }

    if (event->type() == QEvent::Leave) {
        button->setIcon(m_resting_icon);
        return true;
    }

    return false;
}
