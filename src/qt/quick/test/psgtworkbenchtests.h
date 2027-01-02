// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_PSGTWORKBENCHTESTS_H
#define BITCOIN_QT_QUICK_TEST_PSGTWORKBENCHTESTS_H

#include <QObject>
#include <QSettings>
#include <QString>
#include <QTemporaryDir>

#include <memory>
#include <string>

//! PsgtWorkbench, the Multisign page's adapter, over a scripted PSGT context
//! and wallet: the report, the actions with their outcomes and texts, the
//! thread of every call, and the page and its navigation in the carried root.
//! Also the Widgets dialog, whose text functions the adapter shares.
class QmlPsgtWorkbenchTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void describeUnchanged();
    void describeAbove2p53();
    void dialogUsesTheSameTexts();
    void inputErrors();
    void foreignCharactersRefused();
    void inspectIsReadOnly();
    void editDropsReport();
    void signAsksFirst();
    void signBusyAndCancelled();
    void signOutcomes();
    void callsOffGuiThread();
    void callsTakeTheDecodedPsgt();
    void outcomeBeforeTheSignal();
    void combine();
    void submitOrder();
    void finalize();
    void copyAndClear();
    void loadRefusals();
    void loadRefusedWhileBusy();
    void detachWithCallRunning();
    void detachBeforeTheSigning();
    void refusedAtQuit();
    void pageNavigation();
    void lastTabStaysMarked();
    void textsSurvivePage();
    void plainText();
    void pageButtons();
    void pageWhileBusy();
    void pageLabels();
    void statusLineColor();
    void pageSignsALockedWallet();
    void resultAfterPageLeft();
    void labelsKeepTheirHeight();
    void lowWindowScrolls();
    void unreadablePsgtChangesNothing();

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

#endif // BITCOIN_QT_QUICK_TEST_PSGTWORKBENCHTESTS_H
