// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SIGNVERIFYQMLTESTS_H
#define BITCOIN_QT_QUICK_TEST_SIGNVERIFYQMLTESTS_H

#include <QObject>

//! The sign and verify dialog in the real root, and the ways to it: the tray,
//! the File menu, and the receive and favourites pages. It runs no event loop.
class QmlSignVerifyTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();

    void dialogBinds();
    void promptKeepsTheKeyboard();
    void resultBelongsToTheText();
    void blamedFieldIsMarked();
    void eachAnswerBlamesItsField();
    void untrustedTextIsPlain();
    void pagesOpenTheRightTab();
    void movedRowKeepsItsAddress();
    void openWithoutAddressKeepsTheFields();
    void pickerKeepsTheKeyboard();
    void trayAndFileEntries();
    void windowAboveKeepsTheKeyboard();
    void backupStaysAboveTheDialog();
    void pageChangeKeepsTheDialog();
    void pickerLists();
    void labelsAreTheWidgetsOnes();
    void detachDropsTheRequest();
    void nothingElseWhileACallRuns();
    void tabsDoNotMix();
    void windowBehindIsOutOfReach();
    void tipsAreShown();
    void iconsBelongToTheirButtons();
};

#endif // BITCOIN_QT_QUICK_TEST_SIGNVERIFYQMLTESTS_H
