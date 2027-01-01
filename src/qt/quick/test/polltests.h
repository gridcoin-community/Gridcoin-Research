// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_POLLTESTS_H
#define BITCOIN_QT_QUICK_TEST_POLLTESTS_H

#include <QObject>
#include <QTest>

//! PollsAdapter, PollListModel and PollSubmitter over a real VotingModel, a
//! fake VotingManager and the test's own call runner.
class QmlPollTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void readsOffGuiThread();
    void oneReadInFlight();
    void mappingMatchesWidgets();
    void cardRules();
    void mergeKeepsPlace();
    void staleMarker();
    void countdown();
    void searchAndSort();
    void unavailable();
    void completedWaits();
    void completedList();
    void timerReads();
    void detachDropsRead();
    void detailsOfAnEndedPoll();
    void lostConnection();
    void readFailureKeepsList();
    void rowText();
    void voteAsksFirst();
    void voteOutcomes();
    void lockedAgain();
    void syncLostBeforeSubmit();
    void lostDuringSend();
    void feeBeforeSubmit();
    void formWaitsForTheSync();
    void connectionLostBeforeThePoll();
    void oneRequestAtTheFee();
    void detachedMidway();
    void notices();
};

#endif // BITCOIN_QT_QUICK_TEST_POLLTESTS_H
