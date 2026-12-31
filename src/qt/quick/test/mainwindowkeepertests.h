// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_MAINWINDOWKEEPERTESTS_H
#define BITCOIN_QT_QUICK_TEST_MAINWINDOWKEEPERTESTS_H

#include <QObject>
#include <QTest>

class QmlMainWindowKeeperTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void maximizedRectangleNotKept();
    void badGeometryIgnored();
    void noGeometryWithoutAttach();
    void followsOneWindow();
    void minimumSizeWins();
    void movesAndResizesAreFollowed();
    void hideEndsTheWait();
    void offScreenRectangleBelowMaximized();
    void maximizedWithoutRectangle();
    void toggleHidesOnlyAWindowOnTop();
    void defaultProbeSeesACoveringWindow();
};

#endif // BITCOIN_QT_QUICK_TEST_MAINWINDOWKEEPERTESTS_H
