// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "debugwindowwiringtests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "settingsadaptertests.h"

#include <interfaces/gui_state.h>
#include <interfaces/node.h>
#include <qt/bantablemodel.h>
#include <qt/peertablemodel.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/debuginfo.h>
#include <qt/quick/diagnosticsadapter.h>
#include <qt/quick/networkadapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlengine.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <util.h>
#include <util/string.h>
#include <util/time.h>

#include <QAbstractItemModel>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDesktopServices>
#include <QEvent>
#include <QFile>
#include <QGenericArgument>
#include <QGuiApplication>
#include <QIODevice>
#include <QImage>
#include <QJSValue>
#include <QKeySequence>
#include <QList>
#include <QMetaMethod>
#include <QMetaObject>
#include <QModelIndex>
#include <QPointF>
#include <QPointer>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QWheelEvent>
#include <QWindow>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

class QQuickMouseEvent;

namespace {

using namespace std::chrono_literals;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};
const QUrl WINDOW_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/DebugConsoleWindow.qml")};
const QUrl DIAGNOSTICS_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/DiagnosticsWindow.qml")};
const QUrl OPTIONS_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/CommandLineOptionsWindow.qml")};

//! Every message Qt's message handler receives while CollectMessage is
//! installed; the previous handler still gets each message.
QStringList g_messages;
QtMessageHandler g_previous_handler = nullptr;

void CollectMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    g_messages << message;
    if (g_previous_handler) g_previous_handler(type, context, message);
}

//! Keeps a closed QML window from quitting the application for the life of a
//! test.
class NoQuitOnLastWindow
{
public:
    NoQuitOnLastWindow() : m_old(qApp->quitOnLastWindowClosed()) { qApp->setQuitOnLastWindowClosed(false); }
    ~NoQuitOnLastWindow() { qApp->setQuitOnLastWindowClosed(m_old); }
    NoQuitOnLastWindow(const NoQuitOnLastWindow&) = delete;
    NoQuitOnLastWindow& operator=(const NoQuitOnLastWindow&) = delete;

private:
    bool m_old;
};

//! Joins the global pool, so no pooled read outlives the harness's fakes.
void ReapPool()
{
    QThreadPool::globalInstance()->waitForDone();
}

//! What GuiMain does before its event loop, with the models attached: the
//! splash, the root, the models, then the main window. False when the root
//! did not load.
bool Preamble(QmlFrontEnd& fe, qml_test::ModelHarness& harness)
{
    fe.createSplash();
    try {
        fe.construct();
    } catch (const std::exception& e) {
        qWarning().noquote() << "construct() threw:" << e.what();
        return false;
    }
    if (!fe.rootObject()) return false;
    fe.attachModels(harness.bundle());
    fe.showMain(false);
    return true;
}

//! One debug window of its own, or the window of another file, without the root.
//! Declared after the front end, so it goes first.
struct DebugWindow {
    explicit DebugWindow(QmlFrontEnd& fe, const QUrl& url = WINDOW_URL)
        : object(SetupQmlEngine(engine, fe.provider(), url)) {}

    QQuickWindow* window() { return qobject_cast<QQuickWindow*>(object.get()); }
    QObject* child(const char* name)
    {
        return object ? object->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
    }

    QQmlEngine engine;
    std::unique_ptr<QObject> object;
};

QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QString();
}

//! Clicks a mouse area by emitting `signal`, the one its handler is on, through
//! its meta-object, with no event, which the handlers clicked here do not read.
bool ClickArea(QObject* area, const char* signal = "clicked(QQuickMouseEvent*)")
{
    if (!area) return false;
    const int index = area->metaObject()->indexOfSignal(signal);
    if (index < 0) return false;
    QQuickMouseEvent* no_event = nullptr;
    return area->metaObject()->method(index).invoke(area, Qt::DirectConnection,
                                                    QGenericArgument("QQuickMouseEvent*", &no_event));
}

//! Clicks a button by emitting its clicked signal through its meta-object.
bool ClickButton(QObject* button)
{
    return button && QMetaObject::invokeMethod(button, "clicked");
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlFrontEnd& fe)
{
    auto delivered = std::make_shared<bool>(false);
    if (!fe.callRunner().postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
}

//! The debug window that a control of the main window opened, or null.
QWindow* OpenedDebugWindow(QObject* main)
{
    for (QWindow* candidate : QGuiApplication::topLevelWindows()) {
        // The main window is an ancestor of the window it opened.
        if (candidate == main) continue;
        if (candidate->findChild<QObject*>(QStringLiteral("debugTabRow"))) return candidate;
    }
    return nullptr;
}

//! Pumps until an object that QML has dropped, a loader's view or a closed
//! window, is destroyed: it is deleted later, which no event loop runs here.
bool PumpUntilGone(const QPointer<QObject>& object)
{
    return qml_test::PumpUntil(
        [&object] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return object.isNull();
        },
        qml_test::WAIT_BOUND);
}

//! Puts one peer per id into the harness's peer table.
void SetPeers(qml_test::ModelHarness& harness, const std::vector<int64_t>& ids, const std::string& agent = "/A/")
{
    std::vector<interfaces::PeerInfo> peers;
    for (const int64_t id : ids) {
        interfaces::PeerInfo peer;
        peer.id = id;
        peer.addr_name = "10.0.0." + QString::number(id).toStdString() + ":32749";
        peer.subversion = agent;
        peers.push_back(peer);
    }
    harness.node.setPeers(peers);
    harness.client.getPeerTableModel()->refresh();
}

//! The row `index` of a list view, or null while it has none.
QQuickItem* RowAt(QObject* list, int index)
{
    QQuickItem* row = nullptr;
    if (list) {
        // The list applies a change of its model only when it is laid out.
        QMetaObject::invokeMethod(list, "forceLayout");
        QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, row), Q_ARG(int, index));
    }
    return row;
}

//! The item at or under `item` whose text is exactly `text`, or null.
QQuickItem* ItemWithText(QQuickItem* item, const QString& text)
{
    if (!item) return nullptr;
    if (item->property("text").toString() == text) return item;
    for (QQuickItem* child : item->childItems()) {
        if (QQuickItem* found = ItemWithText(child, text)) return found;
    }
    return nullptr;
}

//! The item that follows the label `label` under the same parent, or null.
QQuickItem* ItemBeside(QQuickItem* root, const char* label)
{
    QQuickItem* const item = ItemWithText(root, QString::fromLatin1(label));
    if (!item || !item->parentItem()) return nullptr;
    const QList<QQuickItem*> siblings = item->parentItem()->childItems();
    return siblings.value(siblings.indexOf(item) + 1);
}

//! The text of the item that follows the label `label` under the same parent.
QString TextBeside(QQuickItem* root, const char* label)
{
    return Text(ItemBeside(root, label));
}

//! Clicks the centre of an item with a real mouse press and release on its
//! window.
bool MouseClick(QQuickItem* item, Qt::MouseButton button)
{
    if (!item || !item->window()) return false;
    const QPointF centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QTest::mouseClick(item->window(), button, Qt::NoModifier, centre.toPoint());
    return true;
}

bool Visible(QObject* object)
{
    return object && object->property("visible").toBool();
}

//! A JavaScript array property as a list: QML may hand it over as a QJSValue.
QVariantList ListProperty(QObject* object, const char* name)
{
    QVariant value = object->property(name);
    if (value.canConvert<QJSValue>()) value = value.value<QJSValue>().toVariant();
    return value.toList();
}

//! The tool tip declared in an item, or null.
QObject* ToolTipOf(QQuickItem* item)
{
    if (!item) return nullptr;
    for (QObject* child : item->findChildren<QObject*>()) {
        if (child->inherits("QQuickToolTip")) return child;
    }
    return nullptr;
}

bool IsShown(QObject* object)
{
    return object && object->property("visible").toBool();
}

//! One result for each of the node's tests, all with `status` and no texts.
std::vector<interfaces::DiagnosticResult> TwelveResults(interfaces::DiagnosticStatus status)
{
    std::vector<interfaces::DiagnosticResult> results;
    for (int id = 0; id < 12; ++id) results.push_back({id, static_cast<int>(status), {}, {}});
    return results;
}

//! The value of a QML expression with `object` as its scope and the imports of
//! the file it comes from; invalid when the expression fails.
QVariant ValueOf(QObject* object, const char* expression)
{
    QQmlExpression reader(QQmlEngine::contextForObject(object), object, QString::fromLatin1(expression));
    const QVariant value = reader.evaluate();
    return reader.hasError() ? QVariant() : value;
}

QColor ColorOf(QObject* object)
{
    return object ? object->property("color").value<QColor>() : QColor();
}

bool IsEnabled(QObject* object)
{
    return object && object->property("enabled").toBool();
}

//! Whether an item's own hover handler has the mouse over the item.
bool IsHovered(QQuickItem* item)
{
    if (!item) return false;
    for (QObject* child : item->findChildren<QObject*>()) {
        if (child->inherits("QQuickHoverHandler")) return child->property("hovered").toBool();
    }
    return false;
}

//! Moves the mouse to the centre of an item, with an event on its window.
bool MoveMouseOver(QQuickItem* item)
{
    if (!item || !item->window()) return false;
    const QPointF centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QTest::mouseMove(item->window(), centre.toPoint());
    return true;
}

} // namespace

void QmlDebugWindowWiringTests::cleanup()
{
    QVERIFY(qml_test::g_rethrown.empty());
    QVERIFY(qml_test::g_failed.empty());
}

void QmlDebugWindowWiringTests::infoTabShowsAdapters()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    harness.node.m_testnet = true;
    harness.node.m_node_count = 5;
    fe.attachModels(harness.bundle());
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    QObject* const version = debug.child("clientVersionValue");
    QObject* const blocks = debug.child("debugBlocksValue");
    QObject* const peers_blocks = debug.child("debugPeersBlocksValue");
    QObject* const testnet = debug.child("testNetValue");
    QVERIFY(version);
    QVERIFY(blocks);
    QVERIFY(peers_blocks);
    QVERIFY(testnet);

    QVERIFY(SerialProbe(fe));
    QVERIFY(!Text(version).isEmpty());
    QCOMPARE(Text(version), fe.provider().debugInfo().clientVersion());
    QCOMPARE(Text(debug.child("clientNameValue")), fe.provider().debugInfo().clientName());
    QCOMPARE(Text(debug.child("lastBlockTimeValue")), fe.provider().debugInfo().lastBlockTimeText());
    harness.push([](interfaces::GuiStateSnapshot& next) {
        next.tip_time = 1700090000;
        next.difficulty = 1.23456;
    });
    QCOMPARE(Text(debug.child("lastBlockTimeValue")), QDateTime::fromSecsSinceEpoch(1700090000).toString());
    QQuickItem* const content = debug.window()->contentItem();
    QCOMPARE(TextBeside(content, "OpenSSL version:"), fe.provider().debugInfo().openSslVersion());
    QCOMPARE(TextBeside(content, "Boost Version:"), fe.provider().debugInfo().boostVersion());
    QCOMPARE(TextBeside(content, "Qt Version:"), fe.provider().debugInfo().qtVersion());
    QCOMPARE(TextBeside(content, "Startup Time:"), fe.provider().debugInfo().startupTime());
    QCOMPARE(TextBeside(content, "Difficulty:"), QStringLiteral("1.235"));
    QCOMPARE(TextBeside(content, "Number of Connections:"), QStringLiteral("5"));
    // The values found by name are beside their labels, and none is read as markup.
    QVERIFY(ItemBeside(content, "Client Name:") == debug.child("clientNameValue"));
    QVERIFY(ItemBeside(content, "Client Version:") == version);
    QVERIFY(ItemBeside(content, "On Testnet:") == testnet);
    QVERIFY(ItemBeside(content, "Current Number of Blocks:") == blocks);
    QVERIFY(ItemBeside(content, "Total Estimated Blocks:") == peers_blocks);
    QVERIFY(ItemBeside(content, "Last Block Time:") == debug.child("lastBlockTimeValue"));
    for (const char* label : {"Client Name:", "Client Version:", "OpenSSL version:", "Boost Version:", "Qt Version:",
                              "Startup Time:", "Difficulty:", "Number of Connections:", "On Testnet:",
                              "Current Number of Blocks:", "Total Estimated Blocks:", "Last Block Time:"}) {
        QQuickItem* const value = ItemBeside(content, label);
        QVERIFY2(value, label);
        QVERIFY2(value->property("textFormat").toInt() == int(Qt::PlainText), label);
    }

    ClientStatus& status = fe.provider().clientStatus();
    emit harness.client.numBlocksChanged(90, 0);
    QVERIFY(qml_test::PumpUntil([&] { return status.numBlocks() == 90 && status.numBlocksPeers() == 0; }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(blocks), QStringLiteral("90"));
    QCOMPARE(Text(peers_blocks), QStringLiteral("N/A"));
    emit harness.client.numBlocksChanged(91, 120);
    QVERIFY(qml_test::PumpUntil([&] { return status.numBlocksPeers() == 120; }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(blocks), QStringLiteral("91"));
    QCOMPARE(Text(peers_blocks), QStringLiteral("120"));
    QCOMPARE(Text(testnet), QStringLiteral("Yes"));
}

void QmlDebugWindowWiringTests::eventLogButtonOpensLog()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("node.log"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();
    interfaces::CorePaths paths;
    paths.debug_log = path.toStdString();
    harness.node.setCorePaths(paths);
    UrlRecorder recorder;
    QDesktopServices::setUrlHandler(QStringLiteral("file"), &recorder, "open");
    qml_test::ScopeExit unset([] { QDesktopServices::unsetUrlHandler(QStringLiteral("file")); });

    fe.attachModels(harness.bundle());
    // The path is read on the serial lane.
    QVERIFY(SerialProbe(fe));
    DebugWindow debug(fe);
    QVERIFY(ClickButton(debug.child("debugLogButton")));
    QCOMPARE(recorder.m_opened, QList<QUrl>{QUrl::fromLocalFile(path)});
    // This node is not on testnet.
    QCOMPARE(Text(debug.child("testNetValue")), QStringLiteral("No"));
}

void QmlDebugWindowWiringTests::infoButtonsOpenWindows()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    // The main window is an ancestor of every window it opened.
    const auto child = [main](const char* name) { return main->findChild<QObject*>(QString::fromLatin1(name)); };
    QVERIFY(ClickArea(child("connectionIcon")));
    QVERIFY(ClickArea(child("informationTab")));

    QVERIFY(ClickButton(child("diagnosticsButton")));
    QObject* const diagnostics = child("diagnosticsWindow");
    QVERIFY(diagnostics);
    QVERIFY(diagnostics->property("visible").toBool());
    QObject* const list = child("diagnosticsList");
    QVERIFY(list);
    QCOMPARE(list->property("count").toInt(), 12);
    QVERIFY(ClickButton(child("diagnosticsTestButton")));
    QVERIFY(qml_test::PumpUntil([&] { return !fe.provider().diagnostics().running(); }, qml_test::WAIT_BOUND));
    ReapPool();
    QCOMPARE(harness.node.m_diagnostics_calls.load(), 1);

    QVERIFY(ClickButton(child("commandLineOptionsButton")));
    QObject* const options_window = child("commandLineOptionsWindow");
    QVERIFY(options_window);
    QVERIFY(options_window->property("visible").toBool());
    QObject* const options = child("commandLineOptionsText");
    QVERIFY(options);
    QCOMPARE(Text(options), fe.provider().debugInfo().commandLineHelpOptions());
    QCOMPARE(options->property("textFormat").toInt(), int(Qt::PlainText));
}

void QmlDebugWindowWiringTests::longOptionsLabelGivesWay()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    DebugWindow debug(fe);
    QQuickWindow* const window = debug.window();
    QVERIFY(window);
    window->resize(window->minimumSize());
    window->show();
    QVERIFY(qml_test::PumpUntil([&] { return window->contentItem()->width() == window->minimumWidth(); }, qml_test::WAIT_BOUND));
    auto* const label = qobject_cast<QQuickItem*>(debug.child("commandLineOptionsLabel"));
    auto* const show = qobject_cast<QQuickItem*>(debug.child("commandLineOptionsButton"));
    auto* const diagnostics = qobject_cast<QQuickItem*>(debug.child("diagnosticsButton"));
    QVERIFY(label);
    QVERIFY(show);
    QVERIFY(diagnostics);
    // Longer than each translation of the label.
    QVERIFY(label->setProperty("text", QStringLiteral("A label longer than translations")));
    // The three are siblings, so their places compare.
    QVERIFY2(show->x() + show->width() < diagnostics->x(), "the options button runs into the Diagnostics button");
    QVERIFY2(label->property("lineCount").toInt() > 1, "the text is too short for this test");
    QVERIFY2(label->property("contentWidth").toReal() <= label->width(), "the label's text leaves the label");
    // The panels above end ten pixels over the buttons.
    QVERIFY2(label->y() > diagnostics->y() - 10, "the label runs into the panel above it");
}

void QmlDebugWindowWiringTests::childWindowsOutliveTheirTab()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    std::vector<interfaces::DiagnosticResult> results;
    for (int id = 0; id < 12; ++id) {
        results.push_back({id, static_cast<int>(interfaces::DiagnosticStatus::PASS), {}, {}});
    }
    harness.node.setDiagnostics(results);
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    // The main window is an ancestor of every window it opened.
    const auto child = [main](const char* name) { return main->findChild<QObject*>(QString::fromLatin1(name)); };
    QVERIFY(ClickArea(child("connectionIcon")));
    const QPointer<QWindow> window = OpenedDebugWindow(main);
    QVERIFY(window);
    const QPointer<QObject> debug = window.data();
    QVERIFY(ClickArea(child("informationTab")));
    Diagnostics& adapter = fe.provider().diagnostics();
    const QPointer<QObject> opener = child("diagnosticsButton");
    QVERIFY(ClickButton(opener));
    QVERIFY(ClickButton(child("commandLineOptionsButton")));
    const QPointer<QObject> diagnostics = child("diagnosticsWindow");
    const QPointer<QObject> options = child("commandLineOptionsWindow");
    QVERIFY(diagnostics);
    QVERIFY(options);

    QVERIFY(ClickArea(child("trafficTab")));
    QVERIFY2(PumpUntilGone(opener), "the Information tab was not destroyed");
    QVERIFY(diagnostics);
    QVERIFY(options);
    QVERIFY(diagnostics->property("visible").toBool());
    QVERIFY(options->property("visible").toBool());
    QVERIFY(ClickButton(child("diagnosticsTestButton")));
    QVERIFY2(adapter.running(), "the Test button did nothing after the tab was changed");
    QVERIFY(qml_test::PumpUntil([&] { return !adapter.running(); }, qml_test::WAIT_BOUND));

    QVERIFY(window->close());
    QVERIFY2(PumpUntilGone(debug), "the closed debug window was not destroyed");
    QVERIFY2(diagnostics, "the diagnostics window went with the debug window");
    QVERIFY2(options, "the options window went with the debug window");
    QVERIFY(diagnostics->property("visible").toBool());
    QVERIFY(options->property("visible").toBool());
    QVERIFY(ClickButton(child("diagnosticsTestButton")));
    QVERIFY2(adapter.running(), "the Test button did nothing after the debug window was closed");
    QVERIFY(qml_test::PumpUntil([&] { return !adapter.running(); }, qml_test::WAIT_BOUND));
    QCOMPARE(adapter.overallStatus(), Diagnostics::Passed);
    QCOMPARE(Text(child("diagnosticsOverall")), adapter.overallText());
    QVERIFY(ClickButton(child("diagnosticsCloseButton")));
    QVERIFY2(!diagnostics->property("visible").toBool(), "the Close button did nothing after the debug window was closed");
    QVERIFY(ClickButton(child("commandLineOptionsOkButton")));
    QVERIFY2(!options->property("visible").toBool(), "the OK button did nothing after the debug window was closed");
}

void QmlDebugWindowWiringTests::longResultsAreReadable()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    const std::string result = "Warning: a result of about ninety characters, which is longer than its column of the window.";
    std::vector<interfaces::DiagnosticResult> results;
    for (int id = 0; id < 12; ++id) {
        results.push_back({id, static_cast<int>(interfaces::DiagnosticStatus::WARNING), result, {}});
    }
    harness.node.setDiagnostics(results);
    fe.attachModels(harness.bundle());
    DebugWindow diagnostics(fe, DIAGNOSTICS_URL);
    QQuickWindow* const window = diagnostics.window();
    QVERIFY(window);
    window->resize(window->minimumSize());
    window->show();
    QVERIFY(qml_test::PumpUntil([&] { return window->contentItem()->width() == window->minimumWidth(); }, qml_test::WAIT_BOUND));
    QVERIFY(fe.provider().diagnostics().run() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return !fe.provider().diagnostics().running(); }, qml_test::WAIT_BOUND));

    QObject* const list = diagnostics.child("diagnosticsList");
    QVERIFY(list);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 1) != nullptr; }, qml_test::WAIT_BOUND));
    // The rows have their new heights; the list places them at its next frame,
    // or here.
    QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
    for (int index = 0; index < 2; ++index) {
        const QQuickItem* const row = RowAt(list, index);
        QVERIFY(row);
        const QQuickItem* const text = ItemWithText(RowAt(list, index), QString::fromStdString(result));
        QVERIFY(text);
        QVERIFY2(!text->property("truncated").toBool(), "the result is cut");
        QVERIFY2(text->property("lineCount").toInt() > 1, "the result is too short for this test");
        QVERIFY(text->height() >= text->property("contentHeight").toReal());
        QVERIFY2(text->y() >= 0 && text->y() + text->height() <= row->height(), "the result leaves its row");
    }
    QVERIFY2(RowAt(list, 0)->y() + RowAt(list, 0)->height() <= RowAt(list, 1)->y(), "two rows overlap");

    // The arrow keys bring the last row into view.
    auto* const view = qobject_cast<QQuickItem*>(list);
    QVERIFY(view);
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window));
    view->forceActiveFocus();
    const auto view_end = [view] { return view->property("contentY").toReal() + view->height(); };
    const qreal first_end = view_end();
    for (int key = 0; key < 11; ++key) QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(list->property("currentIndex").toInt(), 11);
    QVERIFY2(qml_test::PumpUntil([&] {
        const QQuickItem* const last = RowAt(list, 11);
        return last && last->y() + last->height() <= view_end() + 1;
    }, qml_test::WAIT_BOUND), "the arrow keys do not scroll the list to its last row");
    QVERIFY2(view_end() > first_end, "the rows fit without scrolling, too few for this test");
}

void QmlDebugWindowWiringTests::diagnosticsRowsInPlace()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    // By test id: the labels of the Widgets dialog.
    const char* const labels[] = {
        "Check total connections",
        "Check outbound connections",
        "Verify wallet is synced",
        "Check client version",
        "Verify BOINC path",
        "Verify CPID has RAC",
        "Verify CPID has active beacon",
        "Verify CPID is valid",
        "Verify clock",
        "Verify outbound port works",
        "Check difficulty",
        "Check estimated time to stake ",
    };
    auto results = TwelveResults(interfaces::DiagnosticStatus::PASS);
    for (interfaces::DiagnosticResult& result : results) {
        result.result_string = "<b>result " + ToString(result.test_id) + "</b>";
        result.tip_string = "tip " + ToString(result.test_id);
    }
    results[1].status = static_cast<int>(interfaces::DiagnosticStatus::WARNING);
    results[2].status = static_cast<int>(interfaces::DiagnosticStatus::FAIL);
    results[3].status = static_cast<int>(interfaces::DiagnosticStatus::NONE);
    harness.node.setDiagnostics(results);
    fe.attachModels(harness.bundle());
    DebugWindow diagnostics(fe, DIAGNOSTICS_URL);
    QQuickWindow* const window = diagnostics.window();
    QVERIFY(window);
    window->show();
    QVERIFY(ValueOf(window, "MMPTheme.theme = MMPTheme.darkTheme").isValid());
    QObject* const list = diagnostics.child("diagnosticsList");
    QObject* const overall = diagnostics.child("diagnosticsOverall");
    QVERIFY(list);
    QVERIFY(overall);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 11) != nullptr; }, qml_test::WAIT_BOUND));
    QVERIFY(Text(overall).isEmpty());

    QVERIFY(fe.provider().diagnostics().run() != 0);
    QCOMPARE(Text(overall), QStringLiteral("Testing..."));
    QCOMPARE(ColorOf(overall), QColor("#b9bbbe"));
    QVERIFY(qml_test::PumpUntil([&] { return !fe.provider().diagnostics().running(); }, qml_test::WAIT_BOUND));
    const auto result_item = [&](int id) {
        return ItemWithText(RowAt(list, id), QString::fromStdString(results[id].result_string));
    };
    for (int id = 0; id < 12; ++id) {
        QQuickItem* const row = RowAt(list, id);
        QVERIFY2(row, labels[id]);
        QVERIFY2(ItemWithText(row, QString::fromLatin1(labels[id])), labels[id]);
        QQuickItem* const result = result_item(id);
        QVERIFY2(result, labels[id]);
        QCOMPARE(result->property("textFormat").toInt(), int(Qt::PlainText));
        QCOMPARE(ValueOf(row, "Accessible.name").toString(),
                 QString::fromLatin1(labels[id]) + QLatin1Char(' ') + Text(result));
        QCOMPARE(ValueOf(row, "Accessible.description").toString(), QString::fromStdString(results[id].tip_string));
    }

    QCOMPARE(ColorOf(result_item(0)), QColor("#2ac940"));
    QCOMPARE(ColorOf(result_item(1)), QColor("#f5a623"));
    QCOMPARE(ColorOf(result_item(2)), QColor("#ed5144"));
    QCOMPARE(ColorOf(result_item(3)), QColor("#b9bbbe"));
    QCOMPARE(Text(overall), QStringLiteral("Failed"));
    QCOMPARE(ColorOf(overall), QColor("#ed5144"));
    QVERIFY(ValueOf(window, "MMPTheme.theme = MMPTheme.lightTheme").isValid());
    QCOMPARE(ColorOf(result_item(1)), QColor("#b36b00"));
    QCOMPARE(ColorOf(result_item(3)), QColor("#5c5f65"));
}

void QmlDebugWindowWiringTests::diagnosticsTips()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    auto results = TwelveResults(interfaces::DiagnosticStatus::PASS);
    results[8].status = static_cast<int>(interfaces::DiagnosticStatus::WARNING);
    results[8].tip_string = "<b>A tip</b> of more than one line: it explains the result, and it says what the user can do "
                            "about it, in one or two sentences that do not fit beside each other.";
    harness.node.setDiagnostics(results);
    fe.attachModels(harness.bundle());
    Diagnostics& adapter = fe.provider().diagnostics();
    DebugWindow diagnostics(fe, DIAGNOSTICS_URL);
    QQuickWindow* const window = diagnostics.window();
    QVERIFY(window);
    window->show();
    QVERIFY(QTest::qWaitForWindowExposed(window));
    QObject* const list = diagnostics.child("diagnosticsList");
    auto* const overall = qobject_cast<QQuickItem*>(diagnostics.child("diagnosticsOverall"));
    QVERIFY(list);
    QVERIFY(overall);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 10) != nullptr && RowAt(list, 10)->y() > 0; }, qml_test::WAIT_BOUND));
    QObject* const row_tip = ToolTipOf(RowAt(list, 8));
    QObject* const empty_tip = ToolTipOf(RowAt(list, 10));
    QObject* const overall_tip = ToolTipOf(overall->parentItem());
    QVERIFY(row_tip);
    QVERIFY(empty_tip);
    QVERIFY(overall_tip);

    // Without a result there is no tip to show.
    QVERIFY(MoveMouseOver(overall->parentItem()));
    QVERIFY(qml_test::PumpUntil([&] { return IsHovered(overall->parentItem()); }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(50ms);
    QVERIFY2(!IsShown(overall_tip), "an empty tip is shown for the overall result");

    QVERIFY(adapter.run() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return !adapter.running(); }, qml_test::WAIT_BOUND));
    QVERIFY(MoveMouseOver(RowAt(list, 8)));
    QVERIFY2(qml_test::PumpUntil([&] { return IsShown(row_tip); }, qml_test::WAIT_BOUND), "the row's tip is not shown");
    QCOMPARE(Text(row_tip), QString::fromStdString(results[8].tip_string));
    auto* const content = row_tip->property("contentItem").value<QQuickItem*>();
    QVERIFY(content);
    QCOMPARE(Text(content), Text(row_tip));
    QCOMPARE(content->property("textFormat").toInt(), int(Qt::PlainText));
    QVERIFY2(row_tip->property("width").toReal() <= 350, "the tip is not limited in width");
    QVERIFY(content->property("lineCount").toInt() > 1);

    QVERIFY(MoveMouseOver(RowAt(list, 10)));
    QVERIFY2(qml_test::PumpUntil([&] { return !IsShown(row_tip); }, qml_test::WAIT_BOUND), "the tip stays when the mouse has gone");
    QVERIFY(qml_test::PumpUntil([&] { return IsHovered(RowAt(list, 10)); }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(50ms);
    QVERIFY2(!IsShown(empty_tip), "an empty tip is shown for a row");

    QVERIFY(MoveMouseOver(overall->parentItem()));
    QVERIFY2(qml_test::PumpUntil([&] { return IsShown(overall_tip); }, qml_test::WAIT_BOUND), "the overall tip is not shown");
    QVERIFY(!Text(overall_tip).isEmpty());
    QCOMPARE(Text(overall_tip), adapter.overallTip());
}

void QmlDebugWindowWiringTests::reopenedWindowsKeepTheirState()
{
    qml_test::Latch latch;
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    // On a failed check the call is let go before the pool is joined.
    qml_test::ScopeExit release([&latch] { latch.open = true; });
    harness.node.setDiagnostics(TwelveResults(interfaces::DiagnosticStatus::PASS));
    harness.node.m_diagnostics_latch = &latch;
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    // The main window is an ancestor of every window it opened.
    const auto child = [main](const char* name) { return main->findChild<QObject*>(QString::fromLatin1(name)); };
    QVERIFY(ClickArea(child("connectionIcon")));
    QVERIFY(ClickArea(child("informationTab")));
    Diagnostics& adapter = fe.provider().diagnostics();

    QVERIFY(ClickButton(child("diagnosticsButton")));
    QPointer<QObject> window = child("diagnosticsWindow");
    QVERIFY(window);
    QVERIFY2(!adapter.running(), "opening the window started a run");
    QVERIFY(Text(child("diagnosticsOverall")).isEmpty());
    QVERIFY(IsEnabled(child("diagnosticsTestButton")));
    QVERIFY(ClickButton(child("diagnosticsTestButton")));
    QVERIFY(adapter.running());
    QVERIFY2(!IsEnabled(child("diagnosticsTestButton")), "a second run can be asked for while one is going");

    // Closed while the run is going, and opened again: the run goes on.
    QVERIFY(ClickButton(child("diagnosticsCloseButton")));
    QVERIFY2(PumpUntilGone(window), "the closed window was not destroyed");
    QVERIFY(adapter.running());
    QVERIFY(ClickButton(child("diagnosticsButton")));
    window = child("diagnosticsWindow");
    QVERIFY(window);
    QVERIFY(IsShown(window));
    QCOMPARE(Text(child("diagnosticsOverall")), QStringLiteral("Testing..."));
    QVERIFY(!IsEnabled(child("diagnosticsTestButton")));
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return !adapter.running(); }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(child("diagnosticsOverall")), QStringLiteral("Passed"));
    QVERIFY2(IsEnabled(child("diagnosticsTestButton")), "no further run can be asked for");

    // Opened once more, it shows the last results.
    QVERIFY(ClickButton(child("diagnosticsCloseButton")));
    QVERIFY(PumpUntilGone(window));
    QVERIFY(ClickButton(child("diagnosticsButton")));
    QCOMPARE(Text(child("diagnosticsOverall")), QStringLiteral("Passed"));
    QVERIFY(IsEnabled(child("diagnosticsTestButton")));
    ReapPool();
    QCOMPARE(harness.node.m_diagnostics_calls.load(), 1);

    for (int time = 0; time < 2; ++time) {
        QVERIFY(ClickButton(child("commandLineOptionsButton")));
        window = child("commandLineOptionsWindow");
        QVERIFY(window);
        QVERIFY(IsShown(window));
        QVERIFY(!Text(child("commandLineOptionsText")).isEmpty());
        QCOMPARE(Text(child("commandLineOptionsText")), fe.provider().debugInfo().commandLineHelpOptions());
        QVERIFY(ClickButton(child("commandLineOptionsOkButton")));
        QVERIFY(PumpUntilGone(window));
    }
}

void QmlDebugWindowWiringTests::childWindowTexts()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    QCOMPARE(Text(debug.child("diagnosticsButton")), QStringLiteral("Diagnostics"));
    QCOMPARE(Text(debug.child("commandLineOptionsButton")), QStringLiteral("&Show"));
    QVERIFY(ItemWithText(debug.window()->contentItem(), QStringLiteral("Command-line options")));

    DebugWindow diagnostics(fe, DIAGNOSTICS_URL);
    QVERIFY(diagnostics.window());
    QCOMPARE(diagnostics.window()->title(), QStringLiteral("Diagnostics"));
    QCOMPARE(Text(diagnostics.child("diagnosticsTestButton")), QStringLiteral("Test"));
    QCOMPARE(Text(diagnostics.child("diagnosticsCloseButton")), QStringLiteral("Close"));
    QVERIFY(ItemWithText(diagnostics.window()->contentItem(), QStringLiteral("Overall Result")));

    DebugWindow options(fe, OPTIONS_URL);
    QVERIFY(options.window());
    QCOMPARE(options.window()->title(), QStringLiteral("Gridcoin"));
    QCOMPARE(Text(options.child("commandLineOptionsOkButton")), QStringLiteral("OK"));
    QQuickItem* const header =
        ItemWithText(options.window()->contentItem(), fe.provider().debugInfo().commandLineHelpHeader());
    QVERIFY2(header, "the version and the usage line are not shown");
    QCOMPARE(header->property("textFormat").toInt(), int(Qt::PlainText));
    // The options can be copied and not changed.
    QObject* const text = options.child("commandLineOptionsText");
    QVERIFY(text);
    QVERIFY(text->property("readOnly").toBool());
    QVERIFY(text->property("selectByMouse").toBool());
}

void QmlDebugWindowWiringTests::childWindowsByKeyboard()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    const QList<QKeySequence> close_keys = QKeySequence::keyBindings(QKeySequence::Close);
    QVERIFY(!close_keys.isEmpty());

    DebugWindow diagnostics(fe, DIAGNOSTICS_URL);
    QQuickWindow* const window = diagnostics.window();
    QVERIFY(window);
    window->show();
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window));
    auto* const list = qobject_cast<QQuickItem*>(diagnostics.child("diagnosticsList"));
    QVERIFY(list);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 1) != nullptr; }, qml_test::WAIT_BOUND));
    // The mark of the current row lies under the row's texts.
    const auto marked = [list](int index) {
        QQuickItem* const row = RowAt(list, index);
        return row && IsShown(row->childItems().value(0));
    };
    QVERIFY2(list->property("activeFocusOnTab").toBool(), "the Tab key does not reach the list");
    QVERIFY(!marked(0));
    list->forceActiveFocus();
    QCOMPARE(list->property("currentIndex").toInt(), 0);
    QVERIFY2(marked(0), "the current row is not marked");
    QTest::keyClick(window, Qt::Key_Down);
    QCOMPARE(list->property("currentIndex").toInt(), 1);
    QVERIFY(marked(1));
    QVERIFY(!marked(0));
    QTest::keySequence(window, close_keys.first());
    QVERIFY2(!window->isVisible(), "the close key does not close the diagnostics window");

    DebugWindow options(fe, OPTIONS_URL);
    QVERIFY(options.window());
    options.window()->show();
    options.window()->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(options.window()));
    QTest::keySequence(options.window(), close_keys.first());
    QVERIFY2(!options.window()->isVisible(), "the close key does not close the options window");
}

void QmlDebugWindowWiringTests::closedWindowCountsOnce()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    QTimer* const timer = harness.client.getPeerTableModel()->findChild<QTimer*>();
    QVERIFY(timer);
    QVERIFY(!timer->isActive());

    DebugWindow a(fe);
    DebugWindow b(fe);
    QVERIFY(a.window());
    QVERIFY(b.window());
    // The windows are told of a change when events are processed.
    const auto active = [timer] {
        qml_test::PumpFor(50ms);
        return timer->isActive();
    };
    b.window()->show();
    QVERIFY2(active(), "showing a window did not start the refresh");
    // Both changes are made before the window is told of the first.
    a.window()->show();
    a.window()->hide();
    QVERIFY2(active(), "a window hidden at once was counted down twice");
    a.window()->show();
    QVERIFY(active());
    a.window()->hide();
    QVERIFY(active());
    a.object.reset();
    QVERIFY2(active(), "a window that was hidden and then destroyed was counted down twice");
    b.window()->hide();
    QVERIFY(!active());
    // Destroyed while it is shown.
    b.window()->show();
    QVERIFY(active());
    b.object.reset();
    QVERIFY(!active());
}

void QmlDebugWindowWiringTests::peerMenuSurvivesRefresh()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SetPeers(harness, {7, 9});
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("peersTab")));
    QObject* const list = debug.child("peersList");
    QVERIFY(list);
    QVERIFY(QTest::qWaitForWindowExposed(debug.window()));
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 1) != nullptr && RowAt(list, 1)->y() > 0; }, qml_test::WAIT_BOUND));

    // A left click selects the row's peer; a right click opens its menu too.
    QPointer<QObject> menu = debug.child("peerMenu");
    QVERIFY(menu);
    const QColor plain = RowAt(list, 0)->property("color").value<QColor>();
    QVERIFY(MouseClick(RowAt(list, 0), Qt::LeftButton));
    QCOMPARE(fe.provider().network().selectedPeerId(), qint64(7));
    QVERIFY(RowAt(list, 0)->property("color").value<QColor>() != plain);
    QVERIFY(!Visible(menu));
    QVERIFY(MouseClick(RowAt(list, 1), Qt::RightButton));
    QCOMPARE(fe.provider().network().selectedPeerId(), qint64(9));
    QVERIFY(RowAt(list, 0)->property("color").value<QColor>() == plain);
    QVERIFY(qml_test::PumpUntil([&] { return menu && menu->property("visible").toBool(); }, qml_test::WAIT_BOUND));

    // The peer above it leaves: the last row goes, and the menu's peer is shown
    // in the first one.
    const QPointer<QObject> old_row = RowAt(list, 1);
    SetPeers(harness, {9});
    QVERIFY2(PumpUntilGone(old_row), "the refresh left the row of a peer that is gone");
    QVERIFY(ItemWithText(RowAt(list, 0), QStringLiteral("9")));
    QVERIFY2(menu, "the refresh destroyed the open menu");
    QVERIFY2(menu->property("visible").toBool(), "the refresh closed the open menu");
    QCOMPARE(menu->property("nodeId").toLongLong(), 9LL);
    QCOMPARE(fe.provider().network().selectedPeerId(), qint64(9));
}

void QmlDebugWindowWiringTests::peerMenuBanTimes()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SetPeers(harness, {7, 9});
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("peersTab")));
    QVERIFY(QMetaObject::invokeMethod(debug.window(), "openPeerMenu", Q_ARG(QVariant, QVariant::fromValue(qint64(9)))));

    const struct {
        const char* name;
        const char* text;
    } entries[] = {
        {"peerMenuBanHour", "1 &hour"}, {"peerMenuBanDay", "1 &day"},       {"peerMenuBanWeek", "1 &week"},
        {"peerMenuBanYear", "1 &year"}, {"peerMenuDisconnect", "&Disconnect"},
    };
    for (const auto& [name, text] : entries) {
        QObject* const entry = debug.child(name);
        QVERIFY2(entry, name);
        QCOMPARE(Text(entry), QString::fromLatin1(text));
        QVERIFY2(QMetaObject::invokeMethod(entry, "triggered"), name);
    }
    QVERIFY(SerialProbe(fe));
    const auto calls = harness.node.peerCalls();
    QCOMPARE(calls.size(), size_t(5));
    const int64_t seconds[] = {3600, 86400, 604800, 31536000};
    for (size_t i = 0; i < 4; ++i) {
        QCOMPARE(calls[i].name, std::string("banNode"));
        QCOMPARE(calls[i].node_id, int64_t(9));
        QCOMPARE(calls[i].seconds, seconds[i]);
    }
    QCOMPARE(calls[4].name, std::string("disconnectNode"));
    QCOMPARE(calls[4].node_id, int64_t(9));
}

void QmlDebugWindowWiringTests::peerTextsInPlace()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    constexpr int64_t DAY = 86400;
    const int64_t now = GetTimeSeconds();
    // No two of its texts are the same.
    interfaces::PeerInfo peer;
    peer.id = 7;
    peer.addr_name = "10.0.0.7:32749";
    peer.addr_local = "192.0.2.1:32749";
    peer.subversion = "/A/";
    peer.services = 1;
    peer.version = 180400;
    peer.starting_height = 77;
    peer.misbehavior = 12;
    peer.inbound = true;
    peer.last_send = now - 2 * DAY;
    peer.last_recv = now - 3 * DAY;
    peer.time_connected = now - 4 * DAY;
    peer.time_offset = -3;
    peer.send_bytes = 5000;
    peer.recv_bytes = 7000000;
    peer.ping_time = 0.25;
    peer.ping_wait = 0.5;
    peer.min_ping = 0.125;
    PeerTableModel& table = *harness.client.getPeerTableModel();
    harness.node.setPeers({peer});
    table.refresh();
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("peersTab")));
    QObject* const list = debug.child("peersList");
    QVERIFY(list);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 0) != nullptr; }, qml_test::WAIT_BOUND));

    // Each column of the table is in its place in the row.
    for (int column = 0; column < table.columnCount(QModelIndex()); ++column) {
        const QString text = table.data(table.index(0, column, QModelIndex()), Qt::DisplayRole).toString();
        QQuickItem* const cell = ItemWithText(RowAt(list, 0), text);
        QVERIFY2(cell, qPrintable(text));
        QQuickItem* const place = cell->parentItem();
        QCOMPARE(place->parentItem()->childItems().indexOf(place), qsizetype(column));
        QCOMPARE(cell->property("textFormat").toInt(), int(Qt::PlainText));
    }

    fe.provider().network().selectPeer(7);
    QCOMPARE(Text(debug.child("peerHeading")), QStringLiteral("10.0.0.7:32749 (node id: 7), via 192.0.2.1:32749"));
    auto* const panel = qobject_cast<QQuickItem*>(debug.child("peerDetailPanel"));
    QVERIFY(panel);
    const QVariantMap detail = fe.provider().network().peerDetail();
    const struct {
        const char* label;
        const char* key;
    } values[] = {
        {"Direction", "direction"},        {"Last Send", "lastSend"},       {"Version", "version"},
        {"Last Receive", "lastRecv"},      {"User Agent", "subversion"},    {"Sent", "bytesSent"},
        {"Services", "services"},          {"Received", "bytesRecv"},       {"Starting Block", "startingHeight"},
        {"Ping Time", "pingTime"},         {"Ban Score", "banScore"},       {"Ping Wait", "pingWait"},
        {"Connection Time", "connTime"},   {"Min Ping", "minPing"},         {"Time Offset", "timeOffset"},
    };
    for (const auto& [label, key] : values) {
        const QString expected = detail.value(QLatin1String(key)).toString();
        QVERIFY2(!expected.isEmpty(), key);
        QCOMPARE(TextBeside(panel, label), expected);
    }
    // The panel, which cuts what does not fit, has opened for them.
    QQuickItem* const first = ItemBeside(panel, "Direction");
    QVERIFY(first);
    QVERIFY(first->isVisible());
    QVERIFY2(first->mapToItem(panel, QPointF(0, first->height())).y() <= panel->height(),
             "the peer's detail is cut off");
}

void QmlDebugWindowWiringTests::peersListKeepsItsPlace()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    std::vector<int64_t> ids(60);
    std::iota(ids.begin(), ids.end(), 1);
    SetPeers(harness, ids);
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("peersTab")));
    QObject* const list = debug.child("peersList");
    QVERIFY(list);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 0) != nullptr; }, qml_test::WAIT_BOUND));

    // The user scrolls down; the table is read again every few seconds.
    const double place = 750;
    QVERIFY(list->property("contentHeight").toDouble() - list->property("height").toDouble() > place + 25);
    QVERIFY(list->setProperty("contentY", place));
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 30) != nullptr; }, qml_test::WAIT_BOUND));
    // The list is laid out again when a row is looked up, so the row comes
    // before the place.
    SetPeers(harness, ids);
    qml_test::PumpFor(50ms);
    QVERIFY(ItemWithText(RowAt(list, 30), QStringLiteral("31")));
    QCOMPARE(list->property("contentY").toDouble(), place);

    // A peer that leaves moves the rows, not the view.
    ids.erase(ids.begin());
    SetPeers(harness, ids);
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("count").toInt(), 59);
    QVERIFY(ItemWithText(RowAt(list, 30), QStringLiteral("32")));
    QCOMPARE(list->property("contentY").toDouble(), place);
}

void QmlDebugWindowWiringTests::banPanelUnbans()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SetPeers(harness, {7});
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("peersTab")));
    QVERIFY(QTest::qWaitForWindowExposed(debug.window()));
    auto* const panel = qobject_cast<QQuickItem*>(debug.child("banPanel"));
    QObject* const list = debug.child("bansList");
    QObject* const menu = debug.child("banMenu");
    QObject* const entry = debug.child("banMenuUnban");
    QVERIFY(panel);
    QVERIFY(list);
    QVERIFY(menu);
    QVERIFY(entry);
    QVERIFY(!Visible(panel));

    BanTableModel& bans = *harness.client.getBanTableModel();
    harness.node.setBanned({{"10.0.0.7/32", 1700000000}});
    bans.refresh();
    QVERIFY(Visible(panel));
    auto* const peers = qobject_cast<QQuickItem*>(debug.child("peersList"));
    QVERIFY(peers);
    QVERIFY2(peers->mapToItem(panel, QPointF(0, peers->height())).y() <= 0, "the ban list covers the peers");
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 0) != nullptr; }, qml_test::WAIT_BOUND));
    const QString until = bans.data(bans.index(0, BanTableModel::Bantime, QModelIndex()), Qt::DisplayRole).toString();
    for (const QString& text : {QStringLiteral("10.0.0.7/32"), until}) {
        QQuickItem* const cell = ItemWithText(RowAt(list, 0), text);
        QVERIFY2(cell, qPrintable(text));
        QCOMPARE(cell->property("textFormat").toInt(), int(Qt::PlainText));
    }

    // Any click in the ban list ends the selection; a right click opens its menu.
    NetworkAdapter& network = fe.provider().network();
    network.selectPeer(7);
    QVERIFY(MouseClick(RowAt(list, 0), Qt::LeftButton));
    QCOMPARE(network.selectedPeerId(), qint64(-1));
    QVERIFY(!Visible(menu));
    network.selectPeer(7);
    QVERIFY(MouseClick(RowAt(list, 0), Qt::RightButton));
    QCOMPARE(network.selectedPeerId(), qint64(-1));
    QVERIFY(qml_test::PumpUntil([&] { return Visible(menu); }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(entry), QStringLiteral("&Unban"));
    QVERIFY(QMetaObject::invokeMethod(entry, "triggered"));
    QVERIFY(SerialProbe(fe));
    const auto calls = harness.node.peerCalls();
    QCOMPARE(calls.size(), size_t(1));
    QCOMPARE(calls[0].name, std::string("unban"));
    QCOMPARE(calls[0].subnet, std::string("10.0.0.7/32"));

    harness.node.setBanned({});
    bans.refresh();
    QVERIFY(!Visible(panel));
}

void QmlDebugWindowWiringTests::detachReleasesTables()
{
    NoQuitOnLastWindow no_quit;
    auto harness = std::make_unique<qml_test::ModelHarness>();
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness->bundle());
    SetPeers(*harness, {7, 9});
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("peersTab")));
    QObject* const list = debug.child("peersList");
    QVERIFY(list);
    QCOMPARE(list->property("count").toInt(), 2);
    NetworkAdapter& network = fe.provider().network();
    network.selectPeer(7);

    fe.detachModels();
    QCOMPARE(network.peers()->rowCount(), 0);
    QCOMPARE(network.selectedPeerId(), qint64(-1));
    QTimer* const sampler = network.findChild<QTimer*>(QStringLiteral("trafficSampler"));
    QVERIFY(sampler);
    QVERIFY(!sampler->isActive());

    // The models go while the window, and its list, live on.
    ReapPool();
    harness.reset();
    qml_test::PumpFor(100ms);
    QCOMPARE(list->property("count").toInt(), 0);
    // This lays the list out, which its next frame may not have done yet.
    QVERIFY(!RowAt(list, 0));
    debug.window()->hide();
    debug.window()->show();
    qml_test::PumpFor(50ms);
}

void QmlDebugWindowWiringTests::canvasGetsSamples()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int64_t> clock{0};
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    NetworkAdapter& network = fe.provider().network();
    network.setClockForTest([&clock] { return clock.load(); });
    fe.attachModels(harness.bundle());
    QTimer* const sampler = network.findChild<QTimer*>(QStringLiteral("trafficSampler"));
    QVERIFY(sampler);
    sampler->stop();
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("trafficTab")));
    QObject* const canvas = debug.child("trafficCanvas");
    QVERIFY(canvas);

    const auto tick = [&](uint64_t received, uint64_t sent) {
        clock += 1000;
        harness.node.m_total_recv += received;
        harness.node.m_total_sent += sent;
        return QMetaObject::invokeMethod(sampler, "timeout") && SerialProbe(fe);
    };
    // The first read is the baseline.
    for (int i = 1; i <= 3; ++i) QVERIFY(tick(10240 * i, 5120 * i));
    QCOMPARE(network.samplesIn().size(), qsizetype(2));
    const QVariantList samples = ListProperty(canvas, "samplesIn");
    QCOMPARE(samples.size(), qsizetype(2));
    QCOMPARE(samples.at(0).toDouble(), 30.0);
    QCOMPARE(samples.at(1).toDouble(), 20.0);
    const QVariantList sent_samples = ListProperty(canvas, "samplesOut");
    QCOMPARE(sent_samples.size(), qsizetype(2));
    QCOMPARE(sent_samples.at(0).toDouble(), 15.0);
    QCOMPARE(sent_samples.at(1).toDouble(), 10.0);
    QCOMPARE(canvas->property("maxRate").toDouble(), 30.0);
    QCOMPARE(network.maxRate(), 30.0);

    // What the graph draws from them, in a context that writes down each point:
    // the newest sample at the right edge, 0 at the bottom, the maximum at the top.
    const QString recorder = QStringLiteral(
        "({ points: [], texts: [], beginPath: function() {}, fill: function() {}, stroke: function() {},"
        " moveTo: function(x, y) { this.points.push(x, y) }, lineTo: function(x, y) { this.points.push(x, y) },"
        " fillText: function(text, x, y) { this.texts.push(text) } })");
    const double right = canvas->property("width").toDouble() - 10;
    const double bottom = canvas->property("height").toDouble() - 10;
    QVERIFY(right > 10 && bottom > 10);
    const double second = right - (right - 10) / 800;
    const QList<double> expected{right, bottom, right, 10.0, second, bottom - (bottom - 10) * 2 / 3, second, bottom};
    const QJSValue drawn = debug.engine.evaluate(recorder);
    QVERIFY(drawn.isObject());
    QVERIFY(QMetaObject::invokeMethod(canvas, "drawSamples", Q_ARG(QVariant, QVariant::fromValue(drawn)),
                                      Q_ARG(QVariant, QVariant(samples)), Q_ARG(QVariant, QVariant(QString())),
                                      Q_ARG(QVariant, QVariant(QString()))));
    const QVariantList points = drawn.property(QStringLiteral("points")).toVariant().toList();
    QCOMPARE(points.size(), expected.size());
    for (qsizetype i = 0; i < expected.size(); ++i) {
        QVERIFY2(qAbs(points.at(i).toDouble() - expected.at(i)) < 0.01, qPrintable(points.at(i).toString()));
    }
    // The grid has a line at each step below the maximum; the finer one leaves
    // out the lines of the coarser one.
    const struct {
        double step;
        bool skip_tenth;
        const char* text;
        int lines;
    } grids[] = {{10.0, false, "10 kB/s", 2}, {1.0, true, "1 kB/s", 27}};
    for (const auto& grid : grids) {
        const QJSValue lines = debug.engine.evaluate(recorder);
        QVERIFY(QMetaObject::invokeMethod(canvas, "drawGrid", Q_ARG(QVariant, QVariant::fromValue(lines)),
                                          Q_ARG(QVariant, QVariant(grid.step)), Q_ARG(QVariant, QVariant(QString())),
                                          Q_ARG(QVariant, QVariant(grid.skip_tenth))));
        QCOMPARE(lines.property(QStringLiteral("texts")).toVariant().toStringList(),
                 QStringList{QString::fromLatin1(grid.text)});
        // Two points of two numbers for each line.
        QCOMPARE(lines.property(QStringLiteral("points")).toVariant().toList().size(), qsizetype(grid.lines * 4));
    }

    // The controls under the graph.
    QQuickItem* const content = debug.window()->contentItem();
    QVERIFY(debug.child("trafficSuppressedText"));
    QVERIFY(!Visible(debug.child("trafficSuppressedText")));
    emit harness.client.bytesChanged(5000, 7000000);
    QVERIFY(ItemWithText(content, QStringLiteral("In: 4 KB")));
    QVERIFY(ItemWithText(content, QStringLiteral("Out: 6 MB")));
    QObject* const slider = debug.child("trafficRangeSlider");
    QVERIFY(slider);
    QCOMPARE(slider->property("value").toInt(), 6);
    QCOMPARE(slider->property("from").toInt(), 1);
    QCOMPARE(slider->property("to").toInt(), 288);
    QVERIFY(ItemWithText(content, QStringLiteral("30 m")));
    QVERIFY(slider->setProperty("value", 12.0));
    QVERIFY(QMetaObject::invokeMethod(slider, "moved"));
    sampler->stop();
    QCOMPARE(network.rangeSteps(), 12);
    QVERIFY(ItemWithText(content, QStringLiteral("1 h")));
    QCOMPARE(ListProperty(canvas, "samplesIn").size(), qsizetype(0));
    for (int i = 0; i < 2; ++i) QVERIFY(tick(10240, 0));
    QCOMPARE(ListProperty(canvas, "samplesIn").size(), qsizetype(1));
    QVERIFY(ClickButton(ItemWithText(content, QStringLiteral("&Clear"))));
    sampler->stop();
    QCOMPARE(ListProperty(canvas, "samplesIn").size(), qsizetype(0));

    // What the window shows, read from a picture of it: a plain graph without
    // samples, then the two curves and the grid. 100 samples of 30 kB/s in and
    // 15 kB/s out take an eighth of the width at the right.
    auto* const graph = qobject_cast<QQuickItem*>(canvas);
    QVERIFY(graph);
    QImage picture;
    const auto pixel = [&](double x, double rate) {
        const double scale = picture.devicePixelRatio();
        const QPointF at = graph->mapToScene(QPointF(x, bottom - (bottom - 10) * rate / 30));
        return picture.pixelColor((at * scale).toPoint());
    };
    const auto near = [](const QColor& a, const QColor& b) {
        return qAbs(a.red() - b.red()) < 10 && qAbs(a.green() - b.green()) < 10 && qAbs(a.blue() - b.blue()) < 10;
    };
    const QColor plain = canvas->property("graphColor").value<QColor>();
    const QColor axis = canvas->property("axisColor").value<QColor>();
    const double in_curves = right - (right - 10) / 16;
    const double beside_curves = (10 + right) / 2;
    // Whether the column holds the color within two pixels of the rate's line.
    const auto line_at = [&](double rate, const QColor& color) {
        const double step = 30 / (bottom - 10);
        for (int i = -2; i <= 2; ++i) {
            if (near(pixel(beside_curves, rate + i * step), color)) return true;
        }
        return false;
    };
    picture = debug.window()->grabWindow();
    QVERIFY(!picture.isNull());
    QVERIFY(near(pixel(in_curves, 22.5), plain) && near(pixel(in_curves, 7.5), plain) && !line_at(10, axis));
    // Another theme repaints it without a new sample.
    const QColor other(200, 40, 160);
    QVERIFY(canvas->setProperty("graphColor", other));
    picture = debug.window()->grabWindow();
    QVERIFY2(near(pixel(in_curves, 22.5), other), "the graph kept the old theme's color");
    QVERIFY(canvas->setProperty("graphColor", plain));
    for (int i = 0; i <= 100; ++i) QVERIFY(tick(30 * 1024, 15 * 1024));
    QCOMPARE(ListProperty(canvas, "samplesOut").size(), qsizetype(100));
    picture = debug.window()->grabWindow();
    const QColor received = pixel(in_curves, 22.5);
    QVERIFY2(received.green() > received.red() + 60 && received.green() > received.blue() + 60, qPrintable(received.name()));
    const QColor both = pixel(in_curves, 7.5);
    QVERIFY2(both.red() > both.green() + 30 && both.red() > both.blue() + 60, qPrintable(both.name()));
    QVERIFY(near(pixel(beside_curves, 22.5), plain));
    QVERIFY(line_at(10, axis) && line_at(20, axis));
    QVERIFY2(line_at(0, axis), "the graph has no line along its bottom");
    // The finer grid is darker.
    QVERIFY2(line_at(5, axis.darker()) && line_at(15, axis.darker()), "the graph has no finer grid");
    QVERIFY(canvas->setProperty("axisColor", other));
    picture = debug.window()->grabWindow();
    QVERIFY2(line_at(10, other), "the grid kept the old theme's color");
}

void QmlDebugWindowWiringTests::suppressedTrafficIsTold()
{
    gArgs.ForceSetArg("-suppressnetworkgraph", "true");
    qml_test::ScopeExit restore([] { gArgs.ClearForcedArg("-suppressnetworkgraph"); });
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("trafficTab")));
    QObject* const told = debug.child("trafficSuppressedText");
    QVERIFY(told);
    QVERIFY(Visible(told));
    QVERIFY(Text(told).contains(QStringLiteral("-suppressnetworkgraph")));
}

void QmlDebugWindowWiringTests::scraperLogFollowsEnd()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    const auto add = [&harness](int lines) {
        for (int i = 0; i < lines; ++i) emit harness.client.updateScraperLog(QStringLiteral("line %1").arg(i));
    };
    add(200);
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();
    QVERIFY(ClickArea(debug.child("scraperTab")));
    QObject* const list = debug.child("scraperLogList");
    QVERIFY(list);
    const auto at_end = [list] { return list->property("atYEnd").toBool(); };
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(list, 199) != nullptr && at_end(); }, qml_test::WAIT_BOUND));
    add(20);
    QVERIFY2(qml_test::PumpUntil([&] { return RowAt(list, 219) != nullptr && at_end(); }, qml_test::WAIT_BOUND),
             "the list did not follow the new lines");

    // Moved away from its end by the user, the list stays where it is.
    QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtBeginning"));
    QVERIFY(qml_test::PumpUntil([&] { return !at_end(); }, qml_test::WAIT_BOUND));
    QVERIFY(QMetaObject::invokeMethod(list, "movementEnded"));
    const double before = list->property("contentY").toDouble();
    add(20);
    // The list scrolls only once it is laid out: here, and not at a next frame
    // that may come late.
    QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("count").toInt(), 240);
    QCOMPARE(list->property("contentY").toDouble(), before);

    // Moved back to its end, it follows again.
    QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtEnd"));
    QVERIFY(qml_test::PumpUntil(at_end, qml_test::WAIT_BOUND));
    QVERIFY(QMetaObject::invokeMethod(list, "movementEnded"));
    add(20);
    QVERIFY2(qml_test::PumpUntil([&] { return RowAt(list, 259) != nullptr && at_end(); }, qml_test::WAIT_BOUND),
             "the list does not follow the new lines again");

    // A line that comes while the user scrolls up does not take the list back.
    QVERIFY(QTest::qWaitForWindowExposed(debug.window(), qml_test::WAIT_BOUND / 1ms));
    auto* const view = qobject_cast<QQuickItem*>(list);
    QVERIFY(view);
    const auto moving = [list] { return list->property("moving").toBool(); };
    const double end = list->property("contentY").toDouble();
    const QPointF centre = view->mapToScene(QPointF(view->width() / 2, view->height() / 2));
    QWheelEvent wheel(centre, debug.window()->mapToGlobal(centre), QPoint(), QPoint(0, 120), Qt::NoButton,
                      Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(debug.window(), &wheel);
    QVERIFY(qml_test::PumpUntil([&] { return moving() && !at_end(); }, qml_test::WAIT_BOUND));
    add(1);
    QVERIFY(qml_test::PumpUntil([&] { return !moving(); }, qml_test::WAIT_BOUND));
    QVERIFY2(list->property("contentY").toDouble() < end - 1, "a new line took the list back to its end");
    add(1);
    QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
    qml_test::PumpFor(50ms);
    QVERIFY(list->property("contentY").toDouble() < end - 1);

    // A movement that stops at the end as it was before a line came: the list
    // shows the line then, and follows.
    QVERIFY(QMetaObject::invokeMethod(list, "positionViewAtEnd"));
    QVERIFY(qml_test::PumpUntil(at_end, qml_test::WAIT_BOUND));
    QVERIFY(QMetaObject::invokeMethod(list, "movementStarted"));
    const double old_end = list->property("contentY").toDouble();
    add(1);
    QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
    qml_test::PumpFor(50ms);
    QCOMPARE(list->property("contentY").toDouble(), old_end);
    QVERIFY(QMetaObject::invokeMethod(list, "movementEnded"));
    QVERIFY2(qml_test::PumpUntil([&] { return RowAt(list, 262) != nullptr && at_end(); }, qml_test::WAIT_BOUND),
             "the list does not show the line that came during the movement");
    add(1);
    QVERIFY2(qml_test::PumpUntil([&] { return RowAt(list, 263) != nullptr && at_end(); }, qml_test::WAIT_BOUND),
             "the list does not follow after the movement");

    // A full log drops a line for each new one: its count stays, and the list
    // still follows.
    const auto shown_last = [list](const QString& text) {
        QQuickItem* const row = RowAt(list, list->property("count").toInt() - 1);
        if (!row || Text(row) != text) return false;
        return row->y() + row->height() <= list->property("contentY").toDouble() + list->property("height").toDouble() + 1;
    };
    add(10000);
    QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 10000 && shown_last(QStringLiteral("line 9999")); }, qml_test::WAIT_BOUND));
    for (int i = 0; i < 40; ++i) emit harness.client.updateScraperLog(QStringLiteral("late line %1").arg(i));
    QVERIFY2(qml_test::PumpUntil([&] { return shown_last(QStringLiteral("late line 39")); }, qml_test::WAIT_BOUND),
             "the list of a full log does not follow the new lines");
    QCOMPARE(list->property("count").toInt(), 10000);

    // Moved away from its end, a full log's list keeps the lines it shows, while
    // the oldest ones are dropped.
    const auto first_shown = [list] {
        QQuickItem* item = nullptr;
        QMetaObject::invokeMethod(list, "itemAt", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(double, 5.0),
                                  Q_ARG(double, list->property("contentY").toDouble() + 5));
        return item ? Text(item) : QString();
    };
    QVERIFY(list->setProperty("contentY", list->property("contentY").toDouble() - 2000));
    QVERIFY(QMetaObject::invokeMethod(list, "movementEnded"));
    QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
    const QString shown = first_shown();
    QVERIFY(shown.startsWith(QStringLiteral("line ")));
    for (int i = 0; i < 5; ++i) emit harness.client.updateScraperLog(QStringLiteral("unseen line %1").arg(i));
    QVERIFY(QMetaObject::invokeMethod(list, "forceLayout"));
    qml_test::PumpFor(50ms);
    QCOMPARE(first_shown(), shown);
}

void QmlDebugWindowWiringTests::initialTabIsShown()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    QObject* const tabs = debug.child("debugTabRow");
    QVERIFY(tabs);
    QCOMPARE(tabs->property("currentTab").toString(), QStringLiteral("information"));
    for (const char* tab : {"traffic", "console", "scraper", "peers", "information"}) {
        QVERIFY(debug.object->setProperty("initialTab", QString::fromLatin1(tab)));
        QCOMPARE(tabs->property("currentTab").toString(), QString::fromLatin1(tab));
    }
}

void QmlDebugWindowWiringTests::nodeTextIsPlain()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    // The first connection of a node has the id 0.
    SetPeers(harness, {0}, "/<b>x</b>/");
    emit harness.client.updateScraperLog(QStringLiteral("<i>y</i>"));
    DebugWindow debug(fe);
    QVERIFY(debug.window());
    debug.window()->show();

    QVERIFY(ClickArea(debug.child("peersTab")));
    QObject* const peers = debug.child("peersList");
    QVERIFY(peers);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(peers, 0) != nullptr; }, qml_test::WAIT_BOUND));
    QQuickItem* const agent = ItemWithText(RowAt(peers, 0), QStringLiteral("<b>x</b>"));
    QVERIFY(agent);
    QCOMPARE(agent->property("textFormat").toInt(), int(Qt::PlainText));

    QObject* const heading = debug.child("peerHeading");
    QVERIFY(heading);
    QCOMPARE(Text(heading), QStringLiteral("Select a peer to view detailed information."));
    QCOMPARE(heading->property("textFormat").toInt(), int(Qt::PlainText));
    fe.provider().network().selectPeer(0);
    QCOMPARE(Text(heading), QStringLiteral("10.0.0.0:32749 (node id: 0)"));
    auto* const panel = qobject_cast<QQuickItem*>(debug.child("peerDetailPanel"));
    QVERIFY(panel);
    QQuickItem* const detail = ItemWithText(panel, QStringLiteral("<b>x</b>"));
    QVERIFY(detail);
    QCOMPARE(detail->property("textFormat").toInt(), int(Qt::PlainText));

    QVERIFY(ClickArea(debug.child("scraperTab")));
    QObject* const log = debug.child("scraperLogList");
    QVERIFY(log);
    QVERIFY(qml_test::PumpUntil([&] { return RowAt(log, 0) != nullptr; }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(RowAt(log, 0)), QStringLiteral("<i>y</i>"));
    QCOMPARE(RowAt(log, 0)->property("textFormat").toInt(), int(Qt::PlainText));
}

void QmlDebugWindowWiringTests::footerIconOpensPeers()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    QVERIFY(ClickArea(main->findChild<QObject*>(QStringLiteral("connectionIcon"))));

    QWindow* const window = OpenedDebugWindow(main);
    QVERIFY2(window, "the connection icon opened no debug window");
    QObject* const tabs = window->findChild<QObject*>(QStringLiteral("debugTabRow"));
    QVERIFY(window->isVisible());
    QCOMPARE(tabs->property("currentTab").toString(), QStringLiteral("peers"));

    QVERIFY(ClickArea(window->findChild<QObject*>(QStringLiteral("informationTab"))));
    QCOMPARE(tabs->property("currentTab").toString(), QStringLiteral("information"));
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window));
    QTest::keyClick(window, Qt::Key_PageDown);
    QCOMPARE(tabs->property("currentTab").toString(), QStringLiteral("traffic"));
}

void QmlDebugWindowWiringTests::debugWindowOutlivesSettings()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    QTimer* const timer = harness.client.getPeerTableModel()->findChild<QTimer*>();
    QVERIFY(timer);
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    QObject* const menu = main->findChild<QObject*>(QStringLiteral("tabMenu"));
    QObject* const loader = main->findChild<QObject*>(QStringLiteral("viewLoader"));
    QVERIFY(menu);
    QVERIFY(loader);

    QVERIFY(QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(QStringLiteral("SettingsView.qml")))));
    QObject* button = nullptr;
    QVERIFY(qml_test::PumpUntil(
        [&] {
            button = main->findChild<QObject*>(QStringLiteral("debugConsoleButton"));
            return button != nullptr;
        },
        qml_test::WAIT_BOUND));
    const QPointer<QObject> view = loader->property("item").value<QObject*>();
    QVERIFY(view);
    QVERIFY(!timer->isActive());
    QVERIFY(ClickArea(button, "pressed(QQuickMouseEvent*)"));
    const QPointer<QWindow> window = OpenedDebugWindow(main);
    QVERIFY2(window, "the Settings button opened no debug window");
    QCOMPARE(window->findChild<QObject*>(QStringLiteral("debugTabRow"))->property("currentTab").toString(),
             QStringLiteral("information"));
    QVERIFY(qml_test::PumpUntil([timer] { return timer->isActive(); }, qml_test::WAIT_BOUND));

    QVERIFY(SerialProbe(fe));
    ClientStatus& status = fe.provider().clientStatus();
    QObject* const blocks = window->findChild<QObject*>(QStringLiteral("debugBlocksValue"));
    QVERIFY(blocks);
    emit harness.client.numBlocksChanged(90, 120);
    QVERIFY(qml_test::PumpUntil([&] { return status.numBlocks() == 90; }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(blocks), QStringLiteral("90"));

    QVERIFY(QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(QStringLiteral("OverviewView.qml")))));
    QVERIFY2(PumpUntilGone(view), "the settings screen was not destroyed");
    // Whatever only the screen's context kept alive goes now: it is deleted
    // later, which no event loop runs here.
    QQmlEngine* const engine = qmlEngine(window.data());
    QVERIFY(engine);
    engine->collectGarbage();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    qml_test::PumpFor(50ms);
    QVERIFY2(window, "the debug window went with the settings screen");
    QVERIFY(window->isVisible());
    QVERIFY2(timer->isActive(), "the refresh stopped when the main window changed to another screen");
    emit harness.client.numBlocksChanged(91, 120);
    QVERIFY(qml_test::PumpUntil([&] { return status.numBlocks() == 91; }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(blocks), QStringLiteral("91"));
    QVERIFY(ClickArea(window->findChild<QObject*>(QStringLiteral("trafficTab"))));
    QCOMPARE(window->findChild<QObject*>(QStringLiteral("debugTabRow"))->property("currentTab").toString(),
             QStringLiteral("traffic"));
    window->hide();
    QVERIFY2(qml_test::PumpUntil([timer] { return !timer->isActive(); }, qml_test::WAIT_BOUND),
             "the window was not counted down when it was hidden");
}

void QmlDebugWindowWiringTests::missingFileOpensNoWindow()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    const auto windows = QGuiApplication::topLevelWindows().size();

    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });
    // The second file loads, but nothing can be created from it.
    QTemporaryDir dir;
    QFile file(dir.filePath(QStringLiteral("NeedsAProperty.qml")));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("import QtQuick\nItem { required property int neverGiven }\n") > 0);
    file.close();
    for (const QString& name : {QStringLiteral("NoSuchWindow.qml"), QUrl::fromLocalFile(file.fileName()).toString()}) {
        g_messages.clear();
        QVariant opened = QVariant::fromValue(main);
        QVERIFY(QMetaObject::invokeMethod(main, "openWindow", Q_RETURN_ARG(QVariant, opened), Q_ARG(QVariant, QVariant(name)),
                                          Q_ARG(QVariant, QVariant(QVariantMap()))));
        QVERIFY2(!opened.value<QObject*>(), qPrintable(name));
        const QString line = QStringLiteral("MainWindow: \"%1\" could not be opened").arg(name);
        QVERIFY2(g_messages.filter(line).size() == 1, qPrintable(g_messages.join(QLatin1Char('\n'))));
        QCOMPARE(QGuiApplication::topLevelWindows().size(), windows);
    }
}

void QmlDebugWindowWiringTests::closedWindowIsDestroyed()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    QVERIFY(ClickArea(main->findChild<QObject*>(QStringLiteral("connectionIcon"))));
    const QPointer<QWindow> window = OpenedDebugWindow(main);
    QVERIFY2(window, "the connection icon opened no debug window");
    const QPointer<QObject> object = window.data();

    // Hidden and not closed, as with the main window in the tray.
    window->hide();
    qml_test::PumpFor(50ms);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY2(window, "a window that was only hidden was destroyed");

    // Closed, and shown again before its closing has finished.
    window->show();
    QVERIFY(window->close());
    window->show();
    qml_test::PumpFor(50ms);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY2(window, "a window that was shown again was destroyed");

    QVERIFY(window->close());
    QVERIFY2(PumpUntilGone(object), "the closed window was not destroyed");
    QVERIFY(!OpenedDebugWindow(main));
}

void QmlDebugWindowWiringTests::openedWindowStaysBelowModal()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    auto* const main = fe.rootObject()->property("mainWindow").value<QObject*>();
    QVERIFY(main);
    fe.provider().shell().notifyCoreMessage(QStringLiteral("caption"), QStringLiteral("message"), true);
    QVERIFY(qml_test::PumpUntil(
        [] { return QGuiApplication::modalWindow() && QGuiApplication::focusWindow() == QGuiApplication::modalWindow(); },
        qml_test::WAIT_BOUND));
    const QPointer<QWindow> modal = QGuiApplication::modalWindow();

    // The offscreen platform reports no stacking, so the activation, which goes
    // with each raise, stands for it.
    QVERIFY(ClickArea(main->findChild<QObject*>(QStringLiteral("connectionIcon"))));
    QWindow* const window = OpenedDebugWindow(main);
    QVERIFY(window);
    qml_test::PumpFor(50ms);
    QVERIFY(window->isVisible());
    QVERIFY(modal && modal->isVisible());
    QVERIFY2(QGuiApplication::focusWindow() == modal.data(), "the opened window covers the modal window that blocks it");
    QVERIFY(modal->close());
}
