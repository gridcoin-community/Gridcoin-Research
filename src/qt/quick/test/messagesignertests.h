// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_MESSAGESIGNERTESTS_H
#define BITCOIN_QT_QUICK_TEST_MESSAGESIGNERTESTS_H

#include <QObject>

//! MessageSigner over a scripted wallet: the checks before a call, the
//! passphrase and its end, the lane of each call, the texts, and the detach.
//! It runs no event loop.
class QmlMessageSignerTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();

    void signAsksOnce();
    void signLeavesTheWalletAsItWas();
    void bothCallsOffTheGuiThread();
    void signStatusTexts();
    void badAddressAsksNothing();
    void addressIsCleaned();
    void verifyNeedsNoUnlock();
    void verifyStatusTexts();
    void messageBytesAreTheWidgetsOnes();
    void tooLong();
    void busyAndCancel();
    void detachAndLostConnection();
    void engineDoesNotOwnTheSigner();
    void refusedCallsLeaveNoAnswer();
    void busyIsSignalledAtEachEnd();
};

#endif // BITCOIN_QT_QUICK_TEST_MESSAGESIGNERTESTS_H
