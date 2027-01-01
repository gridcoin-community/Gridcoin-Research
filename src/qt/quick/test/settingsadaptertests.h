// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SETTINGSADAPTERTESTS_H
#define BITCOIN_QT_QUICK_TEST_SETTINGSADAPTERTESTS_H

#include <QList>
#include <QObject>
#include <QUrl>
#include <QTest>

//! A QDesktopServices URL handler that records what it is given.
class UrlRecorder : public QObject
{
    Q_OBJECT

public:
    QList<QUrl> m_opened;

public Q_SLOTS:
    void open(const QUrl& url) { m_opened << url; }
};

//! Settings and its sidestake list over the real OptionsModel and
//! SideStakeTableModel, built on fakes by qml_test::ModelHarness. No case
//! loads a root or runs the application's event loop.
class QmlSettingsAdapterTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void discardCallsNothing();
    void applySubmitsOnlyTouchedInOrder();
    void efficiencyWholeNumberInRange();
    void hiddenSplitFieldsNotSubmitted();
    void proxyFieldsIgnoredWhileUnticked();
    void proxyPortInRange();
    void keptProxyShownOff();
    void minSplitAtLeastFloor();
    void hoursSetting();
    void limitSetting();
    void limitScanOffTheGuiThread();
    void failedRowDoesNotStopApply();
    void savedValueSetBackAtOnce();
    void lateRefusalTextIsTrue();
    void overHundredSidestakeRefused();
    void addRefusalTexts();
    void sideStakePassphraseRefusal();
    void lockedWalletAsksBeforeSaving();
    void unlockedWalletSavesElevated();
    void savePrompt();
    void throwingWriteEndsCapability();
    void throwingCallWithoutPromptReported();
    void leaveLetsRequestEnd();
    void unrelatedSaveAsksNothing();
    void editFollowsMovedRow();
    void mandatoryRowNotEditable();
    void failedRemoveShowsNoStaleStatus();
    void rwSettingsUpdateRefreshesUntouched();
    void seedReadsCoalesce();
    void otherWriterUnitFollowed();
    void windowOptionsPushedOnApply();
    void sideStakesRefreshOnAttach();
    void sideStakesForwardsLayoutChange();
    void languageListFromResource();
    void reserveAppliedInSatoshis();
    void availabilityFlags();
    void configFileFromCore();
    void cleanupTestCase();
};

#endif // BITCOIN_QT_QUICK_TEST_SETTINGSADAPTERTESTS_H
