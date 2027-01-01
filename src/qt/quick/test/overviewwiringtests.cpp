// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "overviewwiringtests.h"

#include "historyfakes.h"
#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <amount.h>
#include <clientversion.h>
#include <interfaces/wallet.h>
#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <qt/bitcoinunits.h>
#include <qt/guiipcinfo.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/quick/aboutinfo.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/transactionhistory.h>
#include <qt/quick/walletsummary.h>
#include <util.h>

#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QList>
#include <QLocale>
#include <QMetaMethod>
#include <QMetaObject>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QTimer>
#include <QTranslator>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QWindow>
#include <QtGlobal>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! Text.PlainText: QQuickText::PlainText has Qt::PlainText's value.
constexpr int PLAIN_TEXT = Qt::PlainText;

//! Every message Qt's message handler receives while CollectMessage is
//! installed; the previous handler still gets each message.
QStringList g_messages;
QtMessageHandler g_previous_handler = nullptr;

void CollectMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    g_messages << message;
    if (g_previous_handler) g_previous_handler(type, context, message);
}

//! The collected messages that name one of `files` under the root's module.
QStringList MessagesNaming(const QStringList& files)
{
    QStringList problems;
    for (const QString& message : std::as_const(g_messages)) {
        for (const QString& file : files) {
            if (message.contains(QStringLiteral("qrc:/qt/qml/Gridcoin/App/") + file)) problems << message;
        }
    }
    return problems;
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

//! An object the root holds in the QML property `name`.
QObject* RootProperty(QmlFrontEnd& fe, const char* name)
{
    QObject* root = fe.rootObject();
    return root ? root->property(name).value<QObject*>() : nullptr;
}

//! The object named `name` under the main window.
QObject* MainItem(QmlFrontEnd& fe, const char* name)
{
    QObject* main = RootProperty(fe, "mainWindow");
    return main ? main->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
}

//! The object named `name` under the About window.
QObject* AboutItem(QmlFrontEnd& fe, const char* name)
{
    QObject* about = RootProperty(fe, "aboutWindow");
    return about ? about->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
}

//! The version windows a window holds as children.
QList<QObject*> VersionWindows(QObject* window)
{
    return window ? window->findChildren<QObject*>(QStringLiteral("versionInfoWindow")) : QList<QObject*>();
}

QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QString();
}

bool Visible(QObject* object)
{
    return object && object->property("visible").toBool();
}

QString ImageSource(QObject* object)
{
    return object ? object->property("imageSource").toUrl().toString() : QString();
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, 2s);
}

//! Clicks the centre of an item with a real mouse press and release on its
//! window.
bool MouseClick(QObject* object, Qt::MouseButton button = Qt::LeftButton)
{
    QQuickItem* item = qobject_cast<QQuickItem*>(object);
    if (!item || !item->window()) return false;
    const QPointF centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QTest::mouseClick(item->window(), button, Qt::NoModifier, centre.toPoint());
    return true;
}

//! Joins the global pool, so no pooled read outlives the harness's fakes.
void ReapPool()
{
    QThreadPool::globalInstance()->waitForDone();
}

//! A translator that marks the strings of its contexts with "[<context>] ",
//! so a test can tell which context a string was looked up in.
class MarkingTranslator : public QTranslator
{
public:
    explicit MarkingTranslator(QStringList contexts) : m_contexts(std::move(contexts)) {}

    QString translate(const char* context, const char* source_text, const char* disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        const QString name = QString::fromLatin1(context);
        if (!m_contexts.contains(name)) return QString();
        return QStringLiteral("[%1] ").arg(name) + QString::fromUtf8(source_text);
    }

    bool isEmpty() const override { return false; }

private:
    QStringList m_contexts;
};

//! The time of a history test's oldest transaction.
constexpr int64_t HISTORY_T0 = 1700000000;

//! Stops the wallet model's periodic drain, so no history test passes because
//! it came at the right time, and gives the main window a size its lists have
//! rows in: offscreen on Qt 6.4.2 it is 1 pixel wide.
bool PrepareHistoryWindow(QmlFrontEnd& fe, qml_test::ModelHarness& harness)
{
    const auto timers = harness.wallet_model.findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly);
    for (QTimer* timer : timers) timer->stop();
    QQuickWindow* window = qobject_cast<QQuickWindow*>(RootProperty(fe, "mainWindow"));
    if (!window) return false;
    window->resize(1000, 700);
    return qml_test::PumpUntil([window] { return window->width() == 1000 && window->height() == 700; }, qml_test::WAIT_BOUND);
}

//! Selects a screen in the tab menu, as a click on its entry does, and returns
//! the view once it is loaded.
QObject* OpenView(QmlFrontEnd& fe, const QString& path)
{
    QObject* menu = MainItem(fe, "tabMenu");
    QObject* loader = MainItem(fe, "viewLoader");
    if (!menu || !loader) return nullptr;
    if (!QMetaObject::invokeMethod(menu, "select", Q_ARG(QVariant, QVariant(path)))) return nullptr;
    QObject* view = nullptr;
    qml_test::PumpUntil(
        [&] {
            if (!loader->property("source").toUrl().toString().endsWith(path)) return false;
            view = loader->property("item").value<QObject*>();
            return view != nullptr;
        },
        qml_test::WAIT_BOUND);
    return view;
}

//! Emits a mouse area's clicked signal; the handlers read no event.
bool ClickArea(QObject* area)
{
    if (!area) return false;
    const int index = area->metaObject()->indexOfSignal("clicked(QQuickMouseEvent*)");
    if (index < 0) return false;
    void* no_event = nullptr;
    return area->metaObject()->method(index).invoke(area, Qt::DirectConnection,
                                                    QGenericArgument("QQuickMouseEvent*", &no_event));
}

//! The delegate the list shows for `row`, once it exists.
QQuickItem* ListRow(QObject* list, int row)
{
    QQuickItem* item = nullptr;
    if (!list) return item;
    qml_test::PumpUntil(
        [&] {
            item = nullptr;
            // The list applies a change of its model only when it is laid out.
            QMetaObject::invokeMethod(list, "forceLayout");
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, row));
            return item != nullptr;
        },
        qml_test::WAIT_BOUND);
    return item;
}

//! Adds the column areas of a table header under `item`: a Repeater's items
//! are found among the visual children only.
void AddColumns(QQuickItem* item, QList<QQuickItem*>& columns)
{
    for (QQuickItem* child : item->childItems()) {
        if (child->property("ascending").isValid()) {
            columns << child;
        } else {
            AddColumns(child, columns);
        }
    }
}

//! A table header's column areas, from the left.
QList<QQuickItem*> Columns(QObject* header)
{
    QList<QQuickItem*> columns;
    if (QQuickItem* item = qobject_cast<QQuickItem*>(header)) AddColumns(item, columns);
    std::stable_sort(columns.begin(), columns.end(),
                     [](const QQuickItem* a, const QQuickItem* b) { return a->x() < b->x(); });
    return columns;
}

bool ClickColumn(QObject* header, int column)
{
    return ClickArea(Columns(header).value(column));
}

//! What a header shows: its active column and the arrow there, "4 up"; "" when
//! the active column has no arrow.
QString Arrow(QObject* header)
{
    const int active = header->property("currentSortIndex").toInt();
    QQuickItem* column = Columns(header).value(active);
    if (!column) return QString();
    for (QQuickItem* child : column->childItems()) {
        const QString source = child->property("source").toUrl().toString();
        if (source.contains(QStringLiteral("ic_arrow_up"))) return QStringLiteral("%1 up").arg(active);
        if (source.contains(QStringLiteral("ic_arrow_down"))) return QStringLiteral("%1 down").arg(active);
    }
    return QString();
}

//! Sets a header's list of columns again, which rebuilds its delegates.
bool RebuildColumns(QObject* header)
{
    const QVariant columns = header->property("model");
    return header->setProperty("model", QVariant()) && Columns(header).isEmpty() &&
           header->setProperty("model", columns);
}

//! The real root over the models and `source`, with the history page open.
class HistoryPage
{
public:
    explicit HistoryPage(qml_test::StoreTxSource& source,
                         std::unique_ptr<qt_test::QmlFakeWallet> wallet = std::make_unique<qt_test::QmlFakeWallet>())
        : harness(std::move(wallet), &source),
          fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        ready = Preamble(fe, harness) && PrepareHistoryWindow(fe, harness) &&
                OpenView(fe, QStringLiteral("HistoryView.qml")) && list();
    }
    ~HistoryPage() { fe.detachModels(); }
    HistoryPage(const HistoryPage&) = delete;
    HistoryPage& operator=(const HistoryPage&) = delete;

    TransactionHistory& history() { return fe.provider().transactionHistory(); }
    QObject* list() { return MainItem(fe, "historyList"); }
    //! Pumps until no view change and no lookup is on its way.
    bool settle()
    {
        return qml_test::PumpUntil([this] { return !history().busy(); }, qml_test::WAIT_BOUND);
    }

private:
    // In the order of the cases that set these up themselves: the front end
    // goes first, and the pool is joined while the models are still there.
    NoQuitOnLastWindow no_quit;

public:
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap{ReapPool};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    //! Whether the page is open and has its list.
    bool ready{false};
};

//! A wallet with an address book.
class BookWallet : public qt_test::QmlFakeWallet
{
public:
    explicit BookWallet(std::vector<interfaces::WalletAddress> entries) : m_entries(std::move(entries)) {}
    std::vector<interfaces::WalletAddress> getAddresses() override { return m_entries; }

private:
    const std::vector<interfaces::WalletAddress> m_entries;
};

//! Triggers the item `name` under the main window, as a click on it does; false
//! while it is off.
bool Trigger(QmlFrontEnd& fe, const char* name, const char* signal = "clicked")
{
    QObject* item = MainItem(fe, name);
    return item && item->property("enabled").toBool() && QMetaObject::invokeMethod(item, signal);
}

//! Waits until the popup `name` is open, or closed.
bool Shown(QmlFrontEnd& fe, const char* name, bool shown = true)
{
    return qml_test::PumpUntil(
        [&] {
            QObject* popup = MainItem(fe, name);
            return popup && popup->property(shown ? "opened" : "visible").toBool() == shown;
        },
        qml_test::WAIT_BOUND);
}

//! How far a list is scrolled down.
qreal ScrolledBy(QObject* list)
{
    return list->property("contentY").toReal() - list->property("originY").toReal();
}

//! Pumps until the whole of `row` is inside the history list.
bool ShowsRow(QObject* list, int row)
{
    if (!list) return false;
    return qml_test::PumpUntil(
        [&] {
            const qreal height = list->property("height").toReal();
            return height > 0 && ScrolledBy(list) <= row * 25 && (row + 1) * 25 <= ScrolledBy(list) + height;
        },
        qml_test::WAIT_BOUND);
}

//! The values that are not empty of the property `name` of the items under
//! `item`, in the order they are declared.
QStringList Values(QQuickItem* item, const char* name)
{
    QStringList values;
    for (QQuickItem* child : item->childItems()) {
        const QString value = child->property(name).toString();
        if (!value.isEmpty()) values << value;
        values << Values(child, name);
    }
    return values;
}

} // namespace

void QmlOverviewWiringTests::overviewShowsAdapters()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::vector<TransactionRecord> rows(2);
    rows[0].address = "first";
    rows[0].credit = COIN;
    rows[1].address = "second";
    rows[1].credit = 2 * COIN;
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);
    harness.researcher_context.m_snapshot.accrual_near_limit = 100;
    harness.researcher_context.m_snapshot.accrual = 150;
    harness.pushResearcher();
    // A row of the recent list logs as the list drops it, after every other
    // check here has passed, so the messages are collected until the models are
    // detached and the root is gone.
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");

    emit harness.wallet_model.balanceChanged(1 * COIN, 2 * COIN, 3 * COIN, 4 * COIN);
    QObject* available = MainItem(fe, "availableValue");
    QObject* immature = MainItem(fe, "immatureValue");
    QObject* total = MainItem(fe, "totalValue");
    QVERIFY(available);
    QVERIFY(immature);
    QVERIFY(total);
    QCOMPARE(Text(available), QStringLiteral("1.00 GRC"));
    QVERIFY(Visible(immature));
    QCOMPARE(Text(immature), QStringLiteral("4.00 GRC"));
    QCOMPARE(Text(total), QStringLiteral("10.00 GRC"));

    // No connections, so not in sync.
    emit harness.client.numBlocksChanged(90, 100);
    QObject* blocks = MainItem(fe, "blocksValue");
    QVERIFY(blocks);
    QVERIFY2(qml_test::PumpUntil([&] { return Text(blocks) == QStringLiteral("90 of 100 (90%)"); }, 2s),
             qPrintable(Text(blocks)));

    QObject* list = MainItem(fe, "recentTransactionList");
    QVERIFY(list);
    QVERIFY(qml_test::PumpUntil([&] { return list->property("count").toInt() == 2; }, 2s));

    QObject* near_limit = MainItem(fe, "nearLimitIcon");
    QVERIFY(near_limit);
    QVERIFY(Visible(near_limit));

    // Masked: the list is hidden behind the privacy text.
    fe.provider().walletSummary().setMaskValues(true);
    QObject* nothing_yet = MainItem(fe, "nothingYet");
    QVERIFY(nothing_yet);
    QVERIFY(!Visible(list));
    QVERIFY(Visible(nothing_yet));
    bool privacy_text = false;
    for (QObject* child : nothing_yet->findChildren<QObject*>()) {
        if (child->property("text").toString() == QStringLiteral("Privacy Enabled...")) privacy_text = true;
    }
    QVERIFY2(privacy_text, "no child of nothingYet reads \"Privacy Enabled...\"");

    fe.detachModels();
    fe.destroyMain();
    const QStringList problems = MessagesNaming({QStringLiteral("RecentTransactionItem.qml")});
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlOverviewWiringTests::untrustedTextIsPlain()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    harness.voting_manager.setCurrentPollTitle("<img src='http://127.0.0.1:1/x'>");
    // Polls wait for the sync (VotingModel::available).
    harness.pushSynced();
    // A receive from other shows its address, and a labelled receive with
    // address its label; both texts are markup that must stay plain.
    std::vector<TransactionRecord> rows(2);
    rows[0].type = TransactionRecord::RecvFromOther;
    rows[0].address = "<b>a</b>";
    rows[0].credit = COIN;
    rows[1].type = TransactionRecord::RecvWithAddress;
    rows[1].label = "<b>L</b>";
    rows[1].address = "<i>addr</i>";
    rows[1].credit = COIN;
    harness.tx_source.setRows(GRC::VIEW_OVERVIEW, rows);
    harness.node.setWarnings("<b>w</b>");
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");

    QObject* polls = MainItem(fe, "pollsInfo");
    QObject* footer = MainItem(fe, "footerMessage");
    QObject* list = MainItem(fe, "recentTransactionList");
    QVERIFY(polls);
    QVERIFY(footer);
    QVERIFY(list);
    QQuickItem* delegate = nullptr;
    QVERIFY2(qml_test::PumpUntil(
                 [&] {
                     delegate = nullptr;
                     QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, delegate), Q_ARG(int, 0));
                     return Text(polls).contains(QStringLiteral("<img")) &&
                            Text(footer).contains(QStringLiteral("<b>w</b>")) && delegate;
                 },
                 2s),
             "the poll title, the footer warnings or the first delegate did not arrive");
    QObject* address = delegate->findChild<QObject*>(QStringLiteral("addressLabel"));
    QVERIFY(address);
    QVERIFY2(Text(address).contains(QStringLiteral("<b>a</b>")), qPrintable(Text(address)));

    QCOMPARE(polls->property("textFormat").toInt(), PLAIN_TEXT);
    QCOMPARE(address->property("textFormat").toInt(), PLAIN_TEXT);
    QCOMPARE(footer->property("textFormat").toInt(), PLAIN_TEXT);

    // The labelled row shows its label and a space (the display-addresses
    // option is off in a fresh harness), not its address.
    QQuickItem* second = nullptr;
    QVERIFY2(qml_test::PumpUntil(
                 [&] {
                     second = nullptr;
                     QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, second), Q_ARG(int, 1));
                     return list->property("count").toInt() == 2 && second;
                 },
                 2s),
             "the second delegate did not arrive");
    QObject* labelled = second->findChild<QObject*>(QStringLiteral("addressLabel"));
    QVERIFY(labelled);
    QCOMPARE(Text(labelled), QStringLiteral("<b>L</b> "));
    QVERIFY2(!Text(labelled).contains(QStringLiteral("<i>addr</i>")), qPrintable(Text(labelled)));
    QCOMPARE(labelled->property("textFormat").toInt(), PLAIN_TEXT);

    fe.detachModels();
    fe.destroyMain();
    const QStringList problems = MessagesNaming({QStringLiteral("RecentTransactionItem.qml")});
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlOverviewWiringTests::footerFollowsState()
{
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_testnet = true;
        harness.wallet().m_lock_state.crypted = true;
        harness.wallet().m_lock_state.locked = true;
        harness.researcher_context.m_snapshot.configured_for_noncruncher_mode = true;
        harness.pushResearcher();
        harness.node.setWarnings("W");
        // The pushed copy's staking flag is false by default.
        harness.pushMinerErrors("E");

        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");

        QObject* testnet = MainItem(fe, "testNetMarker");
        QObject* connection = MainItem(fe, "connectionIcon");
        QObject* lock = MainItem(fe, "lockIcon");
        QObject* beacon = MainItem(fe, "beaconIcon");
        QObject* message = MainItem(fe, "footerMessage");
        QVERIFY(testnet);
        QVERIFY(connection);
        QVERIFY(lock);
        QVERIFY(beacon);
        QVERIFY(message);

        // The hydrate's delivery.
        QVERIFY2(qml_test::PumpUntil([&] { return Text(message).contains(QStringLiteral("Miner: E")); }, 2s),
                 qPrintable(Text(message)));
        QVERIFY(Visible(testnet));
        QVERIFY2(ImageSource(connection).endsWith(QStringLiteral("ic_connection_na_light.svg")) ||
                     ImageSource(connection).endsWith(QStringLiteral("ic_connection_na_dark.svg")),
                 qPrintable(ImageSource(connection)));
        QCOMPARE(Text(connection), fe.provider().clientStatus().connectionToolTip());
        QVERIFY2(qml_test::PumpUntil(
                     [&] {
                         return ImageSource(lock).endsWith(QStringLiteral("ic_locked_light.svg")) ||
                                ImageSource(lock).endsWith(QStringLiteral("ic_locked_dark.svg"));
                     },
                     2s),
                 qPrintable(ImageSource(lock)));
        QVERIFY(!Visible(beacon));
        // A literal from ClientModel's formula, not the bound property.
        QVERIFY2(Text(message).startsWith(QStringLiteral("W")), qPrintable(Text(message)));

        // A status read with no connections still updates the warnings.
        QVERIFY(SerialProbe(fe.callRunner()));
        harness.node.setWarnings("W2");
        emit harness.client.numConnectionsChanged(0);
        QVERIFY2(qml_test::PumpUntil([&] { return Text(message).startsWith(QStringLiteral("W2")); }, 2s),
                 qPrintable(Text(message)));
    }

    // Unknown until the lock state is read.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        qt_test::FakeLatch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            harness.wallet().m_lock_state_latch = nullptr;
        });
        harness.wallet().m_lock_state_latch = &latch;
        QVERIFY2(Preamble(fe, harness), "the root did not load");

        QObject* lock = MainItem(fe, "lockIcon");
        QVERIFY(lock);
        QCOMPARE(ImageSource(lock), QString());
        QCOMPARE(Text(lock), QStringLiteral("The wallet's lock state is not known yet."));
        latch.open = true;
        // The fake wallet is unencrypted: the alert image, unlike Widgets,
        // which shows the open lock an unlocked wallet shows.
        QVERIFY2(qml_test::PumpUntil(
                     [&] { return ImageSource(lock) == QStringLiteral("qrc:/icons/generic/ic_alert.svg"); }, 2s),
                 qPrintable(ImageSource(lock)));
        // A fully unlocked wallet keeps the open lock.
        emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unlocked);
        QVERIFY2(qml_test::PumpUntil([&] { return ImageSource(lock).endsWith(QStringLiteral("ic_unlocked.svg")); }, 2s),
                 qPrintable(ImageSource(lock)));
    }
}

void QmlOverviewWiringTests::buildBannerFromShellState()
{
    GuiIpcInfo mismatch;
    mismatch.active = true;
    mismatch.git_commit_mismatch = true;
    mismatch.gui_version = QStringLiteral("aaa");
    mismatch.node_version = QStringLiteral("bbb");

    // Without the mismatch the banner is hidden.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        QObject* banner = MainItem(fe, "buildBanner");
        QVERIFY(banner);
        QVERIFY(!Visible(banner));
    }

    // Set before showMain, as GuiMain sets it: shown, then dismissed.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.createSplash();
        fe.construct();
        QVERIFY2(fe.rootObject(), "the root did not load");
        fe.setIpcConnectionInfo(mismatch);
        fe.attachModels(harness.bundle());
        fe.showMain(false);

        QObject* banner = MainItem(fe, "buildBanner");
        QObject* text = MainItem(fe, "buildBannerText");
        QObject* dismiss = MainItem(fe, "buildBannerDismiss");
        QVERIFY(banner);
        QVERIFY(text);
        QVERIFY(dismiss);
        QVERIFY(Visible(banner));
        QCOMPARE(Text(text), QStringLiteral("The GUI (aaa) and the Gridcoin daemon (bbb) were built from different "
                                            "commits. Mixed builds can behave unexpectedly."));
        QVERIFY(QMetaObject::invokeMethod(dismiss, "clicked"));
        QVERIFY(qml_test::PumpUntil([&] { return !Visible(banner); }, 2s));
    }

    // The strings are looked up in the Widgets twins' contexts.
    {
        NoQuitOnLastWindow no_quit;
        MarkingTranslator translator({QStringLiteral("BitcoinGUI"), QStringLiteral("OverviewPage")});
        QCoreApplication::installTranslator(&translator);
        qml_test::ScopeExit remove_translator([&translator] { QCoreApplication::removeTranslator(&translator); });
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.createSplash();
        fe.construct();
        QVERIFY2(fe.rootObject(), "the root did not load");
        fe.setIpcConnectionInfo(mismatch);
        fe.attachModels(harness.bundle());
        fe.showMain(false);

        QObject* text = MainItem(fe, "buildBannerText");
        QObject* dismiss = MainItem(fe, "buildBannerDismiss");
        QVERIFY(text);
        QVERIFY(dismiss);
        QCOMPARE(Text(text), QStringLiteral("[BitcoinGUI] The GUI (aaa) and the Gridcoin daemon (bbb) were built "
                                            "from different commits. Mixed builds can behave unexpectedly."));
        QCOMPARE(Text(dismiss), QStringLiteral("[BitcoinGUI] Dismiss"));

        QObject* wallet_out_of_sync = MainItem(fe, "walletOutOfSync");
        QObject* transactions_out_of_sync = MainItem(fe, "transactionsOutOfSync");
        QObject* immature_label = MainItem(fe, "immatureLabel");
        QVERIFY(wallet_out_of_sync);
        QVERIFY(transactions_out_of_sync);
        QVERIFY(immature_label);
        QVERIFY(qml_test::PumpUntil([&] { return Visible(wallet_out_of_sync); }, 2s));
        QCOMPARE(Text(wallet_out_of_sync), QStringLiteral("[OverviewPage] Out of Sync"));
        QCOMPARE(Text(transactions_out_of_sync), QStringLiteral("[OverviewPage] Out of Sync"));
        QCOMPARE(Text(immature_label), QStringLiteral("[OverviewPage] Immature:"));

        QObject* overview = MainItem(fe, "overviewView");
        QVERIFY(overview);
        const QList<QObject*> copy_items = overview->findChildren<QObject*>(QStringLiteral("copyAmountItem"));
        QVERIFY2(!copy_items.isEmpty(), "no copyAmountItem under overviewView");
        QCOMPARE(Text(copy_items.first()), QStringLiteral("[OverviewPage] Copy amount"));
    }
}

void QmlOverviewWiringTests::pollTitleNavigates()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    harness.voting_manager.setCurrentPollTitle("A poll");
    // Polls wait for the sync (VotingModel::available).
    harness.pushSynced();
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");

    QObject* polls = MainItem(fe, "pollsInfo");
    QObject* loader = MainItem(fe, "viewLoader");
    QObject* menu = MainItem(fe, "tabMenu");
    QObject* menu_list = MainItem(fe, "menuList");
    QVERIFY(polls);
    QVERIFY(loader);
    QVERIFY(menu);
    QVERIFY(menu_list);
    QVERIFY(qml_test::PumpUntil([&] { return Text(polls) == QStringLiteral("A poll"); }, 2s));

    // Offscreen on Qt 6.4.2 the main window is 1 pixel wide, so a real click
    // on the poll title lands outside it: the area's clicked signal is
    // emitted through its meta-object instead (the handler reads no event).
    QObject* area = MainItem(fe, "pollTitleArea");
    QVERIFY2(area, "pollTitleArea was not found");
    const int clicked_index = area->metaObject()->indexOfSignal("clicked(QQuickMouseEvent*)");
    QVERIFY(clicked_index >= 0);
    // The menu is a QML object, so its signal has no member pointer: the spy
    // takes the signal's meta-method.
    const int menu_clicked_index = menu->metaObject()->indexOfSignal("menuButtonClicked(QString)");
    QVERIFY(menu_clicked_index >= 0);
    QSignalSpy clicked(menu, menu->metaObject()->method(menu_clicked_index));
    QVERIFY(clicked.isValid());
    void* no_event = nullptr;
    QVERIFY(area->metaObject()->method(clicked_index).invoke(area, Qt::DirectConnection,
                                                             QGenericArgument("QQuickMouseEvent*", &no_event)));
    QVERIFY2(qml_test::PumpUntil(
                 [&] { return loader->property("source").toUrl().toString().endsWith(QStringLiteral("PollView.qml")); },
                 2s),
             qPrintable(loader->property("source").toUrl().toString()));
    QCOMPARE(menu_list->property("currentIndex").toInt(), 5);
    QCOMPARE(clicked.count(), 1);
}

void QmlOverviewWiringTests::aboutWindowBindings()
{
    const QString year = QString::fromLatin1(COPYRIGHT_YEAR);

    // The version, the copyright, the disabled button and the multiprocess
    // section, on a node that is not on mainnet.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.setClientVersion("v1.0");
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        GuiIpcInfo info;
        info.active = true;
        info.node_identity = QStringLiteral("<b>x</b>");
        fe.setIpcConnectionInfo(info);

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { return !Text(AboutItem(fe, "versionText")).isEmpty(); }, 2s));
        QCOMPARE(Text(AboutItem(fe, "versionText")), QStringLiteral("v1.0"));
        QVERIFY2(Text(AboutItem(fe, "copyrightText")).contains(year), qPrintable(Text(AboutItem(fe, "copyrightText"))));
        QObject* button = AboutItem(fe, "versionInfoButton");
        QVERIFY(button);
        QVERIFY(!button->property("enabled").toBool());
        QObject* ipc = AboutItem(fe, "ipcSection");
        QVERIFY(ipc);
        QVERIFY(Visible(ipc));
        QCOMPARE(ipc->property("textFormat").toInt(), PLAIN_TEXT);
        QVERIFY2(Text(ipc).contains(QStringLiteral("<b>x</b>")), qPrintable(Text(ipc)));
    }

    // Mainnet: the button's check opens a version window with the result; a
    // result with another id opens none.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        harness.node.setLatestVersion(interfaces::LatestVersionInfo{"v9.9", "d<b>", 2});
        g_messages.clear();
        g_previous_handler = qInstallMessageHandler(CollectMessage);
        qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { QObject* b = AboutItem(fe, "versionInfoButton"); return b && b->property("enabled").toBool(); }, 2s));
        QSignalSpy finished(&fe.provider().aboutInfo(), &AboutInfo::updateCheckFinished);
        QObject* button = AboutItem(fe, "versionInfoButton");
        QQuickWindow* about_window = qobject_cast<QQuickWindow*>(RootProperty(fe, "aboutWindow"));
        QVERIFY(about_window);
        QVERIFY(QTest::qWaitForWindowExposed(about_window));
        QVERIFY(MouseClick(button));
        ReapPool();
        QVERIFY2(qml_test::PumpUntil(
                     [&] {
                         const QList<QObject*> windows = VersionWindows(about_window);
                         return finished.count() == 1 && windows.size() == 1 && Visible(windows.first());
                     },
                     2s),
                 "the result opened no visible version window");
        QObject* version_window = VersionWindows(about_window).first();
        QCOMPARE(Text(version_window->findChild<QObject*>(QStringLiteral("versionInfoVersion"))), QStringLiteral("v9.9"));
        QObject* details = version_window->findChild<QObject*>(QStringLiteral("versionInfoDetails"));
        QVERIFY(details);
        QVERIFY(Text(details).contains(QStringLiteral("d<b>")));
        QCOMPARE(details->property("textFormat").toInt(), PLAIN_TEXT);

        const quint64 id = finished.at(0).at(0).toULongLong();
        emit fe.provider().aboutInfo().updateCheckFinished(id + 1, QStringLiteral("v0.0"), QString(), 0);
        qml_test::PumpFor(100ms);
        QCOMPARE(VersionWindows(about_window).size(), qsizetype(1));
        QCOMPARE(Text(VersionWindows(about_window).first()->findChild<QObject*>(QStringLiteral("versionInfoVersion"))),
                 QStringLiteral("v9.9"));
        const QStringList problems = MessagesNaming({QStringLiteral("AboutWindow.qml"), QStringLiteral("VersionInfoWindow.qml")});
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
    }

    // A result that arrives after its About window closed opens nothing there.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        harness.node.setLatestVersion(interfaces::LatestVersionInfo{"v9.9", "d<b>", 2});
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        qml_test::Latch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            ReapPool();
            harness.node.m_update_check_latch = nullptr;
        });
        QVERIFY2(Preamble(fe, harness), "the root did not load");

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { QObject* b = AboutItem(fe, "versionInfoButton"); return b && b->property("enabled").toBool(); }, 2s));
        QSignalSpy finished(&fe.provider().aboutInfo(), &AboutInfo::updateCheckFinished);
        harness.node.m_update_check_latch = &latch;
        QPointer<QQuickWindow> closed = qobject_cast<QQuickWindow*>(RootProperty(fe, "aboutWindow"));
        QVERIFY(closed);
        QVERIFY(QTest::qWaitForWindowExposed(closed));
        QVERIFY(MouseClick(AboutItem(fe, "versionInfoButton")));
        closed->close();
        latch.open = true;
        ReapPool();
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, 2s));
        qml_test::PumpFor(100ms);
        QVERIFY(closed);
        QCOMPARE(VersionWindows(closed).size(), qsizetype(0));
    }

    // The About window's strings are looked up in AboutDialog's context.
    {
        NoQuitOnLastWindow no_quit;
        MarkingTranslator translator({QStringLiteral("AboutDialog")});
        QCoreApplication::installTranslator(&translator);
        qml_test::ScopeExit remove_translator([&translator] { QCoreApplication::removeTranslator(&translator); });
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");
        GuiIpcInfo info;
        info.active = true;
        info.gui_version = QStringLiteral("aaa");
        fe.setIpcConnectionInfo(info);

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { return AboutItem(fe, "versionInfoButton") != nullptr; }, 2s));
        QCOMPARE(Text(AboutItem(fe, "versionInfoButton")), QStringLiteral("[AboutDialog] Version Information"));
        QCOMPARE(Text(AboutItem(fe, "ipcHeader")), QStringLiteral("[AboutDialog] <b>Multiprocess connection</b>"));
        QVERIFY2(Text(AboutItem(fe, "ipcSection")).contains(QStringLiteral("[AboutDialog] GUI version: aaa")),
                 qPrintable(Text(AboutItem(fe, "ipcSection"))));
    }

    // Each open re-reads the flags: a flag cleared while About was closed
    // enables the button of the next window.
    {
        gArgs.ForceSetArg("-disableupdatecheck", "1");
        qml_test::ScopeExit clear_arg([] { gArgs.ClearForcedArg("-disableupdatecheck"); });
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        QVERIFY2(Preamble(fe, harness), "the root did not load");

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { return Text(AboutItem(fe, "versionText")) == QStringLiteral("v1.0"); }, 2s));
        QVERIFY(!AboutItem(fe, "versionInfoButton")->property("enabled").toBool());
        QVERIFY(SerialProbe(fe.callRunner()));
        qobject_cast<QQuickWindow*>(RootProperty(fe, "aboutWindow"))->close();
        QVERIFY(qml_test::PumpUntil([&] { return RootProperty(fe, "aboutWindow") == nullptr; }, 2s));
        gArgs.ClearForcedArg("-disableupdatecheck");
        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY2(qml_test::PumpUntil(
                     [&] { QObject* b = AboutItem(fe, "versionInfoButton"); return b && b->property("enabled").toBool(); }, 2s),
                 "the reopened About window did not re-read the flag");
    }

    // A reopened About window adopts a check a closed one started.
    {
        NoQuitOnLastWindow no_quit;
        qml_test::ModelHarness harness;
        qml_test::ScopeExit reap(ReapPool);
        harness.node.m_mainnet = true;
        harness.node.setClientVersion("v1.0");
        harness.node.setLatestVersion(interfaces::LatestVersionInfo{"v9.9", "d<b>", 2});
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        qml_test::Latch latch;
        qml_test::ScopeExit unlatch([&] {
            latch.open = true;
            ReapPool();
            harness.node.m_update_check_latch = nullptr;
        });
        harness.node.m_update_check_latch = &latch;
        QVERIFY2(Preamble(fe, harness), "the root did not load");

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { QObject* b = AboutItem(fe, "versionInfoButton"); return b && b->property("enabled").toBool(); }, 2s));
        QPointer<QQuickWindow> closed = qobject_cast<QQuickWindow*>(RootProperty(fe, "aboutWindow"));
        QVERIFY(closed);
        QVERIFY(QTest::qWaitForWindowExposed(closed));
        QVERIFY(MouseClick(AboutItem(fe, "versionInfoButton")));
        closed->close();
        QVERIFY(qml_test::PumpUntil([&] { return RootProperty(fe, "aboutWindow") == nullptr; }, 2s));

        QMetaObject::invokeMethod(fe.rootObject(), "showAboutWindow");
        QVERIFY(qml_test::PumpUntil([&] { QObject* w = RootProperty(fe, "aboutWindow"); return w && Visible(w); }, 2s));
        QObject* reopened = RootProperty(fe, "aboutWindow");
        QVERIFY(reopened != closed.data());
        // The check is still held, so it is still running.
        QVERIFY(!AboutItem(fe, "versionInfoButton")->property("enabled").toBool());
        latch.open = true;
        ReapPool();
        QVERIFY2(qml_test::PumpUntil([&] { return VersionWindows(reopened).size() == 1; }, 2s),
                 "the reopened About window did not adopt the running check");
        QVERIFY(closed);
        QCOMPARE(VersionWindows(closed).size(), qsizetype(0));
    }
}

void QmlOverviewWiringTests::footerIconsFollowState()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    // A convergence time and no current event: the scraper icon starts in its
    // waiting state, and every other state comes from an event.
    interfaces::ScraperConvergenceSnapshot snapshot;
    snapshot.time = 1700000000;
    harness.node.setScraperSnapshot(snapshot);

    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");

    QObject* staking = MainItem(fe, "stakingIcon");
    QObject* scraper = MainItem(fe, "scraperIcon");
    QObject* sync = MainItem(fe, "syncIcon");
    QObject* connection = MainItem(fe, "connectionIcon");
    QVERIFY(staking);
    QVERIFY(scraper);
    QVERIFY(sync);
    QVERIFY(connection);
    ClientStatus& status = fe.provider().clientStatus();
    QVERIFY(SerialProbe(fe.callRunner()));

    // An icon shows the image `stem` in either theme, within the bound.
    const auto themed = [](QObject* icon, const char* stem) {
        const QString source = ImageSource(icon);
        return source.endsWith(QLatin1String(stem) + QStringLiteral("_light.svg")) ||
               source.endsWith(QLatin1String(stem) + QStringLiteral("_dark.svg"));
    };
    const auto shows = [&](QObject* icon, const char* stem) {
        return qml_test::PumpUntil([&] { return themed(icon, stem); }, 2s);
    };
    const auto scraper_event = [&](scrapereventtypes type, int event_status, ClientStatus::ScraperState state) {
        emit harness.client.updateScraperStatus(static_cast<int>(type), event_status);
        return qml_test::PumpUntil([&] { return status.scraperState() == state; }, 2s);
    };
    const auto set_connections = [&](int count, int level) {
        harness.node.m_node_count = count;
        emit harness.client.numConnectionsChanged(count);
        return qml_test::PumpUntil([&] { return status.connectionLevel() == level; }, 2s);
    };
    const auto set_height = [&](int height, int step) {
        emit harness.client.numBlocksChanged(height, 100);
        return qml_test::PumpUntil([&] { return status.syncProgress() == step; }, 2s);
    };

    // The staking icon: one image for each of the three staking states.
    emit harness.client.minerStatusChanged(true, 1000, 20, 86400);
    QVERIFY2(shows(staking, "ic_staking_yes"), qPrintable(ImageSource(staking)));
    emit harness.client.minerStatusChanged(false, 1000, 20, 0);
    QVERIFY2(shows(staking, "ic_staking_no"), qPrintable(ImageSource(staking)));
    emit harness.client.minerStatusChanged(false, 1000, 0, 0);
    QVERIFY2(shows(staking, "ic_staking_problem"), qPrintable(ImageSource(staking)));
    // The image bound for UnableToStake is served: its resource path is ":"
    // and what follows "qrc:". Both themes' files are in the resource.
    QVERIFY2(QFile::exists(QStringLiteral(":") + ImageSource(staking).mid(4)), qPrintable(ImageSource(staking)));
    QVERIFY(QFile::exists(QStringLiteral(":/icons/statusbar/ic_staking_problem_light.svg")));
    QVERIFY(QFile::exists(QStringLiteral(":/icons/statusbar/ic_staking_problem_dark.svg")));
    QVERIFY(!Text(staking).isEmpty());
    QCOMPARE(Text(staking), status.stakingToolTip());

    // The scraper icon: waiting before any event, with the waiting tooltip,
    // then one image for each state an event sets; downloading shows the
    // waiting image again.
    QVERIFY2(shows(scraper, "ic_scraper_waiting"), qPrintable(ImageSource(scraper)));
    QVERIFY2(qml_test::PumpUntil(
                 [&] { return Text(scraper) == QStringLiteral("Scraper: waiting on wallet to sync."); }, 2s),
             qPrintable(Text(scraper)));
    QVERIFY(scraper_event(scrapereventtypes::Convergence, CT_NEW, ClientStatus::Converged));
    QVERIFY2(shows(scraper, "ic_scraper_ok"), qPrintable(ImageSource(scraper)));
    QVERIFY(scraper_event(scrapereventtypes::Sleep, CT_NEW, ClientStatus::Inactive));
    QVERIFY2(shows(scraper, "ic_scraper_inactive"), qPrintable(ImageSource(scraper)));
    QVERIFY(scraper_event(scrapereventtypes::Convergence, CT_DELETED, ClientStatus::NoConvergence));
    QVERIFY2(shows(scraper, "ic_scraper_no_convergence"), qPrintable(ImageSource(scraper)));
    QVERIFY(scraper_event(scrapereventtypes::Stats, CT_NEW, ClientStatus::Downloading));
    QVERIFY2(shows(scraper, "ic_scraper_waiting"), qPrintable(ImageSource(scraper)));
    QVERIFY(!Text(scraper).isEmpty());
    QCOMPARE(Text(scraper), status.scraperToolTip());

    // The connection icon: one image for each of the five levels. Level 3
    // follows below, with the eight connections the sync icon needs.
    QVERIFY2(shows(connection, "ic_connection_na"), qPrintable(ImageSource(connection)));
    QVERIFY(set_connections(1, 1));
    QVERIFY2(shows(connection, "ic_connection_poor"), qPrintable(ImageSource(connection)));
    QVERIFY(set_connections(3, 2));
    QVERIFY2(shows(connection, "ic_connection_average"), qPrintable(ImageSource(connection)));
    QVERIFY(set_connections(10, 4));
    QVERIFY2(shows(connection, "ic_connection_good"), qPrintable(ImageSource(connection)));

    // The sync icon: up to date, each progress step while catching up, and no
    // connections.
    const auto now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    harness.pushTip(100, now - 60);
    harness.node.m_node_count = 8;
    emit harness.client.numConnectionsChanged(8);
    emit harness.client.numBlocksChanged(100, 100);
    QVERIFY(qml_test::PumpUntil([&] { return status.syncState() == ClientStatus::UpToDate; }, 2s));
    QVERIFY2(qml_test::PumpUntil(
                 [&] { return ImageSource(sync).endsWith(QStringLiteral("ic_syncing_uptodate.svg")); }, 2s),
             qPrintable(ImageSource(sync)));
    QVERIFY2(shows(connection, "ic_connection_normal"), qPrintable(ImageSource(connection)));
    QVERIFY(set_height(50, 50));
    QVERIFY2(shows(sync, "ic_syncing_50"), qPrintable(ImageSource(sync)));
    QVERIFY(set_height(90, 90));
    QVERIFY2(shows(sync, "ic_syncing_90"), qPrintable(ImageSource(sync)));
    QVERIFY(set_height(25, 25));
    QVERIFY2(shows(sync, "ic_syncing_25"), qPrintable(ImageSource(sync)));
    QVERIFY(set_height(75, 75));
    QVERIFY2(shows(sync, "ic_syncing_75"), qPrintable(ImageSource(sync)));
    QVERIFY(set_height(10, 0));
    QVERIFY2(shows(sync, "ic_syncing_unsynced"), qPrintable(ImageSource(sync)));
    harness.node.m_node_count = 0;
    emit harness.client.numConnectionsChanged(0);
    QVERIFY(qml_test::PumpUntil([&] { return status.syncState() == ClientStatus::NoConnections; }, 2s));
    QVERIFY2(shows(sync, "ic_syncing_stuck"), qPrintable(ImageSource(sync)));
    QVERIFY(!Text(sync).isEmpty());
    QCOMPARE(Text(sync), status.syncToolTip());
}

void QmlOverviewWiringTests::footerStakingToolTipFollowsMask()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");

    QObject* staking = MainItem(fe, "stakingIcon");
    QVERIFY(staking);
    ClientStatus& status = fe.provider().clientStatus();
    WalletSummary& summary = fe.provider().walletSummary();
    QVERIFY(SerialProbe(fe.callRunner()));

    // The icon's text is its popup's text: HelpHover aliases the popup's text
    // item.
    const auto popup_reads = [&](const QString& text) {
        return qml_test::PumpUntil([&] { return Text(staking) == text; }, 2s);
    };
    const QString shown = QStringLiteral("Staking.<br>Your weight is 20<br>Network weight is 1000<br>"
                                         "<b>Estimated</b> staking frequency is 1.01 times per day.");
    const QString masked = QStringLiteral("Staking.<br>Your weight is #.##<br>Network weight is 1000<br>"
                                          "<b>Estimated</b> staking frequency is #.##.");
    emit harness.client.minerStatusChanged(true, 1000, 20, 86400);
    QVERIFY2(popup_reads(shown), qPrintable(Text(staking)));
    QCOMPARE(status.stakingToolTip(), shown);
    // The status read the miner signal posted has been delivered, so from
    // here on only a switch of the mask formats the tooltip.
    QVERIFY(SerialProbe(fe.callRunner()));

    // The mask, switched through WalletSummary as the main window's shortcut
    // switches it, and back.
    summary.setMaskValues(true);
    QVERIFY(summary.maskValues());
    QVERIFY2(popup_reads(masked), qPrintable(Text(staking)));
    QCOMPARE(status.stakingToolTip(), masked);
    summary.setMaskValues(false);
    QVERIFY(!summary.maskValues());
    QVERIFY2(popup_reads(shown), qPrintable(Text(staking)));
    QCOMPARE(status.stakingToolTip(), shown);
}

void QmlOverviewWiringTests::historyScreenWiring()
{
    NoQuitOnLastWindow no_quit;
    qml_test::StoreTxSource source;
    for (int i = 0; i < 20; ++i) {
        QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, (i + 1) * COIN)}));
    }
    qml_test::ModelHarness harness(std::make_unique<qt_test::QmlFakeWallet>(), &source);
    qml_test::ScopeExit reap(ReapPool);
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    QVERIFY(PrepareHistoryWindow(fe, harness));
    TransactionHistory& history = fe.provider().transactionHistory();
    const auto settle = [&history] { return qml_test::PumpUntil([&history] { return !history.busy(); }, qml_test::WAIT_BOUND); };
    const QString page = QStringLiteral("HistoryView.qml");

    QObject* view = OpenView(fe, page);
    QVERIFY2(view, "the history page did not open");
    QObject* list = MainItem(fe, "historyList");
    QVERIFY(list);
    QCOMPARE(list->property("count").toInt(), 20);
    QVERIFY(ListRow(list, 0));
    QObject* header = MainItem(fe, "historyHeader");
    QVERIFY(header);
    QCOMPARE(static_cast<int>(Columns(header).size()), 5);
    QCOMPARE(Arrow(header), QStringLiteral("1 down"));
    // The titles, in the order of the sort columns; the status has none.
    QStringList titles;
    for (QQuickItem* column : Columns(header)) titles << Values(column, "text").join(QLatin1Char('|'));
    QCOMPARE(titles, (QStringList{QString(), QStringLiteral("Date"), QStringLiteral("Type"), QStringLiteral("Address"),
                                  QStringLiteral("Amount")}));

    // A click on a row makes it the current one.
    QVERIFY(MouseClick(ListRow(list, 2)));
    QCOMPARE(history.currentRow(), 2);

    // Each field.
    QObject* search = MainItem(fe, "searchBox");
    QVERIFY(search);
    QVERIFY(search->setProperty("text", QStringLiteral("addr1")));
    QCOMPARE(history.searchText(), QStringLiteral("addr1"));

    QObject* type = MainItem(fe, "typeComboBox");
    QVERIFY(type);
    QCOMPARE(type->property("count").toInt(), static_cast<int>(history.typeChoices().size()));
    QVERIFY(QMetaObject::invokeMethod(type, "activated", Q_ARG(int, 4)));
    QCOMPARE(history.typeIndex(), 4);
    QCOMPARE(type->property("currentIndex").toInt(), 4);

    QObject* date_menu = MainItem(fe, "dateMenu");
    QObject* date_text = MainItem(fe, "dateBoxText");
    QVERIFY(date_menu);
    QVERIFY(date_text);
    QCOMPARE(Text(date_text), history.dateChoices().at(0));
    QCOMPARE(date_menu->property("count").toInt(), static_cast<int>(history.dateChoices().size()));
    QVERIFY(ClickArea(MainItem(fe, "dateSelectionBox")));
    QVERIFY2(qml_test::PumpUntil([&] { return Visible(date_menu); }, qml_test::WAIT_BOUND), "the date menu did not open");
    QQuickItem* this_year = nullptr;
    QVERIFY(QMetaObject::invokeMethod(date_menu, "itemAt", Q_RETURN_ARG(QQuickItem*, this_year), Q_ARG(int, 5)));
    QVERIFY(this_year);
    QCOMPARE(this_year->objectName(), QStringLiteral("dateChoice5"));
    QCOMPARE(Text(this_year), history.dateChoices().at(5));
    QVERIFY(QMetaObject::invokeMethod(this_year, "triggered"));
    QCOMPARE(history.dateIndex(), 5);
    QCOMPARE(Text(date_text), history.dateChoices().at(5));
    if (Visible(date_menu)) QVERIFY(QMetaObject::invokeMethod(date_menu, "close"));

    QObject* min_amount = MainItem(fe, "minAmountField");
    QVERIFY(min_amount);
    // No minus sign, no letter, no comma, no exponent and no more than eight
    // decimals, the most a unit has.
    for (const char* text : {"-1", "x", "1,5", "1e5", "1.123456789"}) {
        QVERIFY(min_amount->setProperty("text", QString::fromLatin1(text)));
        QVERIFY2(!min_amount->property("acceptableInput").toBool(), text);
    }
    QVERIFY(min_amount->setProperty("text", QStringLiteral("15")));
    QVERIFY(min_amount->property("acceptableInput").toBool());
    QVERIFY(min_amount->setProperty("text", QStringLiteral("1.5")));
    QVERIFY(QMetaObject::invokeMethod(min_amount, "textEdited"));
    QCOMPARE(history.minAmountText(), QStringLiteral("1.5"));

    // Each header.
    for (const int column : {0, 2, 3, 4, 1}) {
        QVERIFY(ClickColumn(header, column));
        QCOMPARE(history.sortIndex(), column);
        QVERIFY(!history.sortAscending());
        QCOMPARE(Arrow(header), QStringLiteral("%1 down").arg(column));
    }
    QVERIFY(settle());

    // To the overview and back: every field is as it was left. Amount ascending
    // is neither the page's nor the header's own default.
    QVERIFY(ClickColumn(header, 4));
    QVERIFY(ClickColumn(header, 4));
    QCOMPARE(history.sortIndex(), 4);
    QVERIFY(history.sortAscending());
    QVERIFY(settle());
    QVERIFY(OpenView(fe, QStringLiteral("OverviewView.qml")));
    // The page the loader dropped is destroyed on a later turn.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(OpenView(fe, page));
    QCOMPARE(MainItem(fe, "searchBox")->property("text").toString(), QStringLiteral("addr1"));
    QCOMPARE(MainItem(fe, "typeComboBox")->property("currentIndex").toInt(), 4);
    QCOMPARE(Text(MainItem(fe, "dateBoxText")), history.dateChoices().at(5));
    QCOMPARE(Text(MainItem(fe, "minAmountField")), QStringLiteral("1.5"));
    QCOMPARE(history.searchText(), QStringLiteral("addr1"));
    QCOMPARE(history.typeIndex(), 4);
    QCOMPARE(history.dateIndex(), 5);
    QCOMPARE(history.minAmountText(), QStringLiteral("1.5"));
    header = MainItem(fe, "historyHeader");
    QVERIFY(header);
    QCOMPARE(Arrow(header), QStringLiteral("4 up"));
    QVERIFY(ClickColumn(header, 4));
    QCOMPARE(history.sortIndex(), 4);
    QVERIFY(!history.sortAscending());

    // A list of columns set again keeps the arrow.
    QVERIFY(ClickColumn(header, 4));
    QCOMPARE(Arrow(header), QStringLiteral("4 up"));
    QVERIFY(RebuildColumns(header));
    QCOMPARE(static_cast<int>(Columns(header).size()), 5);
    QCOMPARE(Arrow(header), QStringLiteral("4 up"));

    // So does a header whose screen never calls restoreSort, as the other
    // screens that use it do not.
    {
        QQmlComponent component(qmlEngine(header),
                                QUrl(QStringLiteral("qrc:/qt/qml/Gridcoin/App/TableHeader.qml")));
        QQuickItem* parent = qobject_cast<QQuickItem*>(header)->parentItem();
        std::unique_ptr<QObject> other(component.createWithInitialProperties(
            {{QStringLiteral("parent"), QVariant::fromValue(parent)}}));
        QVERIFY2(other, qPrintable(component.errorString()));
        QVariantList columns;
        for (int i = 0; i < 2; ++i) {
            columns << QVariantMap{{QStringLiteral("text"), QString::number(i)}, {QStringLiteral("width"), 50}};
        }
        QVERIFY(other->setProperty("model", columns));
        QCOMPARE(Arrow(other.get()), QStringLiteral("0 down"));
        QVERIFY(ClickColumn(other.get(), 0));
        QCOMPARE(Arrow(other.get()), QStringLiteral("0 up"));
        QVERIFY(RebuildColumns(other.get()));
        QCOMPARE(Arrow(other.get()), QStringLiteral("0 up"));
    }

    // Date ascending, then Amount; a new attach is back at Date, newest first,
    // whatever that column was left at.
    QVERIFY(ClickColumn(header, 1));
    QVERIFY(ClickColumn(header, 1));
    QCOMPARE(Arrow(header), QStringLiteral("1 up"));
    QVERIFY(ClickColumn(header, 4));
    QCOMPARE(history.sortIndex(), 4);
    QVERIFY(settle());
    history.detach();
    history.attach(harness.wallet_model, &harness.options, fe.callRunner(), false);
    QCOMPARE(Arrow(header), QStringLiteral("1 down"));
    QCOMPARE(MainItem(fe, "searchBox")->property("text").toString(), QString());
    QCOMPARE(MainItem(fe, "typeComboBox")->property("currentIndex").toInt(), 0);
    QCOMPARE(Text(MainItem(fe, "dateBoxText")), history.dateChoices().at(0));
    QCOMPARE(Text(MainItem(fe, "minAmountField")), QString());

    // What the page queued at the attach runs before the messages are read.
    QVERIFY(settle());
    fe.detachModels();
    fe.destroyMain();
    const QStringList problems = MessagesNaming({page, QStringLiteral("TableHeader.qml")});
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlOverviewWiringTests::listTextIsPlain()
{
    NoQuitOnLastWindow no_quit;
    const QString label = QStringLiteral("<b>x</b>");
    qml_test::StoreTxSource source;
    TransactionRecord record = qml_test::MakeRecord(1, HISTORY_T0, COIN);
    record.label = label.toStdString();
    QVERIFY(source.insert({record}));
    qml_test::ModelHarness harness(std::make_unique<qt_test::QmlFakeWallet>(), &source);
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    QVERIFY(PrepareHistoryWindow(fe, harness));
    QVERIFY2(OpenView(fe, QStringLiteral("HistoryView.qml")), "the history page did not open");

    QQuickItem* row = ListRow(MainItem(fe, "historyList"), 0);
    QVERIFY(row);
    QObject* address = row->findChild<QObject*>(QStringLiteral("addressText"));
    QVERIFY(address);
    QVERIFY2(Text(address).contains(label), qPrintable(Text(address)));
    QCOMPARE(address->property("textFormat").toInt(), PLAIN_TEXT);
    QObject* amount = row->findChild<QObject*>(QStringLiteral("amountText"));
    QVERIFY(amount);
    QCOMPARE(Text(amount), QStringLiteral("+") + BitcoinUnits::format(BitcoinUnits::BTC, COIN));

    QObject* tool_tip = row->findChild<QObject*>(QStringLiteral("rowToolTip"));
    QVERIFY(tool_tip);
    QObject* content = tool_tip->property("contentItem").value<QQuickItem*>();
    QVERIFY(content);
    QVERIFY2(Text(content).contains(label), qPrintable(Text(content)));
    QCOMPARE(content->property("textFormat").toInt(), PLAIN_TEXT);
}

void QmlOverviewWiringTests::rowAccessibleName()
{
    NoQuitOnLastWindow no_quit;
    qml_test::StoreTxSource source;
    QVERIFY(source.insert({qml_test::MakeRecord(1, HISTORY_T0, COIN)}));
    qml_test::ModelHarness harness(std::make_unique<qt_test::QmlFakeWallet>(), &source);
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    QVERIFY(PrepareHistoryWindow(fe, harness));
    QVERIFY2(OpenView(fe, QStringLiteral("HistoryView.qml")), "the history page did not open");

    QQuickItem* row = ListRow(MainItem(fe, "historyList"), 0);
    QVERIFY(row);
    // The attached property has no public C++ access: it is read as QML reads
    // it, in the context of an object inside the row.
    QObject* inside = row->findChild<QObject*>(QStringLiteral("statusIcon"));
    QVERIFY(inside);
    QQmlExpression expression(QQmlEngine::contextForObject(inside), row, QStringLiteral("Accessible.name"));
    const QString name = expression.evaluate().toString();
    QVERIFY2(!expression.hasError(), qPrintable(expression.error().toString()));
    QQmlExpression role(QQmlEngine::contextForObject(inside), row,
                        QStringLiteral("Accessible.role === Accessible.ListItem"));
    QVERIFY(role.evaluate().toBool());

    const TransactionHistory& history = fe.provider().transactionHistory();
    QCOMPARE(name, history.data(history.index(0, 0), TransactionHistory::AccessibleTextRole).toString());
    for (const QString& part : {GUIUtil::dateTimeStr(qint64{HISTORY_T0}), QStringLiteral("Received with"),
                                QStringLiteral("addr1"), BitcoinUnits::format(BitcoinUnits::BTC, COIN),
                                QStringLiteral("confirmed")}) {
        QVERIFY2(name.contains(part), qPrintable(QStringLiteral("\"%1\" is not in \"%2\"").arg(part, name)));
    }
}

void QmlOverviewWiringTests::historyRowContents()
{
    qml_test::StoreTxSource source;
    // From the top: a spend that does not count yet, a stake and a receive.
    TransactionRecord spend = qml_test::MakeRecord(3, HISTORY_T0 + 2, -2 * COIN);
    spend.type = TransactionRecord::SendToAddress;
    spend.status.status = TransactionStatus::Unconfirmed;
    spend.status.countsForBalance = false;
    TransactionRecord stake = qml_test::MakeRecord(2, HISTORY_T0 + 1, 10 * COIN);
    stake.type = TransactionRecord::Generated;
    stake.status.generated_type = GRC::MinedType::POS;
    for (const TransactionRecord& record : {spend, stake, qml_test::MakeRecord(1, HISTORY_T0, COIN)}) {
        QVERIFY(source.insert({record}));
    }
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    QObject* list = page.list();
    TransactionHistory& history = page.history();

    struct Row {
        int64_t time;
        QString type;
        QString address;
        QString amount;
        QString status_icon;
        QString type_icon;
        double opacity;
    };
    const auto format = [](int64_t amount) { return BitcoinUnits::format(BitcoinUnits::BTC, amount); };
    const std::vector<Row> rows{
        {HISTORY_T0 + 2, QStringLiteral("Sent to"), QStringLiteral("addr3"),
         QStringLiteral("[") + format(-2 * COIN) + QStringLiteral("]"),
         QStringLiteral("qrc:/icons/transactionlevels/ic_tran_lv1.svg"),
         QStringLiteral("qrc:/icons/events/ic_event_red.svg"), 0.5},
        {HISTORY_T0 + 1, QStringLiteral("Mined - PoS"), QStringLiteral("addr2"),
         QStringLiteral("+") + format(10 * COIN), QStringLiteral("qrc:/icons/transactionlevels/ic_tran_lv6.svg"),
         QStringLiteral("qrc:/icons/events/ic_event_yellow.svg"), 1.0},
        {HISTORY_T0, QStringLiteral("Received with"), QStringLiteral("addr1"), QStringLiteral("+") + format(COIN),
         QStringLiteral("qrc:/icons/transactionlevels/ic_tran_lv6.svg"),
         QStringLiteral("qrc:/icons/events/ic_event_green.svg"), 1.0},
    };
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        QQuickItem* row = ListRow(list, i);
        QVERIFY(row);
        const QString date = QLocale().toString(QDateTime::fromSecsSinceEpoch(rows[i].time), QLocale::ShortFormat);
        QCOMPARE(Values(row, "text"), (QStringList{date, rows[i].type, rows[i].address, rows[i].amount}));
        QCOMPARE(Values(row, "source"), (QStringList{rows[i].status_icon, rows[i].type_icon}));
        QObject* amount = row->findChild<QObject*>(QStringLiteral("amountText"));
        QVERIFY(amount);
        QCOMPARE(amount->property("opacity").toDouble(), rows[i].opacity);
        QVERIFY(!row->property("selected").toBool());
    }

    // Each cell starts where its title does. The titles are laid out by hand,
    // as no frame may have been drawn yet.
    const auto cells = [list](int row) -> QQuickItem* {
        QQuickItem* icon = ListRow(list, row)->findChild<QQuickItem*>(QStringLiteral("statusIcon"));
        return icon ? icon->parentItem()->parentItem() : nullptr;
    };
    const auto lefts = [](const QList<QQuickItem*>& items) {
        QList<qreal> left;
        for (const QQuickItem* item : items) left << item->mapToScene(QPointF()).x();
        return left;
    };
    QObject* header = MainItem(page.fe, "historyHeader");
    QVERIFY(header);
    QCOMPARE(static_cast<int>(Columns(header).size()), 5);
    Columns(header).first()->parentItem()->ensurePolished();
    QVERIFY(cells(0));
    QCOMPARE(lefts(cells(0)->childItems()), lefts(Columns(header)));

    // A real click on a row, which then is the one shown as selected.
    QVERIFY(MouseClick(ListRow(list, 1)));
    QCOMPARE(history.currentRow(), 1);
    for (int i = 0; i < 3; ++i) {
        QCOMPARE(ListRow(list, i)->property("selected").toBool(), i == 1);
        QVERIFY(cells(i));
        QCOMPARE(cells(i)->property("color").value<QColor>().alpha() > 0, i == 1);
    }

    // The page follows the display unit, and a minimum amount is read in it.
    OptionsModel& options = page.harness.options;
    options.setData(options.index(OptionsModel::DisplayUnit), static_cast<int>(BitcoinUnits::mBTC), Qt::EditRole);
    QObject* amount = ListRow(list, 2)->findChild<QObject*>(QStringLiteral("amountText"));
    const QString milli = QStringLiteral("+") + BitcoinUnits::format(BitcoinUnits::mBTC, COIN);
    QVERIFY2(qml_test::PumpUntil([&] { return Text(amount) == milli; }, qml_test::WAIT_BOUND), qPrintable(Text(amount)));
    history.setMinAmountText(QStringLiteral("1.5"));
    QVERIFY(page.settle());
    QVERIFY(!source.filterCalls().empty());
    QCOMPARE(source.filterCalls().back().spec.min_amount, int64_t{150000});
}

void QmlOverviewWiringTests::scrolledRowsAreRead()
{
    qml_test::StoreTxSource source;
    std::vector<TransactionRecord> parts;
    for (int i = 0; i < 1000; ++i) {
        parts.push_back(qml_test::MakeRecord(1, HISTORY_T0, COIN));
        parts.back().idx = i;
    }
    QVERIFY(source.insert(parts));
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    QObject* list = page.list();
    TransactionHistory& history = page.history();
    const auto loaded = [&history](int row) {
        return history.data(history.index(row, 0), TransactionHistory::LoadedRole).toBool();
    };
    QCOMPARE(list->property("count").toInt(), 1000);
    QVERIFY(!loaded(600));

    QVERIFY(list->setProperty("contentY", 600.0 * 25));
    QQuickItem* row = ListRow(list, 600);
    QVERIFY(row);
    // No sign and no date in it before it is read.
    QCOMPARE(Values(row, "text").isEmpty(), !loaded(600));
    QObject* amount = row->findChild<QObject*>(QStringLiteral("amountText"));
    QVERIFY(amount);
    QVERIFY2(qml_test::PumpUntil([&] { return !Text(amount).isEmpty(); }, qml_test::WAIT_BOUND), "the row stays empty");

    // A higher window shows rows that the scroll did not need.
    QVERIFY(!loaded(660));
    QQuickWindow* window = row->window();
    QVERIFY(window);
    window->resize(1000, 2000);
    QVERIFY(qml_test::PumpUntil([&] { return list->property("height").toReal() > 1525; }, qml_test::WAIT_BOUND));
    QCOMPARE(ScrolledBy(list), 600.0 * 25);
    QVERIFY2(qml_test::PumpUntil([&] { return loaded(660); }, qml_test::WAIT_BOUND), "the new rows stay empty");
}

void QmlOverviewWiringTests::reopenedPageShowsCurrentRow()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 200; ++i) {
        QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, (i + 1) * COIN)}));
    }
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    TransactionHistory& history = page.history();
    history.setSearchText(QStringLiteral("addr"));
    history.setSort(4, true);
    QVERIFY(page.settle());
    history.setCurrentRow(150);
    QCOMPARE(history.currentRow(), 150);
    source.clearCalls();

    QVERIFY(OpenView(page.fe, QStringLiteral("OverviewView.qml")));
    // The page the loader dropped is destroyed on a later turn.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(OpenView(page.fe, QStringLiteral("HistoryView.qml")));
    QVERIFY(ShowsRow(page.list(), 150));
    QVERIFY(page.settle());
    QCOMPARE(history.currentRow(), 150);
    QVERIFY(ListRow(page.list(), 150)->property("selected").toBool());
    // The new page's fields sent nothing.
    QVERIFY(SerialProbe(page.fe.callRunner()));
    QVERIFY(source.filterCalls().empty());
    QVERIFY(source.sortCalls().empty());
    QVERIFY(source.keyCalls().empty());

    // A width change sets the header's columns again: the arrow stays, also
    // for a sort that no click on this header made.
    QObject* header = MainItem(page.fe, "historyHeader");
    QVERIFY(header);
    QCOMPARE(Arrow(header), QStringLiteral("4 up"));
    QVERIFY(RebuildColumns(header));
    QCOMPARE(Arrow(header), QStringLiteral("4 up"));
}

void QmlOverviewWiringTests::sortOnThePageShowsTheRow()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 200; ++i) {
        QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, (i + 1) * COIN)}));
    }
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    QObject* list = page.list();
    QObject* header = MainItem(page.fe, "historyHeader");
    QVERIFY(header);
    QVERIFY(MouseClick(ListRow(list, 2)));

    // The third highest amount is near the end with the lowest one first.
    QVERIFY(ClickColumn(header, 4));
    QVERIFY(ClickColumn(header, 4));
    QVERIFY(page.settle());
    QCOMPARE(page.history().currentRow(), 197);
    QVERIFY2(ShowsRow(list, 197), qPrintable(QStringLiteral("the list is scrolled by %1").arg(ScrolledBy(list))));
    QVERIFY(ListRow(list, 197)->property("selected").toBool());
}

void QmlOverviewWiringTests::rowToolTipOnHover()
{
    qml_test::StoreTxSource source;
    QVERIFY(source.insert({qml_test::MakeRecord(1, HISTORY_T0, COIN)}));
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    QQuickItem* row = ListRow(page.list(), 0);
    QVERIFY(row);
    QObject* tool_tip = row->findChild<QObject*>(QStringLiteral("rowToolTip"));
    QVERIFY(tool_tip);

    QTest::mouseMove(row->window(), QPoint(1, 1));
    QVERIFY(!Visible(tool_tip));
    const QPointF centre = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
    QTest::mouseMove(row->window(), centre.toPoint());
    QVERIFY(qml_test::PumpUntil([&] { return row->property("containsMouse").toBool(); }, qml_test::WAIT_BOUND));
    QVERIFY2(qml_test::PumpUntil([&] { return Visible(tool_tip); }, qml_test::WAIT_BOUND), "the tooltip did not come");
    QTest::mouseMove(row->window(), QPoint(1, 1));
    QVERIFY2(qml_test::PumpUntil([&] { return !Visible(tool_tip); }, qml_test::WAIT_BOUND), "the tooltip did not go");
}

void QmlOverviewWiringTests::filterShowsTheTop()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 200; ++i) {
        QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, (i + 1) * COIN)}));
    }
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    QObject* list = page.list();
    QVERIFY(list);
    QVERIFY(list->setProperty("contentY", 100.0 * 25));
    QVERIFY(ListRow(list, 100));
    QCOMPARE(ScrolledBy(list), 100.0 * 25);

    // Every address matches, so the list keeps its length.
    page.history().setSearchText(QStringLiteral("addr"));
    QVERIFY(page.settle());
    QCOMPARE(list->property("count").toInt(), 200);
    QVERIFY2(qml_test::PumpUntil([&] { return ScrolledBy(list) == 0; }, qml_test::WAIT_BOUND),
             qPrintable(QStringLiteral("the list is scrolled by %1").arg(ScrolledBy(list))));
}

void QmlOverviewWiringTests::rowsThatComeLaterAreReported()
{
    qml_test::StoreTxSource source;
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    TransactionHistory& history = page.history();
    // What the page queued when it opened runs while the list is empty.
    qml_test::PumpFor(50ms);
    QCOMPARE(history.rowCount(), 0);

    // The newest of the three has the lowest amount.
    for (int i = 0; i < 3; ++i) {
        QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, (3 - i) * COIN)}));
    }
    page.harness.wallet_model.drainEventQueue();
    QVERIFY(ListRow(page.list(), 2));
    QCOMPARE(history.currentRow(), -1);

    // A sort keeps the first visible row, so the page has to have named one.
    QVERIFY(ClickColumn(MainItem(page.fe, "historyHeader"), 4));
    QVERIFY(page.settle());
    QCOMPARE(history.currentRow(), 2);
    QCOMPARE(history.data(history.index(2, 0), TransactionHistory::AddressTextRole).toString(), QStringLiteral("addr2"));
}

void QmlOverviewWiringTests::historyMenuWiring()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 5; ++i) {
        TransactionRecord record = qml_test::MakeRecord(i, HISTORY_T0 + i, (i + 1) * COIN);
        if (i > 0) record.label = QStringLiteral("label%1").arg(i).toStdString();
        if (i == 0) record.address.clear();
        QVERIFY(source.insert({record}));
    }
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    const Clipboard& clipboard = page.fe.provider().clipboard();
    QObject* menu = MainItem(page.fe, "historyMenu");
    QVERIFY(menu);

    // The left button opens no menu.
    QVERIFY(MouseClick(ListRow(page.list(), 0)));
    QCOMPARE(page.history().currentRow(), 0);
    QVERIFY(!Visible(menu));

    // The right one makes the row current and opens it: transaction 3.
    QVERIFY(MouseClick(ListRow(page.list(), 1), Qt::RightButton));
    QCOMPARE(page.history().currentRow(), 1);
    QVERIFY(Shown(page.fe, "historyMenu"));
    const std::vector<std::pair<const char*, QString>> copies{
        {"menuCopyAddress", QStringLiteral("addr3")},
        {"menuCopyLabel", QStringLiteral("label3")},
        {"menuCopyAmount", BitcoinUnits::format(BitcoinUnits::BTC, 4 * COIN).remove(QChar(0x2009))},
        {"menuCopyTxId", QString::fromStdString(qml_test::HashOf(3).GetHex())},
    };
    for (const auto& [name, text] : copies) {
        QVERIFY2(Trigger(page.fe, name, "triggered"), name);
        QCOMPARE(clipboard.lastText(), text);
    }
    QVERIFY(QMetaObject::invokeMethod(menu, "close"));
    QVERIFY(Shown(page.fe, "historyMenu", false));

    // A row with no address and no label.
    page.history().setCurrentRow(4);
    for (const char* name : {"menuCopyAddress", "menuCopyLabel", "menuEditLabel"}) {
        QVERIFY2(!MainItem(page.fe, name)->property("enabled").toBool(), name);
    }
    QVERIFY(Trigger(page.fe, "menuCopyAmount", "triggered"));
    QCOMPARE(clipboard.lastText(), BitcoinUnits::format(BitcoinUnits::BTC, COIN).remove(QChar(0x2009)));
}

void QmlOverviewWiringTests::editLabelOpensTheDialog()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 3; ++i) {
        TransactionRecord record = qml_test::MakeRecord(i, HISTORY_T0 + i, COIN);
        record.label = "old";
        QVERIFY(source.insert({record}));
    }
    HistoryPage page(source, std::make_unique<BookWallet>(std::vector<interfaces::WalletAddress>{
                                 {"addr0", "my label", true}, {"addr1", "their label", false}}));
    QVERIFY2(page.ready, "the history page did not open");
    QObject* dialog = MainItem(page.fe, "historyEditAddress");
    QVERIFY(dialog);

    struct Case {
        int row;
        const char* mode;
        const char* address;
        const char* label;
    };
    // The newest is at the top. The label is the address book's.
    for (const Case& c : {Case{0, "NewSendingAddress", "addr2", ""}, Case{1, "EditSendingAddress", "addr1", "their label"},
                          Case{2, "EditReceivingAddress", "addr0", "my label"}}) {
        page.history().setCurrentRow(c.row);
        QVERIFY2(Trigger(page.fe, "menuEditLabel", "triggered"), c.mode);
        QVERIFY2(Shown(page.fe, "historyEditAddress"), c.mode);
        QCOMPARE(dialog->property("dialogMode").toString(), QString::fromLatin1(c.mode));
        QCOMPARE(Text(dialog->findChild<QObject*>(QStringLiteral("addressField"))), QString::fromLatin1(c.address));
        QCOMPARE(Text(dialog->findChild<QObject*>(QStringLiteral("labelField"))), QString::fromLatin1(c.label));
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        QVERIFY(Shown(page.fe, "historyEditAddress", false));
    }
}

void QmlOverviewWiringTests::dateRangeOnThePage()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 3; ++i) QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, COIN)}));
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    TransactionHistory& history = page.history();

    // The choice asks first, and changes nothing by itself.
    const auto choose = [&] { return Trigger(page.fe, "dateChoice6", "triggered") && Shown(page.fe, "dateRangePopup"); };
    QVERIFY(choose());
    QCOMPARE(history.dateIndex(), 0);
    QObject* from = MainItem(page.fe, "rangeFromField");
    QObject* to = MainItem(page.fe, "rangeToField");
    QVERIFY(from && to);
    QCOMPARE(Text(from), history.rangeFrom());
    QCOMPARE(Text(to), history.rangeTo());
    QVERIFY(Trigger(page.fe, "rangeCancel"));
    QVERIFY(Shown(page.fe, "dateRangePopup", false));
    QCOMPARE(history.dateIndex(), 0);

    // A range that is refused keeps the dialog open and says so.
    QVERIFY(choose());
    QVERIFY(from->setProperty("text", QStringLiteral("2020-01-02")));
    QVERIFY(to->setProperty("text", QStringLiteral("2020-01-01")));
    QVERIFY(!Visible(MainItem(page.fe, "rangeProblem")));
    QVERIFY(Trigger(page.fe, "rangeOk"));
    QVERIFY(Visible(MainItem(page.fe, "dateRangePopup")));
    QVERIFY(Visible(MainItem(page.fe, "rangeProblem")));
    QCOMPARE(history.dateIndex(), 0);

    QVERIFY(to->setProperty("text", QStringLiteral("2020-01-03")));
    QVERIFY(Trigger(page.fe, "rangeOk"));
    QVERIFY(Shown(page.fe, "dateRangePopup", false));
    QCOMPARE(history.dateIndex(), 6);
    QCOMPARE(history.rangeFrom(), QStringLiteral("2020-01-02"));
    QCOMPARE(history.rangeTo(), QStringLiteral("2020-01-03"));
    QObject* box_text = MainItem(page.fe, "dateBoxText");
    QCOMPARE(Text(box_text), history.rangeText());
    // The whole of it is shown.
    QVERIFY(qml_test::PumpUntil([&] { return box_text->property("width").toReal() >= box_text->property("implicitWidth").toReal(); },
                                qml_test::WAIT_BOUND));
    QVERIFY(page.settle());
    QCOMPARE(history.rowCount(), 0);
}

void QmlOverviewWiringTests::exportDialogWiring()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 3; ++i) QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, COIN)}));
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    TransactionHistory& history = page.history();
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    QSignalSpy finished(&history, &TransactionHistory::exportFinished);
    source.m_all_rows_calls = 0;

    // Cancel does nothing.
    QVERIFY(Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog"));
    QObject* field = MainItem(page.fe, "exportPathField");
    QVERIFY(field);
    QCOMPARE(Text(field), history.suggestedExportPath());
    QVERIFY(field->setProperty("text", path));
    QVERIFY(Trigger(page.fe, "exportCancel"));
    QVERIFY(Shown(page.fe, "exportDialog", false));
    QVERIFY(SerialProbe(page.fe.callRunner()));
    QCOMPARE(source.m_all_rows_calls.load(), 0);
    QVERIFY(!QFileInfo::exists(path));

    // A bad path keeps the dialog open.
    QVERIFY(Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog"));
    QVERIFY(field->setProperty("text", QStringLiteral("out.csv")));
    QVERIFY(Trigger(page.fe, "exportOk"));
    QVERIFY(Visible(MainItem(page.fe, "exportProblem")));

    // A good one exports once.
    QVERIFY(field->setProperty("text", path));
    QVERIFY(Trigger(page.fe, "exportOk"));
    QVERIFY(!Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog", false));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(source.m_all_rows_calls.load(), 1);
    QVERIFY(QFileInfo(path).size() > 0);

    // The same file again: only after a yes.
    QVERIFY(Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog"));
    // The name gets its suffix, and the question names the whole file.
    QVERIFY(field->setProperty("text", folder.filePath(QStringLiteral("out"))));
    QObject* prompt = MainItem(page.fe, "replacePrompt");
    QVERIFY(prompt);
    for (const bool yes : {false, true}) {
        QVERIFY(Trigger(page.fe, "exportOk"));
        QVERIFY(Shown(page.fe, "replacePrompt"));
        QVERIFY2(prompt->property("text").toString().contains(QDir::toNativeSeparators(path)), qPrintable(prompt->property("text").toString()));
        QCOMPARE(source.m_all_rows_calls.load(), 1);
        QVERIFY(QMetaObject::invokeMethod(prompt, "answer", Q_ARG(QVariant, QVariant(yes))));
        QVERIFY(Shown(page.fe, "replacePrompt", false));
    }
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 2; }, qml_test::WAIT_BOUND));
    QCOMPARE(source.m_all_rows_calls.load(), 2);

    // A failure is told also when the page is gone.
    QVERIFY(Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog"));
    const QString missing = folder.filePath(QStringLiteral("missing/out.csv"));
    QVERIFY(field->setProperty("text", missing));
    QVERIFY(Trigger(page.fe, "exportOk"));
    QVERIFY(OpenView(page.fe, QStringLiteral("OverviewView.qml")));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 3; }, qml_test::WAIT_BOUND));
    QVERIFY(Shown(page.fe, "resultPrompt"));
    QVERIFY(MainItem(page.fe, "resultPrompt")->property("text").toString().contains(QDir::toNativeSeparators(missing)));
}

void QmlOverviewWiringTests::exportFolderDialog()
{
    qml_test::StoreTxSource source;
    QVERIFY(source.insert({qml_test::MakeRecord(1, HISTORY_T0, COIN)}));
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    QTemporaryDir folder;
    QVERIFY(QDir(folder.path()).mkdir(QStringLiteral("other")));
    const QString other = folder.filePath(QStringLiteral("other"));
    const QString typed = QDir::toNativeSeparators(folder.filePath(QStringLiteral("mine.csv")));
    const QString moved = QDir::toNativeSeparators(other + QStringLiteral("/mine.csv"));

    QVERIFY(Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog"));
    QObject* dialog = MainItem(page.fe, "exportDialog");
    QObject* field = MainItem(page.fe, "exportPathField");
    // Opens the folder dialog, which Qt draws itself on the offscreen platform,
    // and answers it. Returns the step that failed, or nothing.
    const auto answer = [&](const char* property, const QUrl& url, const char* method) {
        if (!Trigger(page.fe, "exportFolderButton")) return QStringLiteral("the button is off");
        if (!Visible(dialog->property("folderDialog").value<QObject*>())) return QStringLiteral("the folder dialog did not open");
        if (field->property("enabled").toBool()) return QStringLiteral("the form is not blocked");
        QObject* drawn = nullptr;
        for (QObject* object : RootProperty(page.fe, "mainWindow")->findChildren<QObject*>()) {
            if (object->inherits("QQuickFolderDialogImpl") && Visible(object)) drawn = object;
        }
        if (!drawn) return QStringLiteral("Qt drew no dialog");
        if (property && !drawn->setProperty(property, url)) return QStringLiteral("the folder was not set");
        if (!QMetaObject::invokeMethod(drawn, method)) return QStringLiteral("the dialog has no such answer");
        if (!qml_test::PumpUntil([&] { return !dialog->property("folderDialog").value<QObject*>(); }, qml_test::WAIT_BOUND)) {
            return QStringLiteral("the folder dialog was not dropped");
        }
        return field->property("enabled").toBool() ? QString() : QStringLiteral("the form stays blocked");
    };

    // Cancelled where it started: nothing is offered.
    QVERIFY(field->setProperty("text", typed));
    QCOMPARE(answer(nullptr, QUrl(), "reject"), QString());
    QCOMPARE(Text(field), typed);
    QVERIFY(!Visible(MainItem(page.fe, "exportUseFolder")));

    // Cancelled in another folder: that one is offered.
    QCOMPARE(answer("currentFolder", QUrl::fromLocalFile(other), "reject"), QString());
    QCOMPARE(Text(field), typed);
    QCOMPARE(Text(MainItem(page.fe, "exportOffered")), moved);
    QVERIFY(Trigger(page.fe, "exportUseFolder"));
    QCOMPARE(Text(field), moved);
    QVERIFY(!Visible(MainItem(page.fe, "exportUseFolder")));

    // Not on this computer: not offered.
    QVERIFY(field->setProperty("text", typed));
    QCOMPARE(answer("currentFolder", QUrl(QStringLiteral("smb://host/share")), "reject"), QString());
    QVERIFY(!Visible(MainItem(page.fe, "exportUseFolder")));

    // Chosen.
    QCOMPARE(answer("selectedFolder", QUrl::fromLocalFile(other), "accept"), QString());
    QCOMPARE(Text(field), moved);

    // Hiding the windows at a quit closes it.
    QVERIFY(Trigger(page.fe, "exportFolderButton"));
    QVERIFY(dialog->property("folderDialog").value<QObject*>());
    page.fe.provider().shell().notifyHideMain();
    QVERIFY(!dialog->property("folderDialog").value<QObject*>());

    // The page goes with both open.
    QVERIFY(Trigger(page.fe, "exportFolderButton"));
    QVERIFY(OpenView(page.fe, QStringLiteral("OverviewView.qml")));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(!MainItem(page.fe, "exportDialog"));
    QVERIFY(!MainItem(page.fe, "saveFolderDialog"));
}

void QmlOverviewWiringTests::exportWithoutFolderDialog()
{
    qml_test::StoreTxSource source;
    QVERIFY(source.insert({qml_test::MakeRecord(1, HISTORY_T0, COIN)}));
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    // As without QtQuick.Dialogs: only the button is missing.
    QObject* dialog = MainItem(page.fe, "exportDialog");
    QVERIFY(dialog);
    QVERIFY(dialog->setProperty("folderDialogFile", QStringLiteral("MissingFolderDialog.qml")));
    QVERIFY(Trigger(page.fe, "exportButton"));
    QVERIFY(Shown(page.fe, "exportDialog"));
    QVERIFY(!Visible(MainItem(page.fe, "exportFolderButton")));
    QTemporaryDir folder;
    const QString path = folder.filePath(QStringLiteral("out.csv"));
    QVERIFY(MainItem(page.fe, "exportPathField")->setProperty("text", path));
    QSignalSpy finished(&page.history(), &TransactionHistory::exportFinished);
    QVERIFY(QMetaObject::invokeMethod(MainItem(page.fe, "exportPathField"), "accepted"));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(QFileInfo(path).size() > 0);
}

void QmlOverviewWiringTests::detailsWindow()
{
    qml_test::StoreTxSource source;
    for (int i = 0; i < 3; ++i) QVERIFY(source.insert({qml_test::MakeRecord(i, HISTORY_T0 + i, COIN)}));
    source.detail = [](const uint256& hash, int) {
        GRC::WalletTxDetail found;
        found.found = true;
        found.txid = hash.GetHex();
        found.map_comment = "a <b>bold</b> & plain note";
        return found;
    };
    HistoryPage page(source);
    QVERIFY2(page.ready, "the history page did not open");
    const auto windows = [] {
        std::vector<QQuickWindow*> shown;
        for (QWindow* window : QGuiApplication::topLevelWindows()) {
            if (window->objectName() == QLatin1String("transactionDetailsWindow")) shown.push_back(qobject_cast<QQuickWindow*>(window));
        }
        return shown;
    };
    // The one window's text as the user reads it; empty without one.
    const auto text = [&windows] {
        QString plain;
        if (windows().size() != 1) return plain;
        QObject* area = windows().front()->findChild<QObject*>(QStringLiteral("transactionDetailsText"));
        if (!area) return plain;
        QMetaObject::invokeMethod(area, "getText", Q_RETURN_ARG(QString, plain), Q_ARG(int, 0),
                                  Q_ARG(int, area->property("length").toInt()));
        return plain;
    };
    const auto shows = [&](int n) {
        return qml_test::PumpUntil([&] { return text().contains(QString::fromStdString(qml_test::HashOf(n).GetHex())); },
                                   qml_test::WAIT_BOUND);
    };
    const auto closed = [&windows] { return qml_test::PumpUntil([&windows] { return windows().empty(); }, qml_test::WAIT_BOUND); };

    // A click shows none; a double click shows the row's: transaction 1.
    auto* row = qobject_cast<QQuickItem*>(ListRow(page.list(), 1));
    QVERIFY(row);
    QVERIFY(MouseClick(row));
    QVERIFY(page.settle());
    QVERIFY(!qml_test::PumpUntil([&] { return !source.detailCalls().empty() || !windows().empty(); }, 100ms));
    QTest::mouseDClick(row->window(), Qt::LeftButton, Qt::NoModifier,
                       row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint());
    QVERIFY(shows(1));
    QCOMPARE(page.history().currentRow(), 1);
    QVERIFY(text().contains(QStringLiteral("a <b>bold</b> & plain note")));
    QQuickWindow* window = windows().front();
    QVERIFY(window->isVisible());
    QCOMPARE(window->title(), QStringLiteral("Transaction details"));
    QObject* area = window->findChild<QObject*>(QStringLiteral("transactionDetailsText"));
    QVERIFY(area->property("readOnly").toBool());
    QVERIFY(area->property("selectByMouse").toBool());
    QVERIFY(area->property("selectByKeyboard").toBool());
    QVERIFY(window->activeFocusItem() == area);
    QCOMPARE(window->modality(), Qt::NonModal);
    QVERIFY(MouseClick(window->findChild<QObject*>(QStringLiteral("transactionDetailsClose"))));
    QVERIFY(closed());

    // The menu's entry, and the window's own close.
    page.history().setCurrentRow(0);
    QVERIFY(Trigger(page.fe, "menuShowDetails", "triggered"));
    QVERIFY(shows(2));
    QTest::keyClick(windows().front(), Qt::Key_Return);
    QVERIFY(closed());

    // Escape closes it from the text and from the button.
    for (const char* name : {"transactionDetailsText", "transactionDetailsClose"}) {
        QVERIFY(Trigger(page.fe, "menuShowDetails", "triggered"));
        QVERIFY(shows(2));
        auto* item = windows().front()->findChild<QQuickItem*>(QString::fromLatin1(name));
        QVERIFY2(item, name);
        item->forceActiveFocus();
        QVERIFY2(item->hasActiveFocus(), name);
        QTest::keyClick(windows().front(), Qt::Key_Escape);
        QVERIFY2(closed(), name);
    }

    // A transaction the wallet no longer has.
    source.detail = {};
    QVERIFY(Trigger(page.fe, "menuShowDetails", "triggered"));
    const auto unavailable = [&] {
        return qml_test::PumpUntil([&] { return text() == QLatin1String("Transaction details unavailable."); }, qml_test::WAIT_BOUND);
    };
    QVERIFY(unavailable());

    // It stays when the page is gone, and a second one opens beside it.
    QVERIFY(OpenView(page.fe, QStringLiteral("OverviewView.qml")));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(!MainItem(page.fe, "menuShowDetails"));
    QVERIFY(unavailable());
    QVERIFY(OpenView(page.fe, QStringLiteral("HistoryView.qml")));
    page.history().setCurrentRow(1);
    QVERIFY(Trigger(page.fe, "menuShowDetails", "triggered"));
    QVERIFY(qml_test::PumpUntil([&] { return windows().size() == 2; }, qml_test::WAIT_BOUND));
    for (QQuickWindow* open : windows()) open->close();
    QVERIFY(closed());

    // None opens once a quit was asked for.
    page.fe.provider().shell().setQuitRequested();
    page.history().requestDetails();
    QVERIFY(!qml_test::PumpUntil([&] { return !windows().empty(); }, 100ms));
}
