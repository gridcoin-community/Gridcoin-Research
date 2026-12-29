// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "debuginfotests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "settingsadaptertests.h"

#include <clientversion.h>
#include <interfaces/node.h>
#include <qt/guiipcinfo.h>
#include <qt/quick/debuginfo.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>

#include <QAbstractItemModel>
#include <QByteArray>
#include <QDateTime>
#include <QDesktopServices>
#include <QFile>
#include <QIODevice>
#include <QList>
#include <QSignalSpy>
#include <QString>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;

const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! A front end that was never constructed, over a harness: the adapters live,
//! and no root is loaded. Detached before the harness goes.
struct Bench {
    explicit Bench(bool attach = true)
    {
        if (attach) fe.attachModels(harness.bundle());
    }
    ~Bench()
    {
        fe.detachModels();
        QThreadPool::globalInstance()->waitForDone();
    }

    DebugInfo& info() { return fe.provider().debugInfo(); }

    //! Runs everything posted on the serial lane so far, and its deliveries.
    bool settle()
    {
        auto delivered = std::make_shared<bool>(false);
        return fe.callRunner().postSerial([] {}, [delivered] { *delivered = true; }) &&
               qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
    }

    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
};

//! The value of the role `name` in a row of a list.
QVariant Role(QAbstractItemModel* list, int row, const char* name)
{
    return list->data(list->index(row, 0), list->roleNames().key(QByteArray(name), -1));
}

//! Makes an empty file.
bool Touch(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly);
}

} // namespace

void QmlDebugInfoTests::cleanup()
{
    QVERIFY(qml_test::g_rethrown.empty());
    QVERIFY(qml_test::g_failed.empty());
}

void QmlDebugInfoTests::infoFacts()
{
    constexpr int64_t FIRST = 1700000000;
    constexpr int64_t SECOND = 1700090000;
    Bench b(false);
    QVERIFY(b.info().clientName().isEmpty());
    QVERIFY(b.info().qtVersion().isEmpty());
    QVERIFY(b.info().clientVersion().isEmpty());
    b.harness.node.setClientVersion("v9.8.7");
    b.harness.pushTip(100, FIRST);
    QSignalSpy facts(&b.info(), &DebugInfo::factsChanged);
    b.fe.attachModels(b.harness.bundle());
    QCOMPARE(facts.count(), 1);
    QCOMPARE(b.info().lastBlockTimeText(), QDateTime::fromSecsSinceEpoch(FIRST).toString());
    QSignalSpy block_time(&b.info(), &DebugInfo::lastBlockTimeTextChanged);
    b.harness.pushTip(101, SECOND);
    QCOMPARE(block_time.count(), 1);
    QCOMPARE(b.info().lastBlockTimeText(), QDateTime::fromSecsSinceEpoch(SECOND).toString());

    QCOMPARE(b.info().qtVersion(), QStringLiteral("Qt %1 (built against %2)")
                                       .arg(QString::fromLatin1(qVersion()), QStringLiteral(QT_VERSION_STR)));
    QCOMPARE(b.info().clientName(), b.harness.client.clientName());
    QVERIFY(b.info().openSslVersion().contains(QLatin1String("SSL")));
    QCOMPARE(b.info().boostVersion(), b.harness.client.formatBoostVersion());
    QCOMPARE(b.info().startupTime(), b.harness.client.formatClientStartupTime());

    QVERIFY(b.settle());
    QCOMPARE(b.info().clientVersion(), QStringLiteral("v9.8.7-%1").arg(CLIENT_VERSION_MINOR));
    QCOMPARE(facts.count(), 2);
}

void QmlDebugInfoTests::detachDropsTheRead()
{
    Bench b;
    QVERIFY(!b.info().clientName().isEmpty());
    // Only the adapter is detached here: the front end closes the runner too,
    // which alone would drop the read's result.
    b.info().detach();
    QSignalSpy facts(&b.info(), &DebugInfo::factsChanged);
    QSignalSpy messages(&b.fe.provider().shell(), &ShellAdapter::coreMessage);
    QVERIFY(b.settle());
    QVERIFY(b.harness.node.m_core_paths_thread.load() != std::thread::id());
    QVERIFY2(b.info().clientVersion().isEmpty(), "the read delivered its result after the detach");
    QCOMPARE(facts.count(), 0);
    // The path did not come either: the fake's names no file, and a message
    // would say so.
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(messages.count(), 0);
}

void QmlDebugInfoTests::scraperLogCapped()
{
    Bench b;
    for (int i = 0; i <= 10000; ++i) emit b.harness.client.updateScraperLog(QStringLiteral("line %1").arg(i));
    QAbstractItemModel* const log = b.info().scraperLog();
    QCOMPARE(log->rowCount(), 10000);
    QCOMPARE(Role(log, 0, "line").toString(), QStringLiteral("line 1"));
    QCOMPARE(Role(log, 9999, "line").toString(), QStringLiteral("line 10000"));
}

void QmlDebugInfoTests::debugLogFromCore()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString node_log = dir.filePath(QStringLiteral("node.log"));
    const QString core_log = dir.filePath(QStringLiteral("core.log"));
    QVERIFY(Touch(node_log));
    QVERIFY(Touch(core_log));

    Bench b(false);
    interfaces::CorePaths paths;
    paths.debug_log = node_log.toStdString();
    b.harness.node.setCorePaths(paths);
    QSignalSpy messages(&b.fe.provider().shell(), &ShellAdapter::coreMessage);
    UrlRecorder recorder;
    QDesktopServices::setUrlHandler(QStringLiteral("file"), &recorder, "open");
    qml_test::ScopeExit unset([] { QDesktopServices::unsetUrlHandler(QStringLiteral("file")); });

    // No path is known: there is no connection's report and no read yet.
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(recorder.m_opened.size(), qsizetype(0));
    QCOMPARE(messages.count(), 0);

    // The connection's report is enough before the models are attached.
    GuiIpcInfo info;
    info.active = true;
    info.core_paths.debug_log = core_log.toStdString();
    b.fe.setIpcConnectionInfo(info);
    QVERIFY(b.info().openDebugLog());
    QCOMPARE(recorder.m_opened, QList<QUrl>{QUrl::fromLocalFile(core_log)});
    recorder.m_opened.clear();

    // In one process the node tells its path.
    b.fe.setIpcConnectionInfo(GuiIpcInfo());
    b.fe.attachModels(b.harness.bundle());
    QVERIFY(b.settle());
    QVERIFY(b.info().openDebugLog());
    QCOMPARE(recorder.m_opened, QList<QUrl>{QUrl::fromLocalFile(node_log)});
    QVERIFY(b.harness.node.m_core_paths_thread.load() != std::thread::id());
    QVERIFY(b.harness.node.m_core_paths_thread.load() != std::this_thread::get_id());
    recorder.m_opened.clear();

    // With a connection its report goes before the node's answer.
    b.fe.setIpcConnectionInfo(info);
    QVERIFY(b.info().openDebugLog());
    QCOMPARE(recorder.m_opened, QList<QUrl>{QUrl::fromLocalFile(core_log)});
    recorder.m_opened.clear();
    QCOMPARE(messages.count(), 0);

    // The core runs under another account.
    info.core_other_account = true;
    b.fe.setIpcConnectionInfo(info);
    const bool opened = b.info().openDebugLog();
    QCOMPARE(recorder.m_opened.size(), qsizetype(0));
    QVERIFY(!opened);
    QCOMPARE(messages.count(), 1);
    QCOMPARE(messages.at(0).at(0).toString(), QStringLiteral("Core debug log"));
    QVERIFY(messages.at(0).at(1).toString().contains(core_log));
    QVERIFY(!messages.at(0).at(2).toBool());
}

void QmlDebugInfoTests::debugInfoUnattachedSafe()
{
    Bench b(false);
    QSignalSpy messages(&b.fe.provider().shell(), &ShellAdapter::coreMessage);
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(messages.count(), 0);
    b.harness.pushTip(100, 1700000000);
    b.fe.attachModels(b.harness.bundle());
    QVERIFY(b.settle());
    // The fake's path names no file. While it is known, a message says so.
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(messages.count(), 1);

    b.fe.detachModels();
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(messages.count(), 1);
    // The client model lives on for a while: its signals change nothing.
    const QString block_time = b.info().lastBlockTimeText();
    QSignalSpy block_time_changed(&b.info(), &DebugInfo::lastBlockTimeTextChanged);
    emit b.harness.client.updateScraperLog(QStringLiteral("late"));
    QCOMPARE(b.info().scraperLog()->rowCount(), 0);
    b.harness.pushTip(101, 1700090000);
    QCOMPARE(block_time_changed.count(), 0);
    QCOMPARE(b.info().lastBlockTimeText(), block_time);
}
