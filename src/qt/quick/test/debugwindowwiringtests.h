// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_DEBUGWINDOWWIRINGTESTS_H
#define BITCOIN_QT_QUICK_TEST_DEBUGWINDOWWIRINGTESTS_H

#include <QObject>
#include <QTest>

//! The debug window bound to Network, DebugInfo, Diagnostics and ClientStatus,
//! the footer icon and the Settings button that open it, the windows its own
//! buttons open, and the main window's openWindow(), from the carried files over
//! a qml_test::ModelHarness. None runs the application's event loop.
class QmlDebugWindowWiringTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void infoTabShowsAdapters();
    void eventLogButtonOpensLog();
    void infoButtonsOpenWindows();
    void longOptionsLabelGivesWay();
    void childWindowsOutliveTheirTab();
    void longResultsAreReadable();
    void diagnosticsRowsInPlace();
    void diagnosticsTips();
    void reopenedWindowsKeepTheirState();
    void childWindowTexts();
    void childWindowsByKeyboard();
    void closedWindowCountsOnce();
    void peerMenuSurvivesRefresh();
    void peerMenuBanTimes();
    void peerTextsInPlace();
    void peersListKeepsItsPlace();
    void banPanelUnbans();
    void detachReleasesTables();
    void canvasGetsSamples();
    void suppressedTrafficIsTold();
    void scraperLogFollowsEnd();
    void initialTabIsShown();
    void nodeTextIsPlain();
    void footerIconOpensPeers();
    void debugWindowOutlivesSettings();
    void missingFileOpensNoWindow();
    void closedWindowIsDestroyed();
    void openedWindowStaysBelowModal();
};

#endif // BITCOIN_QT_QUICK_TEST_DEBUGWINDOWWIRINGTESTS_H
