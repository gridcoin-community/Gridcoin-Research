// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "shellmenutests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "securityfakes.h"
#include "settingsadaptertests.h"
#include "windowtestutil.h"

#include <clientversion.h>
#include <qt/guiipcinfo.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/mainwindowkeeper.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/securityadapter.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletbackup.h>
#include <qt/quick/walletsummary.h>
#include <qt/test/modelfakes.h>
#include <qt/walletmodel.h>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QEvent>
#include <QFile>
#include <QGenericArgument>
#include <QGuiApplication>
#include <QIODevice>
#include <QIcon>
#include <QImage>
#include <QList>
#include <QMetaMethod>
#include <QMetaObject>
#include <QPixmap>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <QWindow>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class QQuickMouseEvent;

//! The Widgets front end's pictures, which GuiMain registers in the program.
//! Outside any namespace: Q_INIT_RESOURCE declares the resource's initialiser
//! where it is used.
static void InitBitcoinImages()
{
    Q_INIT_RESOURCE(bitcoin);
}

namespace {

using namespace std::chrono_literals;
using qml_test::Child;
using qml_test::Click;
using qml_test::Enabled;
using qml_test::EvaluateIn;
using qml_test::PumpUntil;
using qml_test::Text;
using qml_test::Visible;

constexpr auto WAIT_BOUND{5s};
constexpr int WAIT_BOUND_MS{5000};

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! The carried root with its models and its main window.
struct Bench {
    Bench() : harness(std::make_unique<qml_test::SecurityFakeWallet>()), fe(ROOT_URL, qml_test::CountingCallbacks(disconnects)) {}

    //! `native`: with the menu bar of macOS, whatever this platform is.
    //! `wait`: returns once the wallet's lock state has been read.
    bool start(bool native, bool wait = true)
    {
        if (!qml_test::Preamble(fe, harness)) return false;
        shell().setMacCloseRule(false);
        if (!fe.rootObject()->setProperty("nativeMenuBar", native) || !main()) return false;
        return !wait || PumpUntil([this] { return fe.provider().walletSummary().encryptionStatusKnown(); }, WAIT_BOUND);
    }

    ShellAdapter& shell() { return fe.provider().shell(); }
    QQuickWindow* main() { return qml_test::MainWindow(fe); }
    qml_test::SecurityFakeWallet& wallet() { return static_cast<qml_test::SecurityFakeWallet&>(harness.wallet()); }
    //! The view on show: the name of its file.
    QString page()
    {
        QObject* const loader = qml_test::Child(main(), "viewLoader");
        return loader ? loader->property("source").toUrl().fileName() : QString();
    }
    //! Gives the wallet a lock state.
    bool setStatus(WalletModel::EncryptionStatus status)
    {
        wallet().setLockState(status != WalletModel::Unencrypted, status == WalletModel::Locked,
                              status == WalletModel::UnlockedForStakingOnly);
        emit harness.wallet_model.encryptionStatusChanged(status);
        return PumpUntil([&] { return int(fe.provider().walletSummary().encryptionStatus()) == int(status); }, WAIT_BOUND);
    }
    //! Tells the front end of a node with peers and a tip a minute old. Out of
    //! sync, the send page asks first.
    bool sync()
    {
        const int64_t now =
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        harness.node.m_node_count = 8;
        harness.pushTip(100, now - 60);
        emit harness.client.numConnectionsChanged(8);
        emit harness.client.numBlocksChanged(100, 100);
        return PumpUntil([this] { return fe.provider().clientStatus().inSync(); }, WAIT_BOUND);
    }
    bool activateMain()
    {
        main()->requestActivate();
        return QTest::qWaitForWindowActive(main(), WAIT_BOUND_MS);
    }

    qml_test::NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap{qml_test::ReapPool};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    qml_test::ScopeExit detach{[this] { fe.detachModels(); }};
};

//! Records the addresses of one scheme that the program opens, in place of the
//! desktop.
struct Opened {
    explicit Opened(const char* scheme_name) : scheme(QString::fromLatin1(scheme_name))
    {
        QDesktopServices::setUrlHandler(scheme, &recorder, "open");
    }
    ~Opened() { QDesktopServices::unsetUrlHandler(scheme); }
    Opened(const Opened&) = delete;
    Opened& operator=(const Opened&) = delete;

    QString scheme;
    UrlRecorder recorder;
};

//! Every entry of the menu bar of macOS, a line each: its menu, its text and
//! its role. A separator is left out.
QStringList NativeEntries(QObject* root, QString& error)
{
    const QVariant lines = EvaluateIn(root, QStringLiteral(
        "(function() {"
        "    const roles = {};"
        "    roles[MenuItem.NoRole] = 'none';"
        "    roles[MenuItem.QuitRole] = 'quit';"
        "    roles[MenuItem.PreferencesRole] = 'preferences';"
        "    roles[MenuItem.AboutRole] = 'about';"
        "    const lines = [];"
        "    const menus = nativeMenuBarLoader.item.menus;"
        "    for (let m = 0; m < menus.length; ++m) {"
        "        const items = menus[m].items;"
        "        for (let i = 0; i < items.length; ++i) {"
        "            if (items[i].separator) continue;"
        "            lines.push(menus[m].title + '/' + items[i].text + ' ' + (roles[items[i].role] || 'other'));"
        "        }"
        "    }"
        "    return lines.join('|');"
        "})()"), error);
    return lines.toString().split(QLatin1Char('|'));
}

//! The texts of the tray menu's entries, without the separators; with
//! `enabled_only`, of those that a user can choose.
QStringList TrayEntries(QObject* root, bool enabled_only = false)
{
    QString error;
    const QVariant lines = EvaluateIn(root, QStringLiteral(
        "(function(enabledOnly) {"
        "    const texts = [];"
        "    const items = trayIcon.menu.items;"
        "    for (let i = 0; i < items.length; ++i) {"
        "        if (!items[i].separator && (items[i].enabled || !enabledOnly)) texts.push(items[i].text);"
        "    }"
        "    return texts.join('|');"
        "})(%1)").arg(enabled_only ? QStringLiteral("true") : QStringLiteral("false")), error);
    if (!error.isEmpty()) return {error};
    return lines.toString().split(QLatin1Char('|'), Qt::SkipEmptyParts);
}

//! Chooses the tray menu's entry with this text, if a user could.
bool ChooseInTray(QObject* root, const char* text)
{
    QString error;
    const QVariant chosen = EvaluateIn(root, QStringLiteral(
        "(function(text) {"
        "    const items = trayIcon.menu.items;"
        "    for (let i = 0; i < items.length; ++i) {"
        "        if (items[i].text !== text || !items[i].enabled) continue;"
        "        items[i].triggered();"
        "        return true;"
        "    }"
        "    return false;"
        "})('%1')").arg(QString::fromLatin1(text)), error);
    if (!error.isEmpty()) qWarning("%s", qPrintable(error));
    return error.isEmpty() && chosen.toBool();
}

//! One entry of the window's menu: the titles of its menus and its text, with a
//! slash between them, and its item.
struct Entry {
    QString path;
    QObject* item;
};

//! Every entry at or under `menu`, in the menu's order. A separator is left out.
std::vector<Entry> Entries(QObject* menu, const QString& prefix = QString())
{
    std::vector<Entry> entries;
    const int count = menu ? menu->property("count").toInt() : 0;
    for (int i = 0; i < count; ++i) {
        QQuickItem* item = nullptr;
        QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, i));
        if (!item) continue;
        if (QObject* const sub_menu = item->property("subMenu").value<QObject*>()) {
            const QString title = sub_menu->property("title").toString();
            for (const Entry& entry : Entries(sub_menu, prefix + title + QLatin1Char('/'))) entries.push_back(entry);
        } else if (item->property("text").isValid()) {
            entries.push_back({prefix + Text(item), item});
        }
    }
    return entries;
}

QStringList Paths(const std::vector<Entry>& entries)
{
    QStringList paths;
    for (const Entry& entry : entries) paths << entry.path;
    return paths;
}

QObject* EntryAt(QObject* menu, const char* path)
{
    for (const Entry& entry : Entries(menu)) {
        if (entry.path == QLatin1String(path)) return entry.item;
    }
    return nullptr;
}

//! Runs an entry's action, which a click on the entry runs, if a user could.
bool Trigger(QObject* item)
{
    QObject* const action = item ? item->property("action").value<QObject*>() : nullptr;
    return Enabled(item) && action && QMetaObject::invokeMethod(action, "trigger");
}

//! The one visible window that has a child named `name`, or null, also when
//! there are more.
QQuickWindow* VisibleWindowWith(const char* name)
{
    QQuickWindow* found = nullptr;
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        // The main window is an ancestor of the windows it opened.
        if (!window->isVisible() || window->objectName() == QLatin1String("mainWindow") || !Child(window, name)) continue;
        if (found) return nullptr;
        found = qobject_cast<QQuickWindow*>(window);
    }
    return found;
}

//! The visible window named `name`, or null.
QQuickWindow* VisibleWindow(const char* name)
{
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        if (window->isVisible() && window->objectName() == QLatin1String(name)) return qobject_cast<QQuickWindow*>(window);
    }
    return nullptr;
}

//! Clicks a mouse area by emitting the signal its handler is on, which reads no
//! event.
bool ClickArea(QObject* area, const char* signal = "clicked(QQuickMouseEvent*)")
{
    if (!area) return false;
    const int index = area->metaObject()->indexOfSignal(signal);
    if (index < 0) return false;
    QQuickMouseEvent* no_event = nullptr;
    return area->metaObject()->method(index).invoke(area, Qt::DirectConnection,
                                                    QGenericArgument("QQuickMouseEvent*", &no_event));
}

//! Clicks the centre of an item with a real mouse press and release.
bool MouseClick(QQuickItem* item)
{
    if (!item || !item->window()) return false;
    const QPointF centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QTest::mouseClick(item->window(), Qt::LeftButton, Qt::NoModifier, centre.toPoint());
    return true;
}

//! A picture as it is drawn; null when it cannot be loaded.
QImage Drawn(const QPixmap& pixmap)
{
    return pixmap.toImage().convertToFormat(QImage::Format_ARGB32);
}

//! The program's icon, as its windows show it.
QImage ProgramIcon()
{
    const QIcon icon = QGuiApplication::windowIcon();
    const QList<QSize> sizes = icon.availableSizes();
    return sizes.isEmpty() ? QImage() : Drawn(icon.pixmap(sizes.first(), 1.0));
}

} // namespace

void QmlShellMenuTests::cleanup()
{
    QVERIFY(qml_test::g_rethrown.empty());
    QVERIFY(qml_test::g_failed.empty());
}

// Each link opens its own address, and a number that names no page none.
void QmlShellMenuTests::linksOpenTheirPages()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    Opened web("https");
    const QString explorer = QStringLiteral("https://www.gridcoinstats.eu/block#pk_campaign=GridcoinWallet&pk_kwd=") +
                             QString::fromStdString(FormatFullVersion());
    const struct {
        const char* link;
        QString address;
    } links[] = {
        {"shellActions.blockExplorer.trigger()", explorer},
        {"shellActions.exchange.trigger()", QStringLiteral("https://gridcoin.us/exchange.htm#GridcoinWallet")},
        {"shellActions.boincStatistics.trigger()",
         QStringLiteral("https://boincstats.com/en/stats/-1/team/detail/118094994/overview")},
        {"shellActions.chat.trigger()", QStringLiteral("https://gridcoin.us/contact.htm#GridcoinWallet")},
        {"shellActions.website.trigger()", QStringLiteral("https://www.gridcoin.us#GridcoinWallet")},
        {"shellActions.wiki.trigger()", QStringLiteral("https://gridcoin.us/wiki/")},
        {"shellActions.faq.trigger()", QStringLiteral("https://gridcoin.us/wiki/faq.html")},
        {"shellActions.guides.trigger()", QStringLiteral("https://gridcoin.us/guides/")},
        {"Shell.openLink(Shell.Boinc)", QStringLiteral("https://boinc.berkeley.edu")},
    };
    QString error;
    for (const auto& [link, address] : links) {
        web.recorder.m_opened.clear();
        EvaluateIn(b.fe.rootObject(), QString::fromLatin1(link), error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(web.recorder.m_opened == QList<QUrl>{QUrl(address)}, link);
    }
    // The two logos.
    const struct {
        const char* name;
        QString address;
    } logos[] = {{"gridcoinLogo", QStringLiteral("https://www.gridcoin.us#GridcoinWallet")},
                 {"boincLogo", QStringLiteral("https://boinc.berkeley.edu")}};
    for (const auto& [name, address] : logos) {
        web.recorder.m_opened.clear();
        QVERIFY2(ClickArea(Child(b.main(), name)), name);
        QVERIFY2(web.recorder.m_opened == QList<QUrl>{QUrl(address)}, name);
    }

    web.recorder.m_opened.clear();
    qml_test::LogCapture log;
    QVERIFY(!b.shell().openLink(static_cast<ShellAdapter::Link>(ShellAdapter::Guides + 1)));
    QVERIFY(web.recorder.m_opened.isEmpty());
    QCOMPARE(log.count("could not be opened"), 1);
}

// The menu bar of macOS: every entry with its role, so that Qt moves none
// because of its text, and the window it needs brought back. It replaces the
// menu button.
void QmlShellMenuTests::nativeBarHasEveryEntry()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/true), "the root did not load");
    QString error;
    const QStringList entries = NativeEntries(b.fe.rootObject(), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(entries, (QStringList{
        QStringLiteral("&File/&Back Up Wallet and Settings... none"),
        QStringLiteral("&File/&Reset blockchain data none"),
        QStringLiteral("&File/E&xit quit"),
        QStringLiteral("&Settings/&Encrypt Wallet... none"),
        QStringLiteral("&Settings/&Change Passphrase... none"),
        QStringLiteral("&Settings/&Unlock Wallet... none"),
        QStringLiteral("&Settings/&Lock Wallet none"),
        QStringLiteral("&Settings/&Options... preferences"),
        QStringLiteral("&Settings/Open config &file... none"),
        QStringLiteral("&Settings/&Mask values none"),
        QStringLiteral("&Community/&Block Explorer none"),
        QStringLiteral("&Community/&Exchange none"),
        QStringLiteral("&Community/&BOINC none"),
        QStringLiteral("&Community/&GRC Chat Room none"),
        QStringLiteral("&Community/&Web Site none"),
        QStringLiteral("&Help/Gridcoin &Wiki none"),
        QStringLiteral("&Help/&FAQ none"),
        QStringLiteral("&Help/&Guides none"),
        QStringLiteral("&Help/&Debug window none"),
        QStringLiteral("&Help/&About Gridcoin about"),
    }));
    QObject* const button = Child(b.main(), "menuButton");
    QVERIFY(button);
    QVERIFY2(!Visible(button), "the menu bar did not replace the menu button");

    // Options shows its page in the main window, which is brought back first.
    b.main()->hide();
    EvaluateIn(b.fe.rootObject(), QStringLiteral(
        "(function() {"
        "    const items = nativeMenuBarLoader.item.menus[1].items;"
        "    for (let i = 0; i < items.length; ++i) if (items[i].role === MenuItem.PreferencesRole) items[i].triggered();"
        "})()"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(b.main()->isVisible(), "Options did not bring the main window back");
    QCOMPARE(b.page(), QStringLiteral("SettingsView.qml"));

    // The check mark follows the setting.
    WalletSummary& summary = b.fe.provider().walletSummary();
    const bool masked = summary.maskValues();
    EvaluateIn(b.fe.rootObject(), QStringLiteral("shellActions.maskValues.trigger()"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(summary.maskValues(), !masked);
    QCOMPARE(EvaluateIn(b.fe.rootObject(), QStringLiteral("shellActions.maskValues.checked"), error).toBool(), !masked);
    summary.setMaskValues(masked);
    QCOMPARE(EvaluateIn(b.fe.rootObject(), QStringLiteral("shellActions.maskValues.checked"), error).toBool(), masked);
}

// While a prompt is open inside the main window, Options and the debug window
// wait: the page behind the prompt stays.
void QmlShellMenuTests::nativeBarWaitsForAPrompt()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/true), "the root did not load");
    QVERIFY(!b.fe.provider().clientStatus().inSync());
    QObject* const prompt = Child(b.main(), "outOfSyncPrompt");
    QVERIFY(prompt);
    const auto run = [&b](const char* script) {
        QString error;
        EvaluateIn(b.fe.rootObject(), QString::fromLatin1(script), error);
        return error.isEmpty();
    };
    QVERIFY(run("mainWindow.navigate('SendView.qml')"));
    QVERIFY(PumpUntil([&] { return Visible(prompt); }, WAIT_BOUND));
    QVERIFY(run("shellActions.options.trigger()"));
    QCOMPARE(b.page(), QStringLiteral("OverviewView.qml"));
    QVERIFY(run("shellActions.debugWindow.trigger()"));
    QVERIFY(!VisibleWindowWith("debugTabRow"));

    // The control: both work once it is answered.
    QVERIFY(Click(Child(prompt, "promptNo")));
    QVERIFY(PumpUntil([&] { return !Visible(prompt); }, WAIT_BOUND));
    QVERIFY(run("shellActions.debugWindow.trigger()"));
    QVERIFY(VisibleWindowWith("debugTabRow"));
    QVERIFY(run("shellActions.options.trigger()"));
    QCOMPARE(b.page(), QStringLiteral("SettingsView.qml"));
}

// Off macOS there is a button and no menu bar. A click opens the menu and the
// next one closes it, Escape closes it too, and an entry takes a click.
void QmlShellMenuTests::menuButtonOpensTheMenu()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QObject* const loader = Child(b.fe.rootObject(), "nativeMenuBarLoader");
    QVERIFY(loader);
    QVERIFY2(!loader->property("item").value<QObject*>(), "the menu bar of macOS was made as well");
    auto* const button = qobject_cast<QQuickItem*>(Child(b.main(), "menuButton"));
    QObject* const menu = Child(b.main(), "appMenu");
    QVERIFY(button);
    QVERIFY(menu);
    QVERIFY(Visible(button));
    QCOMPARE(Text(Child(button, "menuButtonToolTip")), QStringLiteral("Open menu."));

    // The offscreen platform makes the window one pixel wide.
    b.main()->resize(b.main()->minimumSize());
    QVERIFY(PumpUntil([&] { return b.main()->contentItem()->width() == b.main()->minimumWidth(); }, WAIT_BOUND));
    QVERIFY(QTest::qWaitForWindowExposed(b.main(), WAIT_BOUND_MS));
    b.main()->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(b.main(), WAIT_BOUND_MS));
    const auto opened = [&] { return menu->property("opened").toBool(); };
    const auto closed = [&] { return !Visible(menu); };

    QVERIFY(closed());
    QVERIFY(MouseClick(button));
    QVERIFY2(PumpUntil(opened, WAIT_BOUND), "a click on the button did not open the menu");
    QVERIFY(MouseClick(button));
    QVERIFY2(PumpUntil(closed, WAIT_BOUND), "a second click on the button did not close the menu");
    QVERIFY(MouseClick(button));
    QVERIFY(PumpUntil(opened, WAIT_BOUND));
    qml_test::Press(b.main(), Qt::Key_Escape);
    QVERIFY2(PumpUntil(closed, WAIT_BOUND), "Escape did not close the menu");

    QVERIFY(MouseClick(button));
    QVERIFY(PumpUntil(opened, WAIT_BOUND));
    WalletBackup& backup = b.fe.provider().walletBackup();
    QSignalSpy form(&backup, &WalletBackup::formRequested);
    // Past the frame that lays the entries out.
    qml_test::PumpFor(100ms);
    QVERIFY(MouseClick(qobject_cast<QQuickItem*>(EntryAt(menu, "&Back Up Wallet and Settings..."))));
    QVERIFY2(PumpUntil([&] { return form.count() == 1; }, WAIT_BOUND), "a click on an entry did not run it");
    QVERIFY(PumpUntil(closed, WAIT_BOUND));
    QVERIFY(backup.cancel(form.at(0).at(0).toULongLong()));
}

// The menu holds the entries of the table and no other, in each state of the
// wallet, and each one does what it says.
void QmlShellMenuTests::everyEntryHasItsEffect()
{
    qml_test::Watchdog watchdog("everyEntryHasItsEffect");
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QObject* const menu = Child(b.main(), "appMenu");
    QVERIFY(menu);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString config = dir.filePath(QStringLiteral("core.conf"));
    QFile file(config);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();
    GuiIpcInfo info;
    info.core_paths.config_file = config.toStdString();
    b.fe.setIpcConnectionInfo(info);

    Opened web("https");
    Opened local("file");
    SecurityAdapter& security = b.fe.provider().security();
    WalletBackup& backup = b.fe.provider().walletBackup();
    WalletSummary& summary = b.fe.provider().walletSummary();
    QSignalSpy requested(&security, &SecurityAdapter::passphraseRequested);
    QSignalSpy form(&backup, &WalletBackup::formRequested);
    const bool masked = summary.maskValues();
    b.shell().setWindowOptions(false, false, /*confirm_on_close=*/false);

    const auto prompts = [&](SecurityAdapter::Op op) {
        return [&, op] {
            if (!PumpUntil([&] { return requested.count() == 1; }, WAIT_BOUND)) return false;
            const QList<QVariant> prompt = requested.takeFirst();
            return prompt.at(1).value<SecurityAdapter::Op>() == op && security.cancel(prompt.at(0).toULongLong()) &&
                   PumpUntil([] { return !VisibleWindow("passphraseWindow"); }, WAIT_BOUND);
        };
    };
    // Which address each link opens is linksOpenTheirPages()'s.
    const auto browses = [&] { return web.recorder.m_opened.size() == 1 && !web.recorder.m_opened.takeFirst().isEmpty(); };
    const auto backs_up = [&] {
        return PumpUntil([&] { return form.count() == 1; }, WAIT_BOUND) && backup.cancel(form.at(0).at(0).toULongLong()) &&
               PumpUntil([] { return !VisibleWindow("backupWindow"); }, WAIT_BOUND);
    };
    // ConfirmResetWindow's answers are QmlResetTests'.
    const auto asks_reset = [&] {
        return Click(Child(VisibleWindow("confirmResetWindow"), "confirmResetNo")) && b.fe.quits == 0 &&
               PumpUntil([] { return !VisibleWindow("confirmResetWindow"); }, WAIT_BOUND);
    };
    const auto locks = [&] { return PumpUntil([&] { return b.wallet().lockCalls() == 1; }, WAIT_BOUND); };
    const auto shows_options = [&] { return b.page() == QLatin1String("SettingsView.qml"); };
    const auto opens_config = [&] { return local.recorder.m_opened == QList<QUrl>{QUrl::fromLocalFile(config)}; };
    const auto masks = [&] {
        QObject* const item = EntryAt(menu, "&Settings/&Mask values");
        return summary.maskValues() != masked && item && item->property("checked").toBool() != masked;
    };
    const auto debugs = [&] {
        QQuickWindow* const window = VisibleWindowWith("debugTabRow");
        return window && window->close();
    };
    const auto tells_about = [&] {
        auto* const window = qobject_cast<QQuickWindow*>(b.fe.rootObject()->property("aboutWindow").value<QObject*>());
        return window && window->isVisible() && window->close();
    };
    const auto exits = [&] { return b.fe.quits == 1; };

    const struct {
        const char* path;
        std::vector<WalletModel::EncryptionStatus> states; //!< Those that offer it; empty for all.
        WalletModel::EncryptionStatus state;               //!< The one it is run in.
        std::function<bool()> effect;
    } table[] = {
        {"&Back Up Wallet and Settings...", {}, WalletModel::Locked, backs_up},
        {"&Reset blockchain data", {}, WalletModel::Locked, asks_reset},
        {"&Settings/&Encrypt Wallet...", {}, WalletModel::Unencrypted, prompts(SecurityAdapter::Encrypt)},
        {"&Settings/&Change Passphrase...", {}, WalletModel::Locked, prompts(SecurityAdapter::ChangePassphrase)},
        {"&Settings/&Unlock Wallet...", {WalletModel::Locked}, WalletModel::Locked, prompts(SecurityAdapter::UnlockStaking)},
        {"&Settings/&Lock Wallet", {WalletModel::Unlocked, WalletModel::UnlockedForStakingOnly}, WalletModel::Unlocked, locks},
        {"&Settings/&Options...", {}, WalletModel::Locked, shows_options},
        {"&Settings/Open config &file...", {}, WalletModel::Locked, opens_config},
        {"&Settings/&Mask values", {}, WalletModel::Locked, masks},
        {"&Community/&Block Explorer", {}, WalletModel::Locked, browses},
        {"&Community/&Exchange", {}, WalletModel::Locked, browses},
        {"&Community/&BOINC", {}, WalletModel::Locked, browses},
        {"&Community/&GRC Chat Room", {}, WalletModel::Locked, browses},
        {"&Community/&Web Site", {}, WalletModel::Locked, browses},
        {"&Help/Gridcoin &Wiki", {}, WalletModel::Locked, browses},
        {"&Help/&FAQ", {}, WalletModel::Locked, browses},
        {"&Help/&Guides", {}, WalletModel::Locked, browses},
        {"&Help/&Debug window", {}, WalletModel::Locked, debugs},
        {"&Help/&About Gridcoin", {}, WalletModel::Locked, tells_about},
        {"E&xit", {}, WalletModel::Locked, exits},
    };

    for (const WalletModel::EncryptionStatus status :
         {WalletModel::Unencrypted, WalletModel::Locked, WalletModel::Unlocked, WalletModel::UnlockedForStakingOnly}) {
        QStringList expected;
        for (const auto& row : table) {
            bool offered = row.states.empty();
            for (const WalletModel::EncryptionStatus state : row.states) offered = offered || state == status;
            if (offered) expected << QString::fromLatin1(row.path);
        }
        QVERIFY(b.setStatus(status));
        QVERIFY(PumpUntil([&] { return Entries(menu).size() == size_t(expected.size()); }, WAIT_BOUND));
        QCOMPARE(Paths(Entries(menu)), expected);
    }
    for (const auto& row : table) {
        QVERIFY(b.setStatus(row.state));
        QVERIFY2(PumpUntil([&] { return Enabled(EntryAt(menu, row.path)); }, WAIT_BOUND), row.path);
        QVERIFY2(Trigger(EntryAt(menu, row.path)), row.path);
        QVERIFY2(row.effect(), row.path);
    }
}

// Encrypt, Unlock, Lock, Change Passphrase and Back Up are offered as the
// wallet's state allows, and none of them while it is not known.
void QmlShellMenuTests::entriesFollowTheWallet()
{
    qml_test::Watchdog watchdog("entriesFollowTheWallet");
    qt_test::FakeLatch read_latch;
    Bench b;
    b.wallet().m_read_latch = &read_latch;
    qml_test::ScopeExit open_latch([&] {
        read_latch.open = true;
        b.wallet().m_read_latch = nullptr;
    });
    QVERIFY2(b.start(/*native=*/false, /*wait=*/false), "the root did not load");
    QObject* const menu = Child(b.main(), "appMenu");
    QVERIFY(menu);
    // The enabled ones of the five.
    const auto offered = [menu] {
        QStringList texts;
        for (const char* path : {"&Back Up Wallet and Settings...", "&Settings/&Encrypt Wallet...",
                                 "&Settings/&Change Passphrase...", "&Settings/&Unlock Wallet...", "&Settings/&Lock Wallet"}) {
            QObject* const item = EntryAt(menu, path);
            if (Enabled(item)) texts << Text(item);
        }
        return texts.join(QLatin1Char('|'));
    };
    // The first entry that is dimmed while enabled, or not dimmed while disabled.
    const auto wronglyShown = [menu] {
        for (const Entry& entry : Entries(menu)) {
            if ((entry.item->property("opacity").toReal() < 1) == Enabled(entry.item)) return entry.path;
        }
        return QString();
    };
    QVERIFY(!b.fe.provider().walletSummary().encryptionStatusKnown());
    QCOMPARE(offered(), QString());
    QCOMPARE(wronglyShown(), QString());
    QVERIFY(!EntryAt(menu, "&Settings/&Unlock Wallet..."));
    QVERIFY(!EntryAt(menu, "&Settings/&Lock Wallet"));
    read_latch.open = true;
    QVERIFY(PumpUntil([&] { return b.fe.provider().walletSummary().encryptionStatusKnown(); }, WAIT_BOUND));

    const struct {
        WalletModel::EncryptionStatus status;
        const char* texts;
    } states[] = {
        {WalletModel::Unencrypted, "&Back Up Wallet and Settings...|&Encrypt Wallet..."},
        {WalletModel::Locked, "&Back Up Wallet and Settings...|&Change Passphrase...|&Unlock Wallet..."},
        {WalletModel::Unlocked, "&Back Up Wallet and Settings...|&Change Passphrase...|&Lock Wallet"},
        {WalletModel::UnlockedForStakingOnly, "&Back Up Wallet and Settings...|&Change Passphrase...|&Lock Wallet"},
    };
    for (const auto& [status, texts] : states) {
        QVERIFY(b.setStatus(status));
        const QString expected = QString::fromLatin1(texts);
        QVERIFY2(PumpUntil([&] { return offered() == expected; }, WAIT_BOUND), qPrintable(offered()));
        QCOMPARE(wronglyShown(), QString());
    }
}

// The entry of the blockchain reset is off until the main window has been shown,
// and for good in a split build, where its text says why: whole in both menus.
void QmlShellMenuTests::resetEntryInASplitBuild()
{
    const QString plain = QStringLiteral("&Reset blockchain data");
    const QString split = QStringLiteral("&Reset blockchain data (not available in multiprocess mode)");
    for (const bool native : {false, true}) {
        Bench b;
        QVERIFY2(b.start(native), "the root did not load");
        QObject* const menu = Child(b.main(), "appMenu");
        QVERIFY(menu);
        // The entry's text, with a mark when a user can choose it.
        const auto entry = [&] {
            if (native) {
                QString error;
                const QString found = EvaluateIn(b.fe.rootObject(), QStringLiteral(
                    "(function() {"
                    "    const items = nativeMenuBarLoader.item.menus[0].items;"
                    "    for (let i = 0; i < items.length; ++i) {"
                    "        if (items[i].text.startsWith('&Reset')) return items[i].text + (items[i].enabled ? ' on' : '');"
                    "    }"
                    "    return '';"
                    "})()"), error).toString();
                return error.isEmpty() ? found : error;
            }
            for (const Entry& found : Entries(menu)) {
                if (found.path.startsWith(QLatin1String("&Reset"))) {
                    return found.path + (Enabled(found.item) ? QStringLiteral(" on") : QString());
                }
            }
            return QString();
        };
        QCOMPARE(entry(), plain + QStringLiteral(" on"));
        b.shell().setShown(false);
        QCOMPARE(entry(), plain);
        b.shell().setShown(true);

        GuiIpcInfo info;
        info.active = true;
        b.fe.setIpcConnectionInfo(info);
        QCOMPARE(entry(), split);
        if (native) continue;

        // The offscreen platform makes the window one pixel wide.
        b.main()->resize(b.main()->minimumSize());
        QVERIFY(PumpUntil([&] { return b.main()->contentItem()->width() == b.main()->minimumWidth(); }, WAIT_BOUND));
        QVERIFY(QMetaObject::invokeMethod(menu, "open"));
        QVERIFY(PumpUntil([menu] { return menu->property("opened").toBool(); }, WAIT_BOUND));
        QObject* const item = EntryAt(menu, qPrintable(split));
        QVERIFY(item);
        const auto fits = [item] { return item->property("width").toReal() >= item->property("implicitWidth").toReal(); };
        QVERIFY(item->property("implicitWidth").toReal() > 0);
        QVERIFY2(PumpUntil(fits, WAIT_BOUND), "the menu cuts the reason off");
    }
}

// The question about a blockchain reset waits for what is open: a prompt inside
// the main window, such as a send's confirmation, and a modal window. Neither is
// closed or answered by the entry.
void QmlShellMenuTests::resetEntryWaitsForWhatIsOpen()
{
    qml_test::Watchdog watchdog("resetEntryWaitsForWhatIsOpen");
    Bench b;
    QVERIFY2(b.start(/*native=*/true), "the root did not load");
    QSignalSpy asked(&b.shell(), &ShellAdapter::resetConfirmationRequested);
    const auto choose = [&b] {
        QString error;
        EvaluateIn(b.fe.rootObject(), QStringLiteral("shellActions.resetBlockchain.trigger()"), error);
        return error.isEmpty();
    };

    const struct {
        const char* prompt;
        std::function<void()> open;
    } prompts[] = {
        {"sendConfirmPrompt", [&b] {
            emit b.fe.provider().sendAdapter().sendConfirmationRequested(1, QStringLiteral("title"), QStringLiteral("text"));
        }},
        {"outOfSyncPrompt", [&b] {
            QString error;
            EvaluateIn(b.fe.rootObject(), QStringLiteral("mainWindow.navigate('SendView.qml')"), error);
        }},
    };
    for (const auto& [name, open] : prompts) {
        QObject* const prompt = Child(b.main(), name);
        QVERIFY2(prompt, name);
        open();
        QVERIFY2(PumpUntil([&] { return Visible(prompt); }, WAIT_BOUND), name);
        // The window comes back, with the prompt that has to be answered.
        b.main()->hide();
        QVERIFY(choose());
        QVERIFY2(b.main()->isVisible(), name);
        QVERIFY2(Visible(prompt), name);
        QCOMPARE(asked.count(), 0);
        QVERIFY(Click(Child(prompt, "promptNo")));
        QVERIFY2(PumpUntil([&] { return !Visible(prompt); }, WAIT_BOUND), name);
    }

    b.shell().notifyCoreMessage(QStringLiteral("caption"), QStringLiteral("message"), /*modal=*/true);
    QVERIFY(PumpUntil([] { return QGuiApplication::modalWindow() != nullptr; }, WAIT_BOUND));
    const QPointer<QWindow> modal = QGuiApplication::modalWindow();
    QVERIFY(choose());
    QCOMPARE(asked.count(), 0);
    QVERIFY(modal && modal->isVisible());
    QVERIFY(modal->close());
    QVERIFY(PumpUntil([] { return !QGuiApplication::modalWindow(); }, WAIT_BOUND));

    // The control: with nothing open it asks, once, above the window it brings
    // back.
    b.main()->hide();
    QVERIFY(choose());
    QVERIFY(b.main()->isVisible());
    const QPointer<QQuickWindow> question = VisibleWindow("confirmResetWindow");
    QVERIFY(question);
    QVERIFY(choose());
    QCOMPARE(asked.count(), 1);
    QCOMPARE(VisibleWindow("confirmResetWindow"), question.data());
    QCOMPARE(b.fe.quits, 0);
}

// Whatever asks for the debug window gets the one that is open, on the tab it
// names. A closed one is forgotten, also before it is deleted.
void QmlShellMenuTests::oneDebugWindow()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    const auto tab = [] {
        QObject* const row = Child(VisibleWindowWith("debugTabRow"), "debugTabRow");
        return row ? row->property("currentTab").toString() : QString();
    };
    QVERIFY(ClickArea(Child(b.main(), "connectionIcon")));
    const QPointer<QQuickWindow> window = VisibleWindowWith("debugTabRow");
    QVERIFY(window);
    QCOMPARE(tab(), QStringLiteral("peers"));

    // The menu's entry.
    QObject* const menu = Child(b.main(), "appMenu");
    const auto raised = [&] {
        return PumpUntil([&] { return QGuiApplication::focusWindow() == window.data(); }, WAIT_BOUND);
    };
    b.main()->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(b.main(), WAIT_BOUND_MS));
    QVERIFY(Trigger(EntryAt(menu, "&Help/&Debug window")));
    QVERIFY2(VisibleWindowWith("debugTabRow") == window.data(), "a second request opened a second window");
    QCOMPARE(tab(), QStringLiteral("information"));
    QVERIFY2(raised(), "a second request did not raise the window");

    // The footer again, after a click on a tab and with the window minimized.
    QVERIFY(ClickArea(Child(window, "trafficTab")));
    QCOMPARE(tab(), QStringLiteral("traffic"));
    window->showMinimized();
    QVERIFY(ClickArea(Child(b.main(), "connectionIcon")));
    QVERIFY(VisibleWindowWith("debugTabRow") == window.data());
    QCOMPARE(tab(), QStringLiteral("peers"));
    QVERIFY2(!(window->windowStates() & Qt::WindowMinimized), "a request left the window minimized");

    // The button of the settings screen.
    QVERIFY(Trigger(EntryAt(menu, "&Settings/&Options...")));
    QVERIFY(PumpUntil([&] { return Child(b.main(), "debugConsoleButton") != nullptr; }, WAIT_BOUND));
    QVERIFY(ClickArea(Child(b.main(), "debugConsoleButton"), "pressed(QQuickMouseEvent*)"));
    QVERIFY(VisibleWindowWith("debugTabRow") == window.data());
    QCOMPARE(tab(), QStringLiteral("information"));

    // Closed. The main window forgets it before it is deleted, which is later:
    // a request in between must not show the closed one.
    const QMetaObject* const main_meta = b.main()->metaObject();
    QSignalSpy forgotten(b.main(), main_meta->method(main_meta->indexOfSignal("debugWindowChanged()")));
    QVERIFY(forgotten.isValid());
    qsizetype forgotten_when_deleted = -1;
    const QObject context;
    connect(window.data(), &QObject::destroyed, &context, [&] { forgotten_when_deleted = forgotten.count(); });
    QVERIFY(window->close());
    qml_test::PumpFor(50ms);
    QVERIFY(ClickArea(Child(b.main(), "connectionIcon")));
    const QPointer<QQuickWindow> next = VisibleWindowWith("debugTabRow");
    QVERIFY(next);
    QVERIFY2(next != window, "the closed window was shown again");
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY2(!window, "the closed window was not destroyed");
    QVERIFY2(forgotten_when_deleted > 0, "the main window still held the closed window when it was deleted");
    QVERIFY(next && next->isVisible());
}

// Alt+1 to Alt+6 open the pages in the tab menu's order, and move its highlight.
void QmlShellMenuTests::altDigitsOpenPages()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QVERIFY(b.sync());
    QObject* const list = Child(b.main(), "menuList");
    QVERIFY(list);

    // Overview is on show at the start, so its turn comes last.
    const struct {
        Qt::Key key;
        const char* page;
    } keys[] = {{Qt::Key_2, "SendView.qml"},      {Qt::Key_3, "ReceiveView.qml"}, {Qt::Key_4, "HistoryView.qml"},
                {Qt::Key_5, "FavoritesView.qml"}, {Qt::Key_6, "PollView.qml"},    {Qt::Key_1, "OverviewView.qml"}};
    for (const auto& [key, page] : keys) {
        QVERIFY(b.activateMain());
        qml_test::Press(b.main(), key, Qt::AltModifier);
        QCOMPARE(b.page(), QString::fromLatin1(page));
        QCOMPARE(list->property("currentIndex").toInt(), int(key) - int(Qt::Key_1));
    }
}

// Alt+2 goes the way of a click on Send: it asks first while out of sync, and
// no key opens another page behind the question.
void QmlShellMenuTests::altTwoAsksWhenOutOfSync()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QVERIFY(!b.fe.provider().clientStatus().inSync());
    QObject* const prompt = Child(b.main(), "outOfSyncPrompt");
    QVERIFY(prompt);
    QVERIFY(b.activateMain());
    qml_test::Press(b.main(), Qt::Key_2, Qt::AltModifier);
    QVERIFY2(PumpUntil([&] { return Visible(prompt); }, WAIT_BOUND), "Alt+2 did not ask");
    QCOMPARE(b.page(), QStringLiteral("OverviewView.qml"));
    // The question is a popup inside the main window, and holds the keys back.
    qml_test::Press(b.main(), Qt::Key_4, Qt::AltModifier);
    QCOMPARE(b.page(), QStringLiteral("OverviewView.qml"));
}

// With confirm-on-close on, Ctrl+Q and the menu's Exit each ask, once, and
// nothing quits before the answer.
void QmlShellMenuTests::exitAsksOnce()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    b.shell().setWindowOptions(false, false, /*confirm_on_close=*/true);
    qml_test::CloseSignals seen(b.shell());
    QObject* const menu = Child(b.main(), "appMenu");
    const struct {
        const char* name;
        std::function<void()> ask;
    } ways[] = {{"Ctrl+Q", [&] { qml_test::Press(b.main(), Qt::Key_Q, Qt::ControlModifier); }},
                {"Exit", [&] { Trigger(EntryAt(menu, "E&xit")); }}};
    for (const auto& [name, ask] : ways) {
        QVERIFY(b.activateMain());
        ask();
        QVERIFY2(VisibleWindow("confirmExitWindow"), name);
        QCOMPARE(seen.take(), QStringLiteral("ask"));
        QCOMPARE(b.fe.quits, 0);
        QVERIFY(Click(Child(VisibleWindow("confirmExitWindow"), "confirmExitNo")));
        QCOMPARE(seen.take(), QStringLiteral("closed"));
        QVERIFY(PumpUntil([] { return !VisibleWindow("confirmExitWindow"); }, WAIT_BOUND));
        QCOMPARE(b.fe.quits, 0);
    }
    b.shell().setWindowOptions(false, false, /*confirm_on_close=*/false);
    QVERIFY(b.activateMain());
    qml_test::Press(b.main(), Qt::Key_Q, Qt::ControlModifier);
    QCOMPARE(b.fe.quits, 1);
}

// The keys are the main window's: while a modal window has the focus they do
// nothing.
void QmlShellMenuTests::noShortcutUnderAModalWindow()
{
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    b.shell().notifyCoreMessage(QStringLiteral("caption"), QStringLiteral("message"), /*modal=*/true);
    QVERIFY(PumpUntil([] {
        return QGuiApplication::modalWindow() && QGuiApplication::focusWindow() == QGuiApplication::modalWindow();
    }, WAIT_BOUND));
    const QPointer<QWindow> modal = QGuiApplication::modalWindow();
    qml_test::Press(modal, Qt::Key_4, Qt::AltModifier);
    QCOMPARE(b.page(), QStringLiteral("OverviewView.qml"));
    qml_test::Press(modal, Qt::Key_Q, Qt::ControlModifier);
    QCOMPARE(b.fe.quits, 0);
    QVERIFY(modal && modal->isVisible());

    // The control: they work again once it is closed.
    QVERIFY(modal->close());
    QVERIFY(PumpUntil([] { return !QGuiApplication::modalWindow(); }, WAIT_BOUND));
    QVERIFY(b.activateMain());
    qml_test::Press(b.main(), Qt::Key_4, Qt::AltModifier);
    QCOMPARE(b.page(), QStringLiteral("HistoryView.qml"));
    qml_test::Press(b.main(), Qt::Key_Q, Qt::ControlModifier);
    QCOMPARE(b.fe.quits, 1);
}

// A click on the tray icon and the Show / Hide entry do the same: they hide a
// window that is on top, and show, restore or raise any other. While a modal
// window is open they never hide it.
void QmlShellMenuTests::trayClickTogglesTheWindow()
{
    qml_test::Watchdog watchdog("trayClickTogglesTheWindow");
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QObject* const root = b.fe.rootObject();
    QWindow other;
    other.setGeometry(0, 0, 100, 100);
    // Which window is on top is the test's to say.
    bool covered = false;
    b.fe.windowKeeper().setTopLevelProbe([&](const QPoint&) -> QWindow* { return covered ? &other : b.main(); });

    const auto click = [root] {
        QString error;
        EvaluateIn(root, QStringLiteral("trayIcon.activated(SystemTrayIcon.Trigger)"), error);
        return error.isEmpty();
    };
    const auto choose = [root] { return ChooseInTray(root, "&Show / Hide"); };
    const auto active = [&] {
        return PumpUntil([&] { return b.main()->isVisible() && QGuiApplication::focusWindow() == b.main(); }, WAIT_BOUND);
    };
    const struct {
        const char* name;
        std::function<bool()> act;
    } ways[] = {{"click", click}, {"entry", choose}};
    for (const auto& way : ways) {
        QVERIFY(b.activateMain());
        QVERIFY2(way.act(), way.name);
        QVERIFY2(!b.main()->isVisible(), way.name);
        QVERIFY2(!(b.main()->windowStates() & Qt::WindowMinimized), way.name);
        QVERIFY2(way.act(), way.name);
        QVERIFY2(active(), way.name);

        b.main()->showMinimized();
        QVERIFY(PumpUntil([&] { return b.main()->visibility() == QWindow::Minimized; }, WAIT_BOUND));
        QVERIFY2(way.act(), way.name);
        QVERIFY2(PumpUntil([&] { return b.main()->visibility() == QWindow::Windowed; }, WAIT_BOUND), way.name);

        covered = true;
        other.show();
        other.requestActivate();
        QVERIFY(PumpUntil([&] { return QGuiApplication::focusWindow() == &other; }, WAIT_BOUND));
        QVERIFY2(way.act(), way.name);
        QVERIFY2(active(), way.name);
        covered = false;
        other.hide();

        b.shell().notifyCoreMessage(QStringLiteral("caption"), QStringLiteral("message"), /*modal=*/true);
        QVERIFY(PumpUntil([] { return QGuiApplication::modalWindow() != nullptr; }, WAIT_BOUND));
        const QPointer<QWindow> modal = QGuiApplication::modalWindow();
        QVERIFY2(way.act(), way.name);
        QVERIFY2(b.main()->isVisible(), way.name);
        QVERIFY2(PumpUntil([&] { return modal && QGuiApplication::focusWindow() == modal.data(); }, WAIT_BOUND), way.name);
        QVERIFY(modal->close());
        QVERIFY(PumpUntil([] { return !QGuiApplication::modalWindow(); }, WAIT_BOUND));
    }

    // On macOS a click opens the menu too, and never hides the window.
    QVERIFY(root->setProperty("nativeMenuBar", true));
    QVERIFY(click());
    QVERIFY2(b.main()->isVisible(), "a click that opens the menu hid the window");
    QVERIFY(choose());
    QVERIFY(!b.main()->isVisible());
}

// Each entry of the tray but Show / Hide and Exit brings the main window back before it does
// its work: a hidden one, and one that is behind another window.
void QmlShellMenuTests::trayEntriesShowTheWindowFirst()
{
    qml_test::Watchdog watchdog("trayEntriesShowTheWindowFirst");
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QVERIFY(b.sync());
    QObject* const root = b.fe.rootObject();
    const QStringList all{QStringLiteral("&Show / Hide"), QStringLiteral("&Send"), QStringLiteral("&Receive"),
                          QStringLiteral("&Options..."), QStringLiteral("&Debug window"), QStringLiteral("E&xit")};
    QCOMPARE(TrayEntries(root), all);
    QCOMPARE(TrayEntries(root, /*enabled_only=*/true), all);
    b.shell().setShown(false);
    QCOMPARE(TrayEntries(root, /*enabled_only=*/true), QStringList());
    b.shell().setShown(true);

    QObject* const list = Child(b.main(), "menuList");
    QVERIFY(list);
    QWindow other;
    other.setGeometry(0, 0, 100, 100);
    other.show();
    const struct {
        const char* text;
        const char* page;
        int index; //!< Of the page's entry in the tab menu.
    } pages[] = {{"&Send", "SendView.qml", 1}, {"&Receive", "ReceiveView.qml", 2}, {"&Options...", "SettingsView.qml", 6}};
    for (const bool hidden : {true, false}) {
        for (const auto& [text, page, index] : pages) {
            if (hidden) b.main()->hide();
            other.requestActivate();
            QVERIFY(PumpUntil([&] { return QGuiApplication::focusWindow() == &other; }, WAIT_BOUND));
            QVERIFY2(ChooseInTray(root, text), text);
            QVERIFY2(b.main()->isVisible(), text);
            QVERIFY2(PumpUntil([&] { return QGuiApplication::focusWindow() == b.main(); }, WAIT_BOUND), text);
            QCOMPARE(b.page(), QString::fromLatin1(page));
            QCOMPARE(list->property("currentIndex").toInt(), index);
        }
    }

    // The debug window ends above the main window.
    b.main()->hide();
    QVERIFY(ChooseInTray(root, "&Debug window"));
    QVERIFY(b.main()->isVisible());
    const QPointer<QQuickWindow> debug = VisibleWindowWith("debugTabRow");
    QVERIFY(debug);
    QVERIFY(PumpUntil([&] { return QGuiApplication::focusWindow() == debug.data(); }, WAIT_BOUND));

    // Exit asks for the quit and shows nothing.
    b.shell().setWindowOptions(false, false, /*confirm_on_close=*/false);
    b.main()->hide();
    QVERIFY(ChooseInTray(root, "E&xit"));
    QCOMPARE(b.fe.quits, 1);
    QVERIFY2(!b.main()->isVisible(), "Exit showed the main window");
}

// Under a prompt inside the main window, Send, Receive, Options and Debug window
// only show it. The button's menu is no prompt: it closes, and the page changes.
void QmlShellMenuTests::trayEntryUnderAPrompt()
{
    qml_test::Watchdog watchdog("trayEntryUnderAPrompt");
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QVERIFY(!b.fe.provider().clientStatus().inSync());
    QObject* const root = b.fe.rootObject();
    QObject* const list = Child(b.main(), "menuList");
    QObject* const prompt = Child(b.main(), "outOfSyncPrompt");
    QObject* const menu = Child(b.main(), "appMenu");
    QVERIFY(list);
    QVERIFY(prompt);
    QVERIFY(menu);

    // Send asks first, with its entry of the tab menu highlighted already.
    QVERIFY(ChooseInTray(root, "&Send"));
    QVERIFY(PumpUntil([&] { return Visible(prompt); }, WAIT_BOUND));
    for (const char* text : {"&Receive", "&Options...", "&Debug window"}) {
        b.main()->hide();
        QVERIFY2(ChooseInTray(root, text), text);
        QVERIFY2(b.main()->isVisible(), text);
        QVERIFY2(PumpUntil([&] { return QGuiApplication::focusWindow() == b.main(); }, WAIT_BOUND), text);
        QCOMPARE(b.page(), QStringLiteral("OverviewView.qml"));
        QCOMPARE(list->property("currentIndex").toInt(), 1);
        QVERIFY2(Visible(prompt), text);
        QVERIFY2(!VisibleWindowWith("debugTabRow"), text);
    }
    QVERIFY(Click(Child(prompt, "promptYes")));
    QVERIFY(PumpUntil([&] { return b.page() == QLatin1String("SendView.qml"); }, WAIT_BOUND));
    QCOMPARE(list->property("currentIndex").toInt(), 1);
    QVERIFY(PumpUntil([&] { return !Visible(prompt); }, WAIT_BOUND));

    // The button's menu, and then Options from that menu: it closes itself as
    // well, after the page change has closed it.
    const auto opens = [menu] {
        return QMetaObject::invokeMethod(menu, "open") &&
               PumpUntil([menu] { return menu->property("opened").toBool(); }, WAIT_BOUND);
    };
    const auto closes = [menu] { return PumpUntil([menu] { return !Visible(menu); }, WAIT_BOUND); };
    // The offscreen platform makes the window one pixel wide.
    b.main()->resize(b.main()->minimumSize());
    QVERIFY(PumpUntil([&] { return b.main()->contentItem()->width() == b.main()->minimumWidth(); }, WAIT_BOUND));
    QVERIFY(opens());
    QVERIFY(ChooseInTray(root, "&Receive"));
    QCOMPARE(b.page(), QStringLiteral("ReceiveView.qml"));
    QVERIFY2(closes(), "the button's menu stayed open over the new page");
    QVERIFY(opens());
    auto* const options = qobject_cast<QQuickItem*>(EntryAt(menu, "&Settings/&Options..."));
    QVERIFY(options);
    QObject* const settings = options->property("menu").value<QObject*>();
    QVERIFY(settings && QMetaObject::invokeMethod(settings, "open"));
    QVERIFY(PumpUntil([settings] { return settings->property("opened").toBool(); }, WAIT_BOUND));
    // Past the frame that lays the entries out.
    qml_test::PumpFor(100ms);
    QVERIFY(MouseClick(options));
    QCOMPARE(b.page(), QStringLiteral("SettingsView.qml"));
    QVERIFY(closes());
    QVERIFY2(opens(), "the menu did not open again");

    // Exit is not held back by a prompt.
    b.shell().setWindowOptions(false, false, /*confirm_on_close=*/false);
    QVERIFY(ChooseInTray(root, "&Send"));
    QVERIFY(PumpUntil([&] { return Visible(prompt); }, WAIT_BOUND));
    QVERIFY(ChooseInTray(root, "E&xit"));
    QCOMPARE(b.fe.quits, 1);
}

// While a modal window is open, Send, Receive, Options and Debug window show the
// main window, below it, and do nothing else.
void QmlShellMenuTests::trayEntryUnderAModalWindow()
{
    qml_test::Watchdog watchdog("trayEntryUnderAModalWindow");
    Bench b;
    QVERIFY2(b.start(/*native=*/false), "the root did not load");
    QVERIFY(b.sync());
    QObject* const root = b.fe.rootObject();
    b.shell().notifyCoreMessage(QStringLiteral("caption"), QStringLiteral("message"), /*modal=*/true);
    QVERIFY(PumpUntil([] {
        return QGuiApplication::modalWindow() && QGuiApplication::focusWindow() == QGuiApplication::modalWindow();
    }, WAIT_BOUND));
    const QPointer<QWindow> modal = QGuiApplication::modalWindow();
    for (const char* text : {"&Send", "&Receive", "&Options...", "&Debug window"}) {
        b.main()->hide();
        QVERIFY2(ChooseInTray(root, text), text);
        QVERIFY2(b.main()->isVisible(), text);
        qml_test::PumpFor(50ms);
        QVERIFY2(modal && QGuiApplication::focusWindow() == modal.data(), text);
        QCOMPARE(b.page(), QStringLiteral("OverviewView.qml"));
        QVERIFY2(!VisibleWindowWith("debugTabRow"), text);
    }

    // The control: Send opens its page once the modal window is closed.
    QVERIFY(modal->close());
    QVERIFY(PumpUntil([] { return !QGuiApplication::modalWindow(); }, WAIT_BOUND));
    QVERIFY(ChooseInTray(root, "&Send"));
    QCOMPARE(b.page(), QStringLiteral("SendView.qml"));
}

// The tray and the program have the testnet picture on testnet, and the tray's
// tooltip names it. The network is learned after the main window is shown;
// until then, as on mainnet, they have the plain ones.
void QmlShellMenuTests::testnetHasItsIcon()
{
    qml_test::Watchdog watchdog("testnetHasItsIcon");
    InitBitcoinImages();
    const qml_test::ScopeExit restore([old = QGuiApplication::windowIcon()] { QGuiApplication::setWindowIcon(old); });
    const QImage plain = Drawn(QPixmap(QStringLiteral(":/images/gridcoin")));
    const QImage testnet = Drawn(QPixmap(QStringLiteral(":/images/gridcoin_testnet")));
    QVERIFY(!plain.isNull());
    QVERIFY(!testnet.isNull());
    QVERIFY(plain != testnet);

    Bench b;
    b.harness.node.m_testnet = true;
    QVERIFY2(b.start(/*native=*/false, /*wait=*/false), "the root did not load");
    const auto of_tray = [&b](const char* expression) {
        QString error;
        const QString value = EvaluateIn(b.fe.rootObject(), QString::fromLatin1(expression), error).toString();
        return error.isEmpty() ? value : error;
    };
    const auto tray_icon = [&of_tray] {
        return Drawn(QPixmap(QLatin1Char(':') + QUrl(of_tray("trayIcon.icon.source.toString()")).path()));
    };

    QVERIFY(!b.fe.provider().clientStatus().isTestNet());
    QCOMPARE(of_tray("trayIcon.tooltip"), QStringLiteral("Gridcoin client"));
    QVERIFY(tray_icon() == plain);
#ifndef Q_OS_MACOS
    QVERIFY(ProgramIcon() == plain);
#endif

    QVERIFY(PumpUntil([&] { return b.fe.provider().clientStatus().isTestNet(); }, WAIT_BOUND));
    QCOMPARE(of_tray("trayIcon.tooltip"), QStringLiteral("Gridcoin client [testnet]"));
    QVERIFY(tray_icon() == testnet);
#ifndef Q_OS_MACOS
    QVERIFY(ProgramIcon() == testnet);
#endif
}
