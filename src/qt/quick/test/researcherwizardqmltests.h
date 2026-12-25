// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_RESEARCHERWIZARDQMLTESTS_H
#define BITCOIN_QT_QUICK_TEST_RESEARCHERWIZARDQMLTESTS_H

#include <QObject>
#include <QTest>

//! The researcher wizard's window bound to ResearcherSetup, opened by the real
//! root over a qml_test::ModelHarness. None runs the application's event loop.
class QmlResearcherWizardTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void eachPageShowsItsView();
    void clicksDriveTheWizard();
    void picturesChooseTheMode();
    void helpPageComparesTheModes();
    void detachedFrontEndEndsTheSetup();
    void escapeClosesTheWindow();
    void openWalletShowsTheMainWindow();
    void openRequestDuringTheFadeOut();
};

#endif // BITCOIN_QT_QUICK_TEST_RESEARCHERWIZARDQMLTESTS_H
