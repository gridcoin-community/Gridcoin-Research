// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_WINDOWTESTUTIL_H
#define BITCOIN_QT_QUICK_TEST_WINDOWTESTUTIL_H

#include "modelharness.h"
#include "qmltestutil.h"

#include <logging.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/shelladapter.h>

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QMetaObject>
#include <QObject>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlExpression>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QTranslator>
#include <QVariant>
#include <QWindow>

#include <chrono>
#include <exception>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

//! Helpers of the tests that show the front end's own windows or follow what the
//! shell signals for a close.
namespace qml_test {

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

//! Keeps the lines the core logger is given while it lives. Build it before
//! the front end, so it outlives every call the front end makes.
class LogCapture
{
public:
    LogCapture()
        : m_callback(LogInstance().PushBackCallback([this](const std::string& line) {
              // Runs under the logger's own lock, so it must not log.
              std::lock_guard<std::mutex> lock(m_mutex);
              m_lines.push_back(line);
          }))
    {
    }
    ~LogCapture() { LogInstance().DeleteCallback(m_callback); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    void clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lines.clear();
    }

    //! The captured lines that contain `needle`.
    int count(const std::string& needle) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        int n = 0;
        for (const std::string& line : m_lines) {
            if (line.find(needle) != std::string::npos) ++n;
        }
        return n;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<std::string> m_lines;
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! A translator that marks every text of the named contexts with the
//! context's name, so a test can tell which context a label was looked up in.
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

//! The errors the runner's policy was handed since the last call.
inline std::vector<std::pair<std::string, QThread*>> TakeFailures()
{
    return std::exchange(g_failed, {});
}

//! The object named `name` under `parent`, or null.
inline QObject* Child(QObject* parent, const char* name)
{
    return parent ? parent->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
}

inline QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QString();
}

inline bool Visible(QObject* object)
{
    return object && object->property("visible").toBool();
}

inline bool Enabled(QObject* object)
{
    return object && object->property("enabled").toBool();
}

//! Clicks a button by emitting its clicked signal through its meta-object.
inline bool Click(QObject* button)
{
    return button && QMetaObject::invokeMethod(button, "clicked");
}

//! Clicks a key on `window`, then lets the event loop run once.
inline void Press(QWindow* window, char key, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
{
    QTest::keyClick(window, key, modifiers);
    QCoreApplication::processEvents();
}

inline void Press(QWindow* window, Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
{
    QTest::keyClick(window, key, modifiers);
    QCoreApplication::processEvents();
}

//! Evaluates `expression` in the context `object` was created in, with
//! `object` as the scope; `error` holds the engine's message when it fails.
inline QVariant EvaluateIn(QObject* object, const QString& expression, QString& error)
{
    QQmlExpression expr(QQmlEngine::contextForObject(object), object, expression);
    QVariant value = expr.evaluate();
    error = expr.hasError() ? expr.error().toString() : QString();
    return value;
}

//! Runs `act` inside the application's event loop. True when the loop returned
//! because the application quit, false when it had to be ended after `wait`.
inline bool LoopReturns(const std::function<void()>& act, std::chrono::milliseconds wait)
{
    QTimer bound;
    bound.setSingleShot(true);
    bound.setInterval(wait);
    QObject::connect(&bound, &QTimer::timeout, &bound, [] { QCoreApplication::exit(2); });
    bound.start();
    QMetaObject::invokeMethod(&bound, [act] { act(); }, Qt::QueuedConnection);
    return qApp->exec() == 0;
}

//! Joins the global pool, so no pooled read outlives the harness's fakes.
inline void ReapPool()
{
    QThreadPool::globalInstance()->waitForDone();
}

//! Records, in their order, the signals that ShellAdapter sends for a close or an
//! exit.
class CloseSignals : public QObject
{
public:
    explicit CloseSignals(ShellAdapter& shell)
    {
        connect(&shell, &ShellAdapter::exitConfirmationRequested, this, [this] { m_seen << QStringLiteral("ask"); });
        connect(&shell, &ShellAdapter::exitConfirmationClosed, this, [this] { m_seen << QStringLiteral("closed"); });
        connect(&shell, &ShellAdapter::minimizeRequested, this, [this] { m_seen << QStringLiteral("minimize"); });
        connect(&shell, &ShellAdapter::hideToTrayRequested, this, [this] { m_seen << QStringLiteral("hide"); });
    }

    //! Those since the last call, separated by spaces.
    QString take() { return std::exchange(m_seen, {}).join(QLatin1Char(' ')); }

private:
    QStringList m_seen;
};

//! Processes events until none has moved or resized a window for `span`, by a
//! timer, and then for five turns of the event loop more, since what one turn
//! handles can queue something for the next. PumpFor ends by the clock: after a
//! stall it can leave a timer that is overdue, or such a second event, for later.
inline bool PumpThrough(std::chrono::milliseconds span)
{
    struct Restarter : QObject {
        bool eventFilter(QObject*, QEvent* event) override
        {
            if (event->type() == QEvent::Move || event->type() == QEvent::Resize) restart();
            return false;
        }
        void restart()
        {
            timer.start();
            turns = 0;
        }
        QTimer timer;
        int turns{0};
    } waiting;
    waiting.timer.setSingleShot(true);
    waiting.timer.setTimerType(Qt::PreciseTimer);
    waiting.timer.setInterval(span);
    qApp->installEventFilter(&waiting);
    waiting.restart();
    return PumpUntil([&] { return !waiting.timer.isActive() && ++waiting.turns > 5; }, std::chrono::seconds(10));
}

//! What the root tests do before their checks: the splash, the root, the
//! models, then the main window. False when the root did not load.
inline bool Preamble(QmlFrontEnd& fe, ModelHarness& harness)
{
    fe.createSplash();
    try {
        fe.construct();
    } catch (const std::exception& e) {
        qWarning("construct() threw: %s", e.what());
        return false;
    }
    if (!fe.rootObject()) return false;
    fe.attachModels(harness.bundle());
    fe.showMain(false);
    return true;
}

//! The root's main window.
inline QQuickWindow* MainWindow(QmlFrontEnd& fe)
{
    QObject* root = fe.rootObject();
    return root ? qobject_cast<QQuickWindow*>(root->property("mainWindow").value<QObject*>()) : nullptr;
}

//! Hides the main window, brings it back with `show` and tells whether it is
//! visible while `top` is the active window, which may take up to `bound`. The
//! offscreen platform reports no stacking, so the activation, which goes with
//! each raise, stands for it.
inline bool ComesBackBelow(QQuickWindow* main, QWindow* top, const std::function<void()>& show,
                           std::chrono::milliseconds bound)
{
    main->hide();
    show();
    const auto below = [&] { return main->isVisible() && QGuiApplication::focusWindow() == top; };
    if (!PumpUntil(below, bound)) return false;
    // Past every activation that `show` queued.
    PumpFor(std::chrono::milliseconds(200));
    return below();
}

//! Whether the active window stays the active one throughout `act`: no other
//! window is activated on the way, not even for a moment.
inline bool ActivationStays(const std::function<void()>& act)
{
    int changes = 0;
    QObject context;
    QObject::connect(qGuiApp, &QGuiApplication::focusWindowChanged, &context, [&changes] { ++changes; });
    act();
    PumpFor(std::chrono::milliseconds(200));
    return changes == 0;
}

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_WINDOWTESTUTIL_H
