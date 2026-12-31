// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_GUIFRONTENDTESTS_H
#define BITCOIN_QT_TEST_GUIFRONTENDTESTS_H

#include <QObject>
#include <QTest>

class GUIFrontEndTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanupTestCase();
    void detachSequence();
    void guardRunsDetachOnThrow();
    void detachResumesAfterThrowingHook();
    void guardRunsEveryHookPastTwoThrows();
    void bridgeSlotSignatures();
    void coreStopQuitDefaultsToRequestQuit();
    void failedStartWaitsForItsMessages_data();
    void failedStartWaitsForItsMessages();
    void widgetsPathBlocksUntilSlotReturns();
    void detachClosesBeforeFirstHook();
    void queuedModalMessageNeverBlocksPostingThread();
    void queuedModalMessageIsLogged();
    void widgetsFrontEndKeepsTheOldRouting();
    void detachGuardReapsGlobalPool();
    void detachGuardReapsJobStartedByHook();
    void detachGuardKeepsPoolThreads();
};

#endif // BITCOIN_QT_TEST_GUIFRONTENDTESTS_H
