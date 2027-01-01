// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_NETWORKADAPTERTESTS_H
#define BITCOIN_QT_QUICK_TEST_NETWORKADAPTERTESTS_H

#include <QObject>
#include <QTest>

//! Network over the real peer and ban tables, built on fakes by
//! qml_test::ModelHarness. The traffic cases drive each tick themselves, and the
//! clock where a rate is checked, except in trafficSteadyClock. No case loads a
//! root or runs the application's event loop.
class QmlNetworkAdapterTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void peerRoles();
    void peerDetailFollowsLayout();
    void peerDetailTexts();
    void bansVisibleOnlyWhenNonEmpty();
    void unbanRefreshes();
    void autoRefreshCounted();
    void banForOneHour();
    void disconnectKeepsAnotherSelection();
    void trafficRates();
    void trafficLateReadNoSpike();
    void trafficClearDuringRead_data();
    void trafficClearDuringRead();
    void trafficStaleReadKeepsNewOne();
    void trafficSteadyClock();
    void trafficTotals();
    void suppressStopsSampler_data();
    void suppressStopsSampler();
    void detachEndsDeliveries();
    void networkUnattachedSafe();
};

#endif // BITCOIN_QT_QUICK_TEST_NETWORKADAPTERTESTS_H
