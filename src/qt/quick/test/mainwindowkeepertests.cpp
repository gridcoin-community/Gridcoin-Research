// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "mainwindowkeepertests.h"

#include "modelharness.h"
#include "qmltestutil.h"
#include "windowtestutil.h"

#include <qt/guiutil.h>
#include <qt/quick/mainwindowkeeper.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QMoveEvent>
#include <QObject>
#include <QPoint>
#include <QRect>
#include <QResizeEvent>
#include <QScreen>
#include <QSettings>
#include <QSize>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <QWindow>

#include <chrono>
#include <memory>
#include <optional>

namespace {

using namespace std::chrono_literals;

//! Longer than the time MainWindowKeeper lets a new rectangle settle.
constexpr std::chrono::milliseconds SETTLED{600};

//! What a window has before a keeper prepares it.
const QRect UNTOUCHED{50, 60, 400, 300};

QString Key()
{
    return GUIUtil::nodeSettingsKey(QStringLiteral("QmlMainWindowGeometry"));
}

QVariantMap Stored(const QVariant& position, const QVariant& size)
{
    return QVariantMap{{QStringLiteral("position"), position},
                       {QStringLiteral("size"), size},
                       {QStringLiteral("maximized"), false}};
}

QVariantMap Stored(const QRect& rect)
{
    return Stored(rect.topLeft(), rect.size());
}

//! The rectangle a window gets from a keeper that finds `stored`.
QRect PreparedWith(const QVariant& stored, const QSize& minimum = QSize(0, 0))
{
    QSettings().setValue(Key(), stored);
    QWindow window;
    window.setMinimumSize(minimum);
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.setSettingsReady(true);
    keeper.prepareWindow(&window);
    return window.geometry();
}

//! The settings after a run that finds `stored` and never shows its window.
QVariantMap StoredAgain(const QVariantMap& stored)
{
    QSettings().setValue(Key(), stored);
    QWindow window;
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.setSettingsReady(true);
    keeper.prepareWindow(&window);
    keeper.save();
    return QSettings().value(Key()).toMap();
}

//! Counts the Move and Resize events that a window receives.
class GeometryEvents : public QObject
{
public:
    explicit GeometryEvents(QWindow& window) { window.installEventFilter(this); }

    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() == QEvent::Move || event->type() == QEvent::Resize) ++count;
        return false;
    }

    int count{0};
};

} // namespace

// The rectangle of a maximized window is never taken for its normal one.
void QmlMainWindowKeeperTests::maximizedRectangleNotKept()
{
    const QRect normal(60, 70, 420, 320);
    const QRect whole = QGuiApplication::primaryScreen()->availableGeometry().adjusted(2, 2, -2, -2);
    QWindow window;
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.prepareWindow(&window);
    window.show();
    window.setGeometry(normal);
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), normal);

    // (a) Events that come while the window is maximized, or minimized from it.
    const auto resized = [&] {
        QResizeEvent event(window.size(), QSize(1, 1));
        QCoreApplication::sendEvent(&window, &event);
        QVERIFY(qml_test::PumpThrough(SETTLED));
    };
    window.showMaximized();
    resized();
    QVERIFY(window.geometry() != normal);
    QCOMPARE(keeper.normalGeometry(), normal);
    keeper.minimizeWindow();
    resized();
    QCOMPARE(keeper.normalGeometry(), normal);

    // (b) As Qt reports a maximize on Windows: the new rectangle first, while
    // the state is still the normal one, and then the state.
    window.showNormal();
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(window.geometry(), normal);
    GeometryEvents events(window);
    window.setGeometry(whole);
    QVERIFY(qml_test::PumpUntil([&] { return events.count > 0; }, qml_test::WAIT_BOUND));
    QCOMPARE(window.windowStates(), Qt::WindowStates(Qt::WindowNoState));
    window.showMaximized();
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), normal);

    // (c) A new rectangle that is followed at once by a minimize.
    window.showNormal();
    window.setGeometry(normal);
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), normal);
    events.count = 0;
    window.setGeometry(normal.translated(30, 40));
    keeper.minimizeWindow();
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QVERIFY(events.count > 0);
    QCOMPARE(window.windowStates(), Qt::WindowStates(Qt::WindowMinimized));
    QCOMPARE(keeper.normalGeometry(), normal);
}

// A stored value that does not fit is put right or ignored.
void QmlMainWindowKeeperTests::badGeometryIgnored()
{
    qml_test::ModelHarnessIsolation isolation;
    const QRect screen = QGuiApplication::primaryScreen()->availableGeometry();

    // The control: a good one is used.
    const QRect good(100, 110, 500, 350);
    QCOMPARE(PreparedWith(Stored(good)), good);

    // Malformed.
    QCOMPARE(PreparedWith(QStringLiteral("x")), UNTOUCHED);
    QCOMPARE(PreparedWith(Stored(good.topLeft(), QStringLiteral("x"))), UNTOUCHED);
    QCOMPARE(PreparedWith(Stored(QStringLiteral("x"), good.size())), QRect(UNTOUCHED.topLeft(), good.size()));

    // Larger than the screen: its free area is the limit.
    QCOMPARE(PreparedWith(Stored(QRect(10, 20, 5000, 4000))).size(), screen.size());

    // Off every screen: the size stays and the position goes.
    const QRect dropped = PreparedWith(Stored(QRect(screen.right() + 1000, 20, 500, 350)));
    QCOMPARE(dropped.size(), QSize(500, 350));
    QCOMPARE(dropped.topLeft(), UNTOUCHED.topLeft());

    // Of the title bar, taken as the 30 pixels above the rectangle, 100 by 15
    // must be on a screen: at the right, bottom and top edges.
    const int left = screen.x() + screen.width() - 100;
    const int bottom = screen.y() + screen.height() + 15;
    const int top = screen.y() + 15;
    QCOMPARE(PreparedWith(Stored(QRect(left, 20, 500, 350))).x(), left);
    QCOMPARE(PreparedWith(Stored(QRect(left + 1, 20, 500, 350))).x(), UNTOUCHED.x());
    QCOMPARE(PreparedWith(Stored(QRect(10, bottom, 500, 350))).y(), bottom);
    QCOMPARE(PreparedWith(Stored(QRect(10, bottom + 1, 500, 350))).y(), UNTOUCHED.y());
    QCOMPARE(PreparedWith(Stored(QRect(10, top, 500, 350))).y(), top);
    QCOMPARE(PreparedWith(Stored(QRect(10, top - 1, 500, 350))).y(), UNTOUCHED.y());
}

// Until the models are attached the settings are neither read nor written.
void QmlMainWindowKeeperTests::noGeometryWithoutAttach()
{
    qml_test::ModelHarnessIsolation isolation;
    const QVariantMap stored = Stored(QRect(100, 110, 500, 350));
    QSettings().setValue(Key(), stored);

    QWindow window;
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.prepareWindow(&window);
    window.show();
    QCOMPARE(window.geometry(), UNTOUCHED);
    keeper.save();
    QCOMPARE(QSettings().value(Key()).toMap(), stored);

    // The control: once they may be, the same window is stored.
    keeper.setSettingsReady(true);
    keeper.save();
    QCOMPARE(QSettings().value(Key()).toMap(), Stored(UNTOUCHED));
}

// The keeper does nothing without a window, takes the first one only, and
// outlives it.
void QmlMainWindowKeeperTests::followsOneWindow()
{
    qml_test::ModelHarnessIsolation isolation;
    auto first = std::make_unique<QWindow>();
    QWindow second;
    first->setGeometry(UNTOUCHED);
    second.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.setSettingsReady(true);
    const auto use = [&keeper] {
        keeper.minimizeWindow();
        keeper.restoreWindow();
        keeper.save();
    };

    keeper.prepareWindow(nullptr);
    use();
    QVERIFY(!QSettings().contains(Key()));

    keeper.prepareWindow(first.get());
    keeper.prepareWindow(&second);
    keeper.restoreWindow();
    QVERIFY(first->isVisible());
    QVERIFY(!second.isVisible());

    // Destroyed while a new rectangle settles.
    QResizeEvent event(first->size(), QSize(1, 1));
    QCoreApplication::sendEvent(first.get(), &event);
    first.reset();
    QVERIFY(qml_test::PumpThrough(SETTLED));
    use();
    QVERIFY(!QSettings().contains(Key()));
}

// A stored size below the window's minimum is raised to it, and the minimum
// also wins over the limit that the screen sets.
void QmlMainWindowKeeperTests::minimumSizeWins()
{
    qml_test::ModelHarnessIsolation isolation;
    const QRect screen = QGuiApplication::primaryScreen()->availableGeometry();
    QCOMPARE(PreparedWith(Stored(QRect(100, 110, 120, 60)), QSize(300, 200)), QRect(100, 110, 300, 200));
    QCOMPARE(PreparedWith(Stored(QRect(10, 20, 5000, 4000)), QSize(screen.width() + 50, 200)).size(),
             QSize(screen.width() + 50, screen.height()));
}

// A move alone and a resize alone each give the new normal rectangle.
void QmlMainWindowKeeperTests::movesAndResizesAreFollowed()
{
    QWindow window;
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.prepareWindow(&window);
    window.show();
    QVERIFY(qml_test::PumpThrough(SETTLED));

    window.setPosition(70, 80);
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), QRect(QPoint(70, 80), UNTOUCHED.size()));
    window.resize(420, 320);
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), QRect(70, 80, 420, 320));
}

// A hide takes the rectangle at once. What a hidden window reports, on X11 its
// maximized rectangle in the normal state, is not taken: neither by a wait that
// had begun before the hide nor by a new one.
void QmlMainWindowKeeperTests::hideEndsTheWait()
{
    QWindow window;
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    keeper.prepareWindow(&window);
    window.show();
    QVERIFY(qml_test::PumpThrough(SETTLED));

    QResizeEvent event(window.size(), QSize(1, 1));
    QCoreApplication::sendEvent(&window, &event);
    window.hide();
    QCOMPARE(keeper.normalGeometry(), UNTOUCHED);
    const QRect while_hidden(5, 6, 600, 500);
    window.setGeometry(while_hidden);
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), UNTOUCHED);

    // The offscreen platform tells a hidden window nothing, so its events are
    // sent here.
    GeometryEvents events(window);
    QMoveEvent moved(while_hidden.topLeft(), UNTOUCHED.topLeft());
    QCoreApplication::sendEvent(&window, &moved);
    QResizeEvent resized(while_hidden.size(), UNTOUCHED.size());
    QCoreApplication::sendEvent(&window, &resized);
    QCOMPARE(events.count, 2);
    QCOMPARE(window.geometry(), while_hidden);
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), UNTOUCHED);

    // The control: shown again, the window is followed.
    window.show();
    QVERIFY(qml_test::PumpThrough(SETTLED));
    QCOMPARE(keeper.normalGeometry(), while_hidden);
}

// The normal rectangle of a maximized window is stored near the corner of the
// window's screen when its center is not on that screen. A window that is not
// maximized keeps such a place.
void QmlMainWindowKeeperTests::offScreenRectangleBelowMaximized()
{
    qml_test::ModelHarnessIsolation isolation;
    const QRect screen = QGuiApplication::primaryScreen()->availableGeometry();
    const QString maximized = QStringLiteral("maximized");
    const QRect outside(screen.x() + screen.width() - 100, screen.y() + 20, 500, 350);

    QVariantMap stored = Stored(outside);
    QCOMPARE(StoredAgain(stored), stored);

    stored.insert(maximized, true);
    QVariantMap moved = Stored(QRect(screen.topLeft() + QPoint(50, 50), outside.size()));
    moved.insert(maximized, true);
    QCOMPARE(StoredAgain(stored), moved);

    // The control: a rectangle on the screen stays.
    stored = Stored(QRect(100, 110, 500, 350));
    stored.insert(maximized, true);
    QCOMPARE(StoredAgain(stored), stored);
}

// A maximized window whose normal rectangle is not known stores none.
void QmlMainWindowKeeperTests::maximizedWithoutRectangle()
{
    qml_test::ModelHarnessIsolation isolation;
    const QVariantMap stored{{QStringLiteral("maximized"), true}};
    QCOMPARE(StoredAgain(stored), stored);
}

// Only a window that is on top at its four corners and in its middle is hidden,
// and none while a modal window is open. The rest is the caller's to show.
void QmlMainWindowKeeperTests::toggleHidesOnlyAWindowOnTop()
{
    QWindow window;
    QWindow other;
    window.setGeometry(UNTOUCHED);
    MainWindowKeeper keeper;
    // The one point where `above` is on top; elsewhere the window is.
    std::optional<QPoint> point;
    QWindow* above = &other;
    keeper.setTopLevelProbe([&](const QPoint& at) -> QWindow* { return point && at == *point ? above : &window; });
    QVERIFY2(!keeper.toggleWindow(), "there is no window yet");
    keeper.prepareWindow(&window);

    QVERIFY(!keeper.toggleWindow());
    QVERIFY2(!window.isVisible(), "a hidden window is the caller's to show");
    keeper.restoreWindow();
    QCOMPARE(window.geometry(), UNTOUCHED);
    keeper.minimizeWindow();
    QVERIFY(!keeper.toggleWindow());
    QVERIFY2(window.isVisible(), "a minimized window was hidden");
    keeper.restoreWindow();

    const int right = UNTOUCHED.x() + UNTOUCHED.width() - 1;
    const int bottom = UNTOUCHED.y() + UNTOUCHED.height() - 1;
    for (const QPoint& at : {UNTOUCHED.topLeft(), QPoint(right, UNTOUCHED.y()), QPoint(UNTOUCHED.x(), bottom),
                             QPoint(right, bottom),
                             UNTOUCHED.topLeft() + QPoint(UNTOUCHED.width() / 2, UNTOUCHED.height() / 2)}) {
        point = at;
        // Another window of this program, then another program's.
        for (QWindow* const top : {&other, static_cast<QWindow*>(nullptr)}) {
            above = top;
            const QByteArray where = QByteArray::number(at.x()) + ',' + QByteArray::number(at.y());
            QVERIFY2(!keeper.toggleWindow(), where.constData());
            QVERIFY2(window.isVisible(), where.constData());
        }
    }
    point.reset();

    QWindow modal;
    modal.setModality(Qt::ApplicationModal);
    modal.show();
    QVERIFY(QGuiApplication::modalWindow() == &modal);
    QVERIFY(!keeper.toggleWindow());
    QVERIFY2(window.isVisible(), "the window was hidden under a modal one");
    modal.hide();
    QVERIFY(!QGuiApplication::modalWindow());

    QVERIFY(keeper.toggleWindow());
    QVERIFY(!window.isVisible());
    QVERIFY2(!(window.windowStates() & Qt::WindowMinimized), "the window was minimized before it was hidden");
}

// The platform's own answer, where it gives one.
void QmlMainWindowKeeperTests::defaultProbeSeesACoveringWindow()
{
    // A platform without stacking can answer in the order of creation, either
    // way round, so there is one window on each side.
    QWindow before;
    QWindow window;
    QWindow after;
    const QRect place(100, 110, 400, 300);
    for (QWindow* const each : {&before, &window, &after}) each->setGeometry(place);
    MainWindowKeeper keeper;
    keeper.prepareWindow(&window);
    window.show();
    const auto on_top = [&](QWindow& expected) {
        return qml_test::PumpUntil([&] { return QGuiApplication::topLevelAt(place.center()) == &expected; }, 1s);
    };
    if (!on_top(window)) QSKIP("This platform does not tell which window is on top");

    QWindow* cover = nullptr;
    for (QWindow* const each : {&before, &after}) {
        each->show();
        each->raise();
        if (on_top(*each)) {
            cover = each;
            break;
        }
        each->hide();
    }
    if (!cover) QSKIP("This platform reports no window above another");
    QVERIFY(!keeper.toggleWindow());
    QVERIFY2(window.isVisible(), "a covered window was hidden");
    cover->hide();
    QVERIFY(on_top(window));
    QVERIFY(keeper.toggleWindow());
    QVERIFY(!window.isVisible());
}
