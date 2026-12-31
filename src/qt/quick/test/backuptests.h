// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_BACKUPTESTS_H
#define BITCOIN_QT_QUICK_TEST_BACKUPTESTS_H

#include <QObject>

//! Tests of the wallet's backup in the QML module: the WalletBackup singleton
//! over a scripted wallet and node, and the backup's windows over it.
class QmlBackupTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! After every test: no modal worker is left, and no exception waits in
    //! the runner's policy or in Qt's event delivery.
    void cleanup();

    void backupItemsAndDestinations_data();
    void backupItemsAndDestinations();
    void namesComeFromTheCore_data();
    void namesComeFromTheCore();
    void backupAsksOnce_data();
    void backupAsksOnce();
    void refusedPathStaysOnForm_data();
    void refusedPathStaysOnForm();
    void existingFileIsNeverReplaced();
    void cancelWritesNothing();
    void heldBeginLeavesTheRest();
    void cancelDuringCopy_data();
    void cancelDuringCopy();
    void suggestedPaths();
    void folderOnlyFillsBothPaths();
    void connectionLostMidCopy_data();
    void connectionLostMidCopy();
    void beginFails_data();
    void beginFails();
    void oddThrowNamesTheSavedFile_data();
    void oddThrowNamesTheSavedFile();
    void folderGoneAfterSave();
    void destinationFull();
    void coreTextIsPlain();
    void quitAtEveryStage_data();
    void quitAtEveryStage();
    void nothingOpensAfterQuit();
    void lateAnswerAfterQuit_data();
    void lateAnswerAfterQuit();
    void closeAfterQuit_data();
    void closeAfterQuit();
    void bothMenusStart();
    void noWorker();
    void busyRefusedAndStale();
    void corePathsFail();
    void detachedWhileDeliveriesWait();
    void frontEndWiresTheBackup();
    void formShowsItsControls_data();
    void formShowsItsControls();
    void enterSaves_data();
    void enterSaves();
    void secondStartKeepsTheForm();
    void longProblemFitsTheForm();
    void backupWindowDrivesTheBackup();
    void progressIsShown();
    void folderDialogReplacesTheForm();
    void offerNeedsAFolder_data();
    void offerNeedsAFolder();
    void folderDialogBlocksTheForm();
    void backupLabelsReuseWidgetsContexts();
    void formWorksWithoutFolderDialog();
    void dialogOfTheFormIsActivated();
    void backupStaysAboveTheMainWindow_data();
    void backupStaysAboveTheMainWindow();
};

#endif // BITCOIN_QT_QUICK_TEST_BACKUPTESTS_H
