// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_POLLTABTESTS_H
#define BITCOIN_QT_TEST_POLLTABTESTS_H

#include <QObject>
#include <QTest>

//! A poll tab refreshes on its own while the table's context menu is open. The
//! menu's actions act on the poll the menu was opened on.
class PollTabTests : public QObject
{
    Q_OBJECT

private slots:
    void showResultsAfterARefreshShowsThePollClicked();
    void voteAfterARefreshShowsThePollClicked();
};

#endif // BITCOIN_QT_TEST_POLLTABTESTS_H
