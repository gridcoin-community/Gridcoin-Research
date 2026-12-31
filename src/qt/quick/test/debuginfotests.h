// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_DEBUGINFOTESTS_H
#define BITCOIN_QT_QUICK_TEST_DEBUGINFOTESTS_H

#include <QObject>
#include <QTest>

//! DebugInfo over the real ClientModel, built on fakes by
//! qml_test::ModelHarness. No case loads a root or runs the application's
//! event loop, and none opens a file: a recorder takes the file URLs.
class QmlDebugInfoTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void cleanup();
    void infoFacts();
    void detachDropsTheRead();
    void scraperLogCapped();
    void debugLogFromCore();
    void debugInfoUnattachedSafe();
};

#endif // BITCOIN_QT_QUICK_TEST_DEBUGINFOTESTS_H
