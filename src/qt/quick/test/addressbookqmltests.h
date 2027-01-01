// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_ADDRESSBOOKQMLTESTS_H
#define BITCOIN_QT_QUICK_TEST_ADDRESSBOOKQMLTESTS_H

#include <QObject>
#include <QSettings>
#include <QString>
#include <QTemporaryDir>

#include <memory>
#include <string>

//! The receive and favourites pages, the address dialog, the row's menu and the
//! address picker with the send page, bound to AddressBook over a scripted
//! wallet. It runs no event loop.
class QmlAddressBookQmlTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void receivePageShowsTheBook();
    void favouritesPageShowsTheBook();
    void dialogWaitsForTheAnswer();
    void dialogUnbooked();
    void cancelledPromptKeepsTheDialog();
    void favouritesActions();
    void contextMenu();
    void headerSorts();
    void newRowSelected();
    void relabelledRowStaysSelected_data();
    void relabelledRowStaysSelected();
    void headerKeepsTheSelection_data();
    void headerKeepsTheSelection();
    void lateAnswerIgnored();
    void failureAfterThePageWent();
    void pageReopensUnfiltered();
    void firstEntryIsSelected();
    void deleteAsksFirst();
    void pickerFillsTheRow();
    void pickerSearchIsItsOwn();
    void pickerSorts();
    void pickerKeysAfterAChange();
    void pickerOpensAtTheTop();
    void pickAfterAPaymentLink_data();
    void pickAfterAPaymentLink();
    void savedLabelFollowsThePick();
    void pickerWhileSending();
    void pickerShowsTheListItIsGiven();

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

#endif // BITCOIN_QT_QUICK_TEST_ADDRESSBOOKQMLTESTS_H
