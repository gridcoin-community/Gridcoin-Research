// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_POLLWIRINGTESTS_H
#define BITCOIN_QT_QUICK_TEST_POLLWIRINGTESTS_H

#include <QObject>
#include <QTest>

//! The voting page and its windows bound to `Polls`, through the real root and
//! QmlFrontEnd over a qml_test::ModelHarness.
class QmlPollWiringTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void detailsWindow();
    void plainText();
    void windowsOutliveThePage();
    void pageWiring();
    void frontEndAttachesAndDetaches();
    void cardTexts();
    void pageWithoutSync();
    void refreshAndSortButtons();
    void outOfSyncRefuses();
    void voteWindow();
    void voteAfterTheListMoved();
    void oneVoteAtATime();
    void twoVoteWindows();
    void noVoteAfterTheDetach();
    void promptInItsWindow();
    void closedAtPassphrase();
    void closedDuringSend();
    void typesFromCore();
    void typesReadAgain();
    void lostConnectionReachesTheFrontEnd();
    void limitsAndLocks();
    void answerRows();
    void projectPoll();
    void submissionMatchesWidgets();
    void typedDaysAreSent();
    void pollOutcomes();
    void backFromAFailure();
    void pollAsksForThePassphrase();
    void twoCreateWindows();
    void pollClosedDuringSend();
    void createWindowKeepsText();
    void newPollNotice();
};

#endif // BITCOIN_QT_QUICK_TEST_POLLWIRINGTESTS_H
