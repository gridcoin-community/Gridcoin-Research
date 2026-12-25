// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SYNCOVERLAYTESTS_H
#define BITCOIN_QT_QUICK_TEST_SYNCOVERLAYTESTS_H

#include <QObject>
#include <QTest>

//! SyncOverlay.qml over the pages of the main window, through the real root and
//! QmlFrontEnd over a qml_test::ModelHarness.
class QmlSyncOverlayTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void shownUntilInSync();
    void hideLastsUntilSync();
    void textFollowsProgress();
    void coversOnlyThePage();
    void keyboardStaysOffThePage();
    void settingsStayUsable();
    void promptsStayAboveIt();
};

#endif // BITCOIN_QT_QUICK_TEST_SYNCOVERLAYTESTS_H
