// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_PUMPTESTS_H
#define BITCOIN_QT_QUICK_TEST_PUMPTESTS_H

#include <QObject>
#include <QTest>

//! PumpUntil, the wait of this program's tests.
class QmlPumpTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void answerQueuedInAStallIsSeen();
    void waitThatNeverHoldsEnds();
    void slowTurnsEnd();
};

#endif // BITCOIN_QT_QUICK_TEST_PUMPTESTS_H
