// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/bitcoinguitests.h"

#include "qt/bitcoingui.h"
#include "qt/upgradeqt.h"

#include <QString>

#ifdef WIN32
#include "qt/test/interfacefakes.h"
#include "qt/winshutdownmonitor.h"

#include <QByteArray>

#include <windows.h>
#endif

namespace {
// Neither digit string occurs inside the other, so a check for one cannot be
// satisfied by the other.
constexpr double COIN_WEIGHT = 4321.0;
constexpr double NET_WEIGHT = 98765000.0;

// One week: 52.14 stakes per year, shown as "4.35 times per month".
constexpr unsigned int ETTS_SECONDS = 7 * 24 * 3600;
const QString FREQUENCY = QStringLiteral("4.35 times per month");

const QString MASK = QStringLiteral("#.##");
const QString WARNINGS = QStringLiteral("No mature coins");

#ifdef WIN32
// The type of the result a native event filter fills.
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
using NativeResult = qintptr;
#else
using NativeResult = long;
#endif

const QByteArray GENERIC_MSG = QByteArrayLiteral("windows_generic_MSG");

MSG Message(UINT message)
{
    MSG msg{};
    msg.message = message;
    return msg;
}
#endif
} // anonymous namespace

void BitcoinGUITests::stakingToolTipUnmaskedShowsWeightAndFrequency()
{
    const QString tip = BitcoinGUI::StakingToolTip(true, NET_WEIGHT, COIN_WEIGHT, ETTS_SECONDS, false, WARNINGS);

    QVERIFY2(tip.contains("4321"), qPrintable(tip));
    QVERIFY2(tip.contains("98765000"), qPrintable(tip));
    QVERIFY2(tip.contains(FREQUENCY), qPrintable(tip));
    QCOMPARE(tip.count(MASK), 0);

    const QString not_staking = BitcoinGUI::StakingToolTip(false, NET_WEIGHT, COIN_WEIGHT, ETTS_SECONDS, false, WARNINGS);

    QVERIFY2(not_staking.contains(WARNINGS), qPrintable(not_staking));
    QVERIFY2(not_staking.contains(FREQUENCY), qPrintable(not_staking));
    QCOMPARE(not_staking.count(MASK), 0);
}

void BitcoinGUITests::stakingToolTipMaskedHidesWeightAndFrequency()
{
    const QString tip = BitcoinGUI::StakingToolTip(true, NET_WEIGHT, COIN_WEIGHT, ETTS_SECONDS, true, WARNINGS);

    QVERIFY2(!tip.contains("4321"), qPrintable(tip));
    QVERIFY2(!tip.contains("4.35"), qPrintable(tip));
    QVERIFY2(!tip.contains("times per"), qPrintable(tip));
    QVERIFY2(tip.contains("98765000"), qPrintable(tip));
    QCOMPARE(tip.count(MASK), 2);
}

void BitcoinGUITests::notStakingToolTipMaskedHidesFrequency()
{
    const QString tip = BitcoinGUI::StakingToolTip(false, NET_WEIGHT, COIN_WEIGHT, ETTS_SECONDS, true, WARNINGS);

    QVERIFY2(!tip.contains("4.35"), qPrintable(tip));
    QVERIFY2(!tip.contains("times per"), qPrintable(tip));
    QVERIFY2(tip.contains(WARNINGS), qPrintable(tip));
    QCOMPARE(tip.count(MASK), 1);
}

void BitcoinGUITests::unableToStakeToolTipIgnoresMask()
{
    const QString unmasked = BitcoinGUI::StakingToolTip(false, NET_WEIGHT, 0.0, ETTS_SECONDS, false, WARNINGS);
    const QString masked = BitcoinGUI::StakingToolTip(false, NET_WEIGHT, 0.0, ETTS_SECONDS, true, WARNINGS);

    QCOMPARE(unmasked, QStringLiteral("Unable to stake: No mature coins"));
    QCOMPARE(masked, unmasked);
}

// Settings offers "Autounlock for staking" only in the split build, and only where the
// core has a store for the passphrase. Set up or not, it is offered, since it is also
// where autounlock is turned off.
void BitcoinGUITests::autoUnlockActionShownOnlyInMultiprocessWithAStore()
{
    AutoUnlockStoreStatus windows;
    windows.supported = true;
    windows.scope = "machine";

    int asked = 0;
    const auto reads = [&asked](const AutoUnlockStoreStatus& status) {
        return [&asked, status] {
            ++asked;
            return status;
        };
    };

    // The monolith hides it, and does not ask the core, even where its own in-process
    // store is supported, as it is on Windows.
    QVERIFY(!BitcoinGUI::AutoUnlockActionVisible(/*multiprocess=*/false, reads(windows)));
    QCOMPARE(asked, 0);

    QVERIFY(BitcoinGUI::AutoUnlockActionVisible(/*multiprocess=*/true, reads(windows)));
    QCOMPARE(asked, 1);

    QVERIFY(!BitcoinGUI::AutoUnlockActionVisible(/*multiprocess=*/true, reads(AutoUnlockStoreStatus{})));
    QCOMPARE(asked, 2);

    windows.configured = true;
    windows.problem = "the autounlock file is readable by other accounts";
    QVERIFY(BitcoinGUI::AutoUnlockActionVisible(/*multiprocess=*/true, reads(windows)));

#ifndef WIN32
    // What the core answers here, as interfaces::Wallet::getAutoUnlockStatus() does: this
    // platform has no store, so the action stays hidden even in the split build.
    QVERIFY(!GetAutoUnlockStatus().supported);
    QVERIFY(!BitcoinGUI::AutoUnlockActionVisible(/*multiprocess=*/true, [] { return GetAutoUnlockStatus(); }));
#endif
}

void BitcoinGUITests::requestedResetFollowsStartAndStop_data()
{
    using Action = UpgradeQt::ResetAction;

    QTest::addColumn<bool>("requested");
    QTest::addColumn<bool>("core_started");
    QTest::addColumn<bool>("stop_requested");
    QTest::addColumn<int>("expected");

    const auto row = [](const char* name, bool requested, bool core_started, bool stop_requested, Action expected) {
        QTest::newRow(name) << requested << core_started << stop_requested << static_cast<int>(expected);
    };

    row("nothing requested, failed start", false, false, false, Action::None);
    row("nothing requested, failed start, stop", false, false, true, Action::None);
    row("nothing requested, running", false, true, false, Action::None);
    row("nothing requested, running, stop", false, true, true, Action::None);
    row("damaged data, message read", true, false, false, Action::Delete);
    row("damaged data, stop during the message", true, false, true, Action::Keep);
    row("reset from the menu", true, true, false, Action::Delete);
    row("reset from the menu, stop while quitting", true, true, true, Action::DeleteQuietly);
}

void BitcoinGUITests::requestedResetFollowsStartAndStop()
{
    QFETCH(bool, requested);
    QFETCH(bool, core_started);
    QFETCH(bool, stop_requested);
    QFETCH(int, expected);

    QCOMPARE(static_cast<int>(UpgradeQt::DecideReset(requested, core_started, stop_requested)), expected);
}

// Windows sends the session-end messages to the window procedure, and Qt's
// window procedure gives the filter a result to fill. FALSE for
// WM_QUERYENDSESSION asks Windows to hold the session's end while the client
// shuts down.
void BitcoinGUITests::sentSessionEndMessagesAnswerFalse()
{
#ifdef WIN32
    qt_test::FakeNode node;
    WinShutdownMonitor monitor(node, /*multiprocess=*/false);

    MSG query = Message(WM_QUERYENDSESSION);
    NativeResult result = 1;
    QVERIFY(monitor.nativeEventFilter(GENERIC_MSG, &query, &result));
    QCOMPARE(result, NativeResult{0});
    QCOMPARE(node.m_start_shutdown_calls, 1);

    MSG end = Message(WM_ENDSESSION);
    result = 1;
    QVERIFY(monitor.nativeEventFilter(GENERIC_MSG, &end, &result));
    QCOMPARE(result, NativeResult{0});
    QCOMPARE(node.m_start_shutdown_calls, 1);
#else
    QSKIP("WinShutdownMonitor is built on Windows only.");
#endif
}

// A message taken from the thread's queue (one another program posted) reaches
// the filter from Qt's event dispatcher, which passes no result. It is handled
// as a sent one is, with nothing to fill.
void BitcoinGUITests::queuedSessionEndMessagesHaveNoResultToFill()
{
#ifdef WIN32
    qt_test::FakeNode node;
    WinShutdownMonitor monitor(node, /*multiprocess=*/false);

    MSG query = Message(WM_QUERYENDSESSION);
    QVERIFY(monitor.nativeEventFilter(GENERIC_MSG, &query, nullptr));
    QCOMPARE(node.m_start_shutdown_calls, 1);

    MSG end = Message(WM_ENDSESSION);
    QVERIFY(monitor.nativeEventFilter(GENERIC_MSG, &end, nullptr));
    QCOMPARE(node.m_start_shutdown_calls, 1);
#else
    QSKIP("WinShutdownMonitor is built on Windows only.");
#endif
}
