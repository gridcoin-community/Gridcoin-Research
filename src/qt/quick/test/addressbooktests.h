// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_ADDRESSBOOKTESTS_H
#define BITCOIN_QT_QUICK_TEST_ADDRESSBOOKTESTS_H

#include <QObject>
#include <QSettings>
#include <QString>
#include <QTemporaryDir>

#include <memory>
#include <string>

//! AddressBook and its lists over a scripted wallet: what each request asks the
//! wallet, in which order and on which thread, how it ends, and what happens to
//! a change that is still queued at quit. It runs no event loop.
class QmlAddressBookTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void listsSplitByType();
    void pickerReceivingIsItsOwn();
    void entryOfAnAddress();
    void searchLabelAndAddress();
    void sortOrders();
    void listsFollowTheWallet();
    void newAddressNoPrompt();
    void emptyLabelIsBooked();
    void emptyPoolPromptsOnce();
    void stakingOnlyPrompts();
    void cancelledPrompt();
    void failedDrawUnlocked();
    void busyGate();
    void labelEditPersists();
    void sameLabelNoCall();
    void editSendingAddress();
    void editRefusals();
    void newSendingRefusals();
    void addExisting();
    void deleteSendingOnly();
    void unbookedOffTheGuiThread();
    void threadsOfTheCalls();
    void textsAreWidgets();
    void deadBeforeAndAfter();
    void secondDrawFails();
    void abandonBeforeThePrompt();
    void queuedChangesAreMade();

private:
    // Suite-wide QSettings redirect (see initTestCase) and what it replaced.
    std::unique_ptr<QTemporaryDir> m_settings_root;
    QString m_prev_organization;
    QString m_prev_application;
    QSettings::Format m_prev_format{QSettings::NativeFormat};

    // Per-function datadir (see init) and the -datadir it replaced.
    std::unique_ptr<QTemporaryDir> m_data_dir;
    bool m_prev_datadir_set{false};
    std::string m_prev_datadir;
};

#endif // BITCOIN_QT_QUICK_TEST_ADDRESSBOOKTESTS_H
