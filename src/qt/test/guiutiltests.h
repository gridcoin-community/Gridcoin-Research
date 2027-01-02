// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_GUIUTILTESTS_H
#define BITCOIN_QT_TEST_GUIUTILTESTS_H

#include <QObject>
#include <QTest>

class GUIUtilTests : public QObject
{
    Q_OBJECT

private slots:
    void extractFirstSuffixFromFilter_data();
    void extractFirstSuffixFromFilter();
    void secureStringFromQStringMatchesToStdString_data();
    void secureStringFromQStringMatchesToStdString();
    void secureStringFromQStringUsesSecureBuffer();
    void persistedLaunchModeRoundTrips();
    void coreFileOpenDecision();
    void webLinkHtml_data();
    void webLinkHtml();
    void linkRule_data();
    void linkRule();
    void pollTitleLabelsShowPlainText();
};

#endif // BITCOIN_QT_TEST_GUIUTILTESTS_H
