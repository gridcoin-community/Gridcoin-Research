// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "pumptests.h"

#include "qmltestutil.h"

#include <QMetaObject>
#include <QObject>
#include <QRegularExpression>
#include <QRegularExpressionMatch>
#include <QString>
#include <QtGlobal>

#include <chrono>
#include <iostream>
#include <sstream>
#include <streambuf>
#include <thread>

namespace {

using namespace std::chrono_literals;
using qml_test::PumpUntil;
using Clock = std::chrono::steady_clock;

//! Keeps what is written to std::cerr while it lives.
class CerrCapture
{
public:
    CerrCapture() : m_old(std::cerr.rdbuf(m_text.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(m_old); }
    CerrCapture(const CerrCapture&) = delete;
    CerrCapture& operator=(const CerrCapture&) = delete;

    QString text() const { return QString::fromStdString(m_text.str()); }

private:
    std::ostringstream m_text;
    std::streambuf* m_old;
};

} // namespace

//! The answer comes from another thread while this one stands still for longer
//! than the bound, and it takes two more turns.
void QmlPumpTests::answerQueuedInAStallIsSeen()
{
    qml_test::Watchdog watchdog("answerQueuedInAStallIsSeen");
    QObject target;
    int turns = 0;
    bool first = false;
    bool asked = false;
    bool second = false;
    const auto done = [&] {
        if (++turns == 1) {
            std::thread([&] {
                QMetaObject::invokeMethod(&target, [&] { first = true; }, Qt::QueuedConnection);
            }).join();
            std::this_thread::sleep_for(1100ms);
        } else if (first && !asked) {
            asked = true;
            QMetaObject::invokeMethod(&target, [&] { second = true; }, Qt::QueuedConnection);
        }
        return second;
    };
    bool held = false;
    QString log;
    {
        CerrCapture capture;
        held = PumpUntil(done, 1s);
        log = capture.text();
    }
    QVERIFY2(held, "the wait ended with the answer in the queue");

    // The log tells how long the longest turn was, and the bound.
    const QRegularExpressionMatch line = QRegularExpression(
        QStringLiteral("^PumpUntil: a turn took (\\d+) ms; bound 1000 ms, waited \\d+ ms, done\\n$")).match(log);
    QVERIFY2(line.hasMatch(), qPrintable(log));
    QVERIFY2(line.captured(1).toInt() >= 1100, qPrintable(log));
}

//! Counted in turns, which hold on a slow machine too: each takes 5 ms or more.
void QmlPumpTests::waitThatNeverHoldsEnds()
{
    qml_test::Watchdog watchdog("waitThatNeverHoldsEnds");
    int turns = 0;
    const auto start = Clock::now();
    // The count ends a wait that would go on.
    QVERIFY2(!PumpUntil([&] { return ++turns > 500; }, 300ms), "the wait did not end by itself");
    QVERIFY(Clock::now() - start >= 300ms);
    // Sixty turns of the loop, and the last look.
    QVERIFY2(turns <= 61, qPrintable(QString::number(turns)));
}

void QmlPumpTests::slowTurnsEnd()
{
    qml_test::Watchdog watchdog("slowTurnsEnd");
    int turns = 0;
    const auto slow = [&] {
        ++turns;
        std::this_thread::sleep_for(200ms);
        return false;
    };
    // Each turn counts for 100 ms: three, and the last look.
    QVERIFY(!PumpUntil(slow, 300ms));
    QCOMPARE(turns, 4);

    // The bound would allow ten; the clock ends the wait after six at most.
    turns = 0;
    auto start = Clock::now();
    QVERIFY(!PumpUntil(slow, 1s, 1100ms));
    QVERIFY(Clock::now() - start >= 1100ms);
    QVERIFY2(turns <= 7, qPrintable(QString::number(turns)));

    // A clock bound below the bound does not shorten the wait.
    start = Clock::now();
    QVERIFY(!PumpUntil([] { return false; }, 300ms, 50ms));
    QVERIFY(Clock::now() - start >= 300ms);
}
