// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_RESETTESTS_H
#define BITCOIN_QT_QUICK_TEST_RESETTESTS_H

#include <QObject>
#include <QTest>

class QmlResetTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();
    void yesQuitsAndResetsOnce();
    void onlyYesResets_data();
    void onlyYesResets();
    void resetFlagOnlyWithAQuit();
    void refusedDuringAnOperation_data();
    void refusedDuringAnOperation();
    void requestFollowsTheQuit();
    void nothingAskedBeforeShown();
    void splitBuildRefuses();
    void backupRefuses_data();
    void backupRefuses();
    void missingFileMeansNo();
    void quitClosesTheQuestion_data();
    void quitClosesTheQuestion();
    void emptyResetCallbackRefused();
    void setterSetsTheFlag();
    void questionTexts();
};

#endif // BITCOIN_QT_QUICK_TEST_RESETTESTS_H
