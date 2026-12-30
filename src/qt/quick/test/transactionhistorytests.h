// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_TRANSACTIONHISTORYTESTS_H
#define BITCOIN_QT_QUICK_TEST_TRANSACTIONHISTORYTESTS_H

#include <QObject>
#include <QTest>

//! TransactionHistory over the real DetailedTxModel, WalletModel and
//! WalletTxStore, through qml_test::StoreTxSource. Every case drains the wallet
//! model's events by hand: its periodic timer is stopped.
class QmlTransactionHistoryTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void historyRoles();
    void placeholderRows();
    void filterRoundTrip();
    void datePresets();
    void minAmountParses();
    void typeListMatchesWidgets();
    void viewChangesOffGuiThreadAndCoalesce();
    void sortKeepsCurrentRow();
    void insertDuringLookup();
    void lookupGivesUp();
    void lookupFindsNothing();
    void twoQuickSorts();
    void sortWithoutSelection();
    void filterGoesToTop();
    void focusTransaction();
    void viewportNeverReadsAll();
    void statusIconsAndText();
    void widgetsTextsUnchanged();
    void tipMovesConfirmations();
    void unitAndAddressOptionFollow();
    void showOrphans();
    void insertKeepsSelection();
    void detachDropsDeliveries();
    void lateDeliveryAfterReattach();
    void closedRunnerRefusesPosts();
    void foreignResetStartsAtTop();
    void dateFilterEdges();
    void repeatedValueChangesNothing();
    void currentRowChoices();
    void removeKeepsSelection();
    void sortKeepsThePart();
    void choiceDuringLookup();
    void filterDuringLookup();
    void focusGoesBeforeSort();
    void filterAndSortTogether();
    void rowsArriveWhileEditsWait();
    void reattachForgetsTheFilters();
    void reattachFollowsOptionsOnce();
    void sortKeepsTheRowScrolledAway();
    void choiceDuringASortIsKept();
    void dateChosenAgainIsReadAgain();
};

#endif // BITCOIN_QT_QUICK_TEST_TRANSACTIONHISTORYTESTS_H
