// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_COINCONTROLTESTS_H
#define BITCOIN_QT_QUICK_TEST_COINCONTROLTESTS_H

#include <QObject>

//! CoinControl, the coin control adapter, over the models a front end attaches
//! and a scripted wallet: the section's option, the custom change address and
//! its lookup, and Reset.
//! It runs no event loop.
class QmlCoinControlTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void sectionFollowsTheOption();
    void badChangeAddress();
    void changeAddressLabels();
    void newerAddressWins();
    void newAddressDropsTheOldLabel();
    void importDuringTheLookup();
    void spacesAroundTheAddress();
    void untickedBoxDropsTheAddress();
    void lookupRunsOffTheGuiThread();
    void resetClearsEverything();
    void detachDropsTheLookup();
};

#endif // BITCOIN_QT_QUICK_TEST_COINCONTROLTESTS_H
