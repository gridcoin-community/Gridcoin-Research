// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SECURITYTESTS_H
#define BITCOIN_QT_QUICK_TEST_SECURITYTESTS_H

#include <QObject>

//! Security, the wallet security adapter, on a front end's call runner and a
//! modal worker over a scripted wallet: the encryption and its quit, the
//! passphrase change, the unlock for staking, the lock, the shared prompt
//! latch, the phases that refuse an answer, the detach and the unattached
//! calls. Then SecurityHost and its windows (the passphrase window and the
//! notices), the root's Lock button and Alt+7, the main window brought back
//! below what is open, a URI accepted after a quit, and the quits that wait for
//! a change or for a notice, with the exit question before them.
class QmlSecurityTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void encryptRejectsEmptyAndMismatch();
    void encryptWaitsForConfirmation();
    void encryptQuitsAfterAck();
    void encryptQuitsOnTimeout();
    void detachStopsEncryptTimer();
    void encryptFailureAndNotApplicable();
    void changePassphrase();
    void unlockForStaking();
    void lockCallsLockWalletOnce();
    void staleIdAndBusy();
    void capsLockInference();
    void promptLatchShared();
    void noPassphraseProperty();
    void passphraseWindowClearsFields();
    void noticeAcksOnClose();
    void lockButtonFollowsState();
    void trayClickKeepsWindowsAbove();
    void uriKeepsWindowsAbove();
    void uriAfterAQuitIsIgnored();
    void inFlightIgnoresRepeatAnswer();
    void answerBeforePromptRefused();
    void noWorkerRefusesTheAnswer();
    void unattachedInvokablesAreSafe();
    void encryptRunsBeforeConfirmReturns();
    void encryptRefusesCancelDuringCall();
    void hideMainHidesSecurityWindows();
    void securityLabelsReuseWidgetsContexts();
    void passphraseWindowPerRequest();
    void failedNoticeCaptionedByOperation();
    void heldCallLeavesStatusReads_data();
    void heldCallLeavesStatusReads();
    void quitLeavesHeldCallRunning_data();
    void quitLeavesHeldCallRunning();
    void cancelThenSuccess_data();
    void cancelThenSuccess();
    void cancelThenRefusal_data();
    void cancelThenRefusal();
    void cancelReachesTheCall_data();
    void cancelReachesTheCall();
    void cancelBeforeTheCallStarts_data();
    void cancelBeforeTheCallStarts();
    void escapeCancels();
    void errorsReachThePolicyOnce();
    void lockStateAndLockErrors_data();
    void lockStateAndLockErrors();
    void encryptionNoticeQuits_data();
    void encryptionNoticeQuits();
    void splitEncryptionRefused();
    void oldBackupsListed();
    void quitHeldBeforeEncryptionNotice_data();
    void quitHeldBeforeEncryptionNotice();
    void coreStopStopsThePoll();
    void coreStopEndsPolling();
    void changeWithoutQuitKeepsRunning();
    void singleProcessHoldsNoCoreStop();
    void coreStopWaitsForChange_data();
    void coreStopWaitsForChange();
    void changeHoldHasNoGap();
    void unansweredChangeHoldsNothing();
    void signalQuitIsNeverHeld_data();
    void signalQuitIsNeverHeld();
    void noticeThatCannotOpen_data();
    void noticeThatCannotOpen();
    void userQuitWaitsForChange_data();
    void userQuitWaitsForChange();
    void userQuitCanLeave();
    void userQuitLeavesUnlock_data();
    void userQuitLeavesUnlock();
    void certainQuitIsNotAsked();
    void exitQuestionTexts();
    void trayQuitAsksThenHolds();
    void autounlockNote_data();
    void autounlockNote();
    void passphraseWindowShowsItsTexts_data();
    void passphraseWindowShowsItsTexts();
    void passphraseFieldsAndKeys();
    void noticePerResult();
    void menusFollowTheState();
    void qmlQuitWaitsForChange_data();
    void qmlQuitWaitsForChange();
    void quitWaitsForEveryEnding();
    void cancelledRequestDeliversNothing();
    void detachDuringEncryptionDeliversNothing();
    void detachDropsAQueuedResult();
    void quitWithNoUserQuitSet();
    void unsetFunctionsAreAllowed();
};

#endif // BITCOIN_QT_QUICK_TEST_SECURITYTESTS_H
