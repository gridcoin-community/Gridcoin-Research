// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_MRCTABTESTS_H
#define BITCOIN_QT_TEST_MRCTABTESTS_H

#include <QObject>
#include <QTest>

class MrcTabTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void feeSplitWorkedExamples();
    void feeSplitInvertsFloorFourFifths();
    void historySingleClaimDerivesStakerShare();
    void historyMultiClaimOmitsStakerShare();
    void historyGroupsRequestsAndOrdersNewestFirst();
};

#endif // BITCOIN_QT_TEST_MRCTABTESTS_H
