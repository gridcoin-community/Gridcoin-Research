// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "syncoverlaytests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <qt/guiipcinfo.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QMetaMethod>
#include <QPointF>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QSignalSpy>
#include <QString>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <chrono>
#include <exception>

namespace {

using namespace std::chrono_literals;

const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! The main window over fake models: built out of sync, with no connections.
class Fixture
{
public:
    Fixture() { qApp->setQuitOnLastWindowClosed(false); }
    ~Fixture()
    {
        fe.detachModels();
        QThreadPool::globalInstance()->waitForDone();
        qApp->setQuitOnLastWindowClosed(m_old_quit);
    }

    //! False when the root did not load.
    bool start(const GuiIpcInfo& ipc = {})
    {
        fe.createSplash();
        try {
            fe.construct();
        } catch (const std::exception& e) {
            qWarning().noquote() << "construct() threw:" << e.what();
        }
        if (!fe.rootObject()) return false;
        fe.setIpcConnectionInfo(ipc);
        fe.attachModels(harness.bundle());
        fe.showMain(false);
        window = qobject_cast<QQuickWindow*>(fe.rootObject()->property("mainWindow").value<QObject*>());
        if (!window) return false;
        // Offscreen on Qt 6.4.2 the window starts 1 pixel wide.
        window->resize(900, 700);
        window->requestActivate();
        qml_test::PumpFor(100ms);
        return true;
    }

    template <typename T = QQuickItem>
    T* item(const char* name) const { return qobject_cast<T*>(window->findChild<QObject*>(QString::fromLatin1(name))); }

    ClientStatus& status() { return fe.provider().clientStatus(); }

    //! The node's connections and heights; `age` is the tip's age in seconds.
    bool chain(int connections, int blocks, int peers, int64_t age)
    {
        harness.node.m_node_count = connections;
        harness.pushTip(blocks, QDateTime::currentSecsSinceEpoch() - age);
        emit harness.client.numConnectionsChanged(connections);
        emit harness.client.numBlocksChanged(blocks, peers);
        const bool in_sync = connections > 0 && age < 600;
        return qml_test::PumpUntil([&] {
            return status().numConnections() == connections && status().numBlocks() == blocks &&
                   status().numBlocksPeers() == peers && status().inSync() == in_sync &&
                   (status().syncState() == ClientStatus::NoConnections) == (connections == 0) &&
                   // The sync state follows the height later, after a read.
                   (connections == 0 || status().syncToolTip().contains(QString::number(blocks)));
        }, 2s);
    }
    bool sync() { return chain(8, 100, 100, 60); }
    bool loseSync() { return chain(8, 100, 200, 100000); }

    bool open(const char* path)
    {
        QObject* menu = item<QObject>("tabMenu");
        const QString page = QString::fromLatin1(path);
        return menu && QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(page))) &&
               qml_test::PumpUntil([&] { return window->property("currentPath").toString() == page; }, 2s);
    }

    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    QQuickWindow* window{nullptr};

private:
    bool m_old_quit{qApp->quitOnLastWindowClosed()};
};

QRectF SceneRect(const QQuickItem* item)
{
    return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
}

//! A real press and release on the item's centre.
void Click(QQuickItem* item)
{
    QTest::mouseClick(item->window(), Qt::LeftButton, Qt::NoModifier, SceneRect(item).center().toPoint());
    qml_test::PumpFor(50ms);
}

bool Within(QQuickItem* item, const QQuickItem* ancestor)
{
    return item && (item == ancestor || ancestor->isAncestorOf(item));
}

//! Whether Tab moves the focus into `page` within a full round of the window;
//! with `text_field`, onto one of its text fields.
bool TabReaches(QQuickWindow* window, const QQuickItem* page, bool text_field = false)
{
    for (int i = 0; i < 60; ++i) {
        QTest::keyClick(window, Qt::Key_Tab);
        QQuickItem* item = window->activeFocusItem();
        if (Within(item, page) && (!text_field || item->property("cursorPosition").isValid())) return true;
    }
    return false;
}

QString DetailText(const Fixture& f) { return f.item("syncOverlayDetail")->property("text").toString(); }

} // namespace

void QmlSyncOverlayTests::shownUntilInSync()
{
    Fixture f;
    QVERIFY2(f.start(), "the root did not load");
    QQuickItem* overlay = f.item("syncOverlay");
    QVERIFY(overlay);
    QVERIFY(!f.status().inSync());
    QVERIFY(overlay->isVisible());

    QVERIFY(f.sync());
    QVERIFY(!overlay->isVisible());
    QVERIFY(f.loseSync());
    QVERIFY(overlay->isVisible());
}

void QmlSyncOverlayTests::hideLastsUntilSync()
{
    Fixture f;
    QVERIFY2(f.start(), "the root did not load");
    QQuickItem* overlay = f.item("syncOverlay");
    QQuickItem* hide = f.item("syncOverlayHide");
    QVERIFY(overlay);
    QVERIFY(hide);
    QVERIFY(f.chain(8, 90, 200, 100000));
    QVERIFY(overlay->isVisible());
    hide->forceActiveFocus();
    QVERIFY(hide->hasActiveFocus());
    QTest::keyClick(f.window, Qt::Key_Space);
    QVERIFY(!overlay->isVisible());
    // The keys no longer reach the hidden button.
    QVERIFY(!hide->hasActiveFocus());

    // More blocks, still behind, and the connections lost.
    QVERIFY(f.chain(8, 95, 200, 100000));
    QVERIFY(!overlay->isVisible());
    QVERIFY(f.chain(0, 95, 200, 100000));
    QVERIFY(!overlay->isVisible());

    // Another page keeps it hidden; so does a visit to the settings.
    QVERIFY(f.open("HistoryView.qml"));
    QVERIFY(!overlay->isVisible());
    QVERIFY(f.open("SettingsView.qml"));
    QVERIFY(f.open("OverviewView.qml"));
    QVERIFY(!overlay->isVisible());

    QVERIFY(f.sync());
    QVERIFY(!overlay->isVisible());
    QTest::keyClick(f.window, Qt::Key_Space);
    QVERIFY(f.loseSync());
    QVERIFY(overlay->isVisible());
}

void QmlSyncOverlayTests::textFollowsProgress()
{
    Fixture f;
    QVERIFY2(f.start(), "the root did not load");
    QVERIFY(f.item("syncOverlayDetail"));
    const QString general = QStringLiteral("The displayed information may be out of date.");

    QVERIFY(f.chain(8, 999999, 1000000, 100000));
    QVERIFY2(DetailText(f).contains(QStringLiteral("Progress: 999999 of 1000000 blocks (99%).")), qPrintable(DetailText(f)));

    // No connections: the peers' height is no guide.
    QVERIFY(f.chain(0, 50, 100, 100000));
    QVERIFY2(DetailText(f).startsWith(general), qPrintable(DetailText(f)));

    // Peers that are not ahead.
    QVERIFY(f.chain(8, 100, 100, 100000));
    QVERIFY2(DetailText(f).startsWith(general), qPrintable(DetailText(f)));
}

void QmlSyncOverlayTests::coversOnlyThePage()
{
    GuiIpcInfo mismatch;
    mismatch.active = true;
    mismatch.git_commit_mismatch = true;
    mismatch.gui_version = QStringLiteral("aaa");
    mismatch.node_version = QStringLiteral("bbb");

    Fixture f;
    QVERIFY2(f.start(mismatch), "the root did not load");
    QQuickItem* overlay = f.item("syncOverlay");
    QQuickItem* page = f.item("viewLoader");
    QQuickItem* banner = f.item("buildBanner");
    QVERIFY(overlay);
    QVERIFY(page);
    QVERIFY(banner);
    QVERIFY(overlay->isVisible());
    QVERIFY(banner->isVisible());
    QVERIFY(page->width() > 400);
    QCOMPARE(SceneRect(overlay), SceneRect(page));

    // A click on the page stays off it while the overlay covers it.
    QQuickItem* area = f.item("pollTitleArea");
    QVERIFY(area);
    const int clicked_index = area->metaObject()->indexOfSignal("clicked(QQuickMouseEvent*)");
    QVERIFY(clicked_index >= 0);
    QSignalSpy clicked(area, area->metaObject()->method(clicked_index));
    QVERIFY(clicked.isValid());
    Click(area);
    QCOMPARE(clicked.count(), 0);

    // The banner's button and the tab menu take theirs.
    Click(f.item("buildBannerDismiss"));
    QVERIFY(!banner->isVisible());
    QQuickItem* list = f.item("menuList");
    QVERIFY(list);
    QQuickItem* entry = nullptr;
    QVERIFY(QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, entry), Q_ARG(int, 3)));
    QVERIFY(entry);
    Click(entry);
    QCOMPARE(f.window->property("currentPath").toString(), QStringLiteral("HistoryView.qml"));
    QVERIFY(overlay->isVisible());

    // Hidden, the page takes the click.
    QVERIFY(f.open("OverviewView.qml"));
    Click(f.item("syncOverlayHide"));
    QVERIFY(!overlay->isVisible());
    area = f.item("pollTitleArea");
    QVERIFY(area);
    QSignalSpy clicked_after(area, area->metaObject()->method(clicked_index));
    Click(area);
    QCOMPARE(clicked_after.count(), 1);
}

void QmlSyncOverlayTests::keyboardStaysOffThePage()
{
    Fixture f;
    QVERIFY2(f.start(), "the root did not load");
    QQuickItem* overlay = f.item("syncOverlay");
    QQuickItem* page = f.item("viewLoader");
    QVERIFY(overlay);
    QVERIFY(page);
    QVERIFY(f.open("HistoryView.qml"));
    QVERIFY(overlay->isVisible());
    QVERIFY(!TabReaches(f.window, page));

    Click(f.item("syncOverlayHide"));
    QVERIFY(!overlay->isVisible());
    QVERIFY2(TabReaches(f.window, page), "Tab does not reach the page at all, so the check above proves nothing");

    // A page in use loses the keys when the overlay comes back.
    QVERIFY(f.sync());
    QVERIFY(TabReaches(f.window, page));
    QVERIFY(f.loseSync());
    QVERIFY(overlay->isVisible());
    QVERIFY(!Within(f.window->activeFocusItem(), page));
}

void QmlSyncOverlayTests::settingsStayUsable()
{
    Fixture f;
    QVERIFY2(f.start(), "the root did not load");
    QQuickItem* overlay = f.item("syncOverlay");
    QQuickItem* page = f.item("viewLoader");
    QVERIFY(overlay);
    QVERIFY(page);
    QVERIFY(overlay->isVisible());

    QVERIFY(f.open("SettingsView.qml"));
    QVERIFY(!overlay->isVisible());
    QVERIFY(page->isEnabled());
    QVERIFY2(TabReaches(f.window, page, true), "Tab does not reach a text field of the settings");
    QQuickItem* field = f.window->activeFocusItem();
    const QString before = field->property("text").toString();
    QTest::keyClick(f.window, Qt::Key_End);
    QTest::keyClick(f.window, Qt::Key_7);
    QVERIFY2(field->property("text").toString() != before, qPrintable(before));

    // Not hidden by the user, so leaving the settings brings it back.
    QVERIFY(f.open("OverviewView.qml"));
    QVERIFY(overlay->isVisible());
    QVERIFY(!page->isEnabled());
}

void QmlSyncOverlayTests::promptsStayAboveIt()
{
    Fixture f;
    QVERIFY2(f.start(), "the root did not load");
    QQuickItem* overlay = f.item("syncOverlay");
    QVERIFY(overlay);
    QObject* menu = f.item<QObject>("tabMenu");
    QObject* prompt = f.item<QObject>("outOfSyncPrompt");
    QVERIFY(menu);
    QVERIFY(prompt);
    QVERIFY(QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(QStringLiteral("SendView.qml")))));
    QVERIFY(qml_test::PumpUntil([&] { return prompt->property("opened").toBool(); }, 2s));
    QVERIFY(overlay->isVisible());

    QQuickItem* no = prompt->findChild<QQuickItem*>(QStringLiteral("promptNo"));
    QVERIFY(no);
    Click(no);
    QVERIFY(qml_test::PumpUntil([&] { return !prompt->property("visible").toBool(); }, 2s));
    QVERIFY(overlay->isVisible());
    QCOMPARE(f.window->property("currentPath").toString(), QStringLiteral("OverviewView.qml"));

    // The unlock dialog takes the mouse and the keys.
    QObject* unlock = f.item<QObject>("unlockDialog");
    QVERIFY(unlock);
    QVERIFY(QMetaObject::invokeMethod(unlock, "open"));
    QVERIFY(qml_test::PumpUntil([&] { return unlock->property("opened").toBool(); }, 2s));
    QVERIFY(overlay->isVisible());
    QQuickItem* passphrase = unlock->findChild<QQuickItem*>(QStringLiteral("unlockPassphrase"));
    QVERIFY(passphrase);
    Click(passphrase);
    for (const char key : {'a', 'b', 'c'}) QTest::keyClick(f.window, key);
    QCOMPARE(passphrase->property("text").toString(), QStringLiteral("abc"));
}
