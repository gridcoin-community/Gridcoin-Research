// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_NOTIFIERTESTS_H
#define BITCOIN_QT_QUICK_TEST_NOTIFIERTESTS_H

#include <QObject>
#include <QTest>

class QmlNotifierTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void oneRouteEach_data();
    void oneRouteEach();
    void coreMessageRoutes();
    void unansweredClickKeepsItsWindow();
    void oneNoticePerTransaction();
    void noticeTexts();
    void onlyTheTitleWhileMasked();
    void silentWhenAsked();
    void silentAfterDetach();
    void appNapFollowsStatus();
    void rootShowsNotices();
    void updateNotice();
    void updateNoticeBelowCoreMessage();
};

#endif // BITCOIN_QT_QUICK_TEST_NOTIFIERTESTS_H
