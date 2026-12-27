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
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletsummary.h>

#include <QDesktopServices>
#include <QList>
#include <QMetaObject>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <chrono>
#include <memory>

namespace {

using namespace std::chrono_literals;
using qml_test::EvaluateIn;
using qml_test::PumpUntil;

constexpr auto WAIT_BOUND{5s};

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
