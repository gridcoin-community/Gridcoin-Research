// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SHELLMENUTESTS_H
#define BITCOIN_QT_QUICK_TEST_SHELLMENUTESTS_H

#include <QObject>
#include <QTest>

//! The shell's actions and what shows them, from the carried root over a
//! qml_test::ModelHarness. None runs the application's event loop.
class QmlShellMenuTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void linksOpenTheirPages();
    void nativeBarHasEveryEntry();
    void nativeBarWaitsForAPrompt();
    void menuButtonOpensTheMenu();
    void everyEntryHasItsEffect();
    void entriesFollowTheWallet();
    void resetEntryInASplitBuild();
    void resetEntryWaitsForWhatIsOpen();
    void oneDebugWindow();
    void altDigitsOpenPages();
    void altTwoAsksWhenOutOfSync();
    void exitAsksOnce();
    void noShortcutUnderAModalWindow();
    void trayClickTogglesTheWindow();
    void trayEntriesShowTheWindowFirst();
    void trayEntryUnderAPrompt();
    void trayEntryUnderAModalWindow();
    void testnetHasItsIcon();
};

#endif // BITCOIN_QT_QUICK_TEST_SHELLMENUTESTS_H
