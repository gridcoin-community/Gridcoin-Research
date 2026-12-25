// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_RESEARCHERSETUPTESTS_H
#define BITCOIN_QT_QUICK_TEST_RESEARCHERSETUPTESTS_H

#include <QObject>
#include <QTest>

//! ResearcherSetup over the models and fakes of a qml_test::ModelHarness and a
//! real call runner, without QML: the pages, the calls and their threads, and
//! what a late result does.
class QmlResearcherSetupTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void startPageOrder();
    void outOfSyncShowsTheNotice();
    void pendingBeaconStartsOnTheSummary();
    void missingPagesOpenAsTheModePage();
    void modesWithoutPagesCannotBeContinued();
    void pagesFollowTheChoice();
    void openingPreselectsTheMode();
    void modeDetailChoiceCounts();
    void stakingOnlyIsSavedOffTheGuiThread();
    void closedWhileSaving();
    void reopenedWhileSaving();
    void oldPushKeepsTheStakingOnlyPage();
    void failedStakingOnlySwitchShowsAnError();
    void actionNeededNotifiesOnce();
    void backFromTheEmailPage();
    void emailCheck();
    void saveRunsOffTheGuiThreadInOrder();
    void failedSaveKeepsThePage();
    void failedReloadGoesOn();
    void lostConnectionInReloadIsReported();
    void refreshesDuringAReadMakeOneMore();
    void projectReadLeavesTheSerialLane();
    void lateProjectReadIsSilent();
    void nextWizardReadsItsOwnProjects();
    void continueReadsTheStateAgain();
    void missingBoincIsDecidedFromTheRead();
    void waitEndsWithTheRead();
    void maskHidesTheTableToo();
    void reopeningForgetsTheEmailAndTheRows();
    void reopenedBeforeTheSaveIsShown();
    void attachedAgainReadsTheProjects();
    void refreshShowsWhatItRead();
    void tableSortsByTheColumn();
    void savingKeepsTheAnswers();
    void reopeningForgetsTheChoice();
    void detachEndsTheSetup();
    void detachedWhileSaving();
    void queuedSaveIsMadeAtQuit();
    void laterSaveSurvivesARefusedOne();
};

#endif // BITCOIN_QT_QUICK_TEST_RESEARCHERSETUPTESTS_H
