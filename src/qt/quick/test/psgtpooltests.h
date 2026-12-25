// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_PSGTPOOLTESTS_H
#define BITCOIN_QT_QUICK_TEST_PSGTPOOLTESTS_H

#include <QObject>

//! PsgtPool, the PSGT pool's adapter, over a scripted PSGT context: the rows and
//! their texts, the finished entries, the signature notice and its damp, the
//! reads and their thread, and the notice in the carried root. The row rules it
//! shares with the Widgets table are run through that table too.
class QmlPsgtPoolTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void historyRules();
    void rowTexts();
    void poolStatus();
    void removalDuringRead();
    void removalOfAnUnreadRevision();
    void noticePerSpend();
    void noticeOnlyWhenWanted();
    void oneReadAtATime();
    void newBlockReadsAgain();
    void detachWithCallRunning();
    void noticeInTheRoot();
};

#endif // BITCOIN_QT_QUICK_TEST_PSGTPOOLTESTS_H
