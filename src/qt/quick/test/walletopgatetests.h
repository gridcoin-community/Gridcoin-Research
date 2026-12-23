// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_WALLETOPGATETESTS_H
#define BITCOIN_QT_QUICK_TEST_WALLETOPGATETESTS_H

#include <QObject>

//! WalletOps, the wallet-operation gate, on a front end's call runner and a
//! modal worker over a scripted wallet: the lock-state read, the passphrase
//! request and its answers, the capability an accepted answer begins and what
//! ends it, the shared prompt latch and the detach, and the threads its wallet
//! calls and the send adapter's run on. It runs no event loop.
class QmlWalletOpGateTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();

    void operationRunsUnderOneCapability();
    void openWalletIsGrantedAtOnce();
    void beginReturnsBeforeTheRead();
    void cancelBeforeAnswer();
    void disconnectDuringUnlock();
    void throwingAnswerIsHandedToThePolicy();
    void secondBeginIsBusy();
    void wrongPassphraseKeepsRequest();
    void wrongPassphraseWithZeroByte();
    void stakingUnlockRunsOutDuringThePrompt();
    void pooledLaneDoesNotBlockGate();
    void runningAnswerLeavesTheSerialLaneFree();
    void answerWithoutAWorkerFails();
    void staleIdRefused();
    void heldLeaseReleasedAtDetach();
    void detachDoesNotWaitForTheAnswer();
    void detachCancelsTheRunningAnswer();
    void undeliveredAnswerIsEndedAtDetach();
    void answerThrowsAfterDetach();
    void destroyedGateIsNotPostedTo();
    void detachDropsTheWallet();
    void releaseRunsAfterLastOp();
    void droppedReleaseIsMadeUp();
    void cancelDuringRunningAnswer();
    void cancelDuringFailingAnswer();
    void cancelAfterTheAnswerReturned();
    void promptLatchShared();
    void throwingOpReleasesBeforeFatal();
    void throwingReleaseIsSwallowed();
    void reauthorizeAsksAgain();
    void unlockPassphraseInSecureMemory();
    void walletCallsOffGuiThread();
};

#endif // BITCOIN_QT_QUICK_TEST_WALLETOPGATETESTS_H
