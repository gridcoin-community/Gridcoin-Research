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
#include <qt/guiutil.h>
#include <qt/quick/debuginfo.h>
#include <qt/quick/diagnosticsadapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <util.h>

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
#include <utility>
#include <vector>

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
    Diagnostics& diagnostics() { return fe.provider().diagnostics(); }

    //! Runs everything posted on the serial lane so far, and its deliveries.
    bool settle()
    {
        auto delivered = std::make_shared<bool>(false);
        return fe.callRunner().postSerial([] {}, [delivered] { *delivered = true; }) &&
               qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
    }

    //! Runs the diagnostics with `results` to the end.
    bool diagnose(std::vector<interfaces::DiagnosticResult> results)
    {
        harness.node.setDiagnostics(std::move(results));
        return diagnostics().run() != 0 && qml_test::PumpUntil([this] { return !diagnostics().running(); }, qml_test::WAIT_BOUND);
    }

    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
};

//! A front end whose detach of the client model a test calls alone.
class ClientDetachFrontEnd : public qml_test::CountingQuitFrontEnd
{
public:
    using qml_test::CountingQuitFrontEnd::CountingQuitFrontEnd;
    using QmlFrontEnd::detachClient;
};

//! The value of the role `name` in a row of a list.
QVariant Role(QAbstractItemModel* list, int row, const char* name)
{
    return list->data(list->index(row, 0), list->roleNames().key(QByteArray(name), -1));
}

//! One result for each of the first `count` tests, all with `status`.
std::vector<interfaces::DiagnosticResult> Results(int count, interfaces::DiagnosticStatus status)
{
    std::vector<interfaces::DiagnosticResult> results;
    for (int id = 0; id < count; ++id) results.push_back({id, static_cast<int>(status), {}, {}});
    return results;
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

void QmlDebugInfoTests::commandLineHelp()
{
    gArgs.AddArg("-debuginfotestoption=<n>", "An option of this test", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    const GUIUtil::HelpMessageBox widgets;
    // Either text can be the first one read.
    {
        Bench header_first(false);
        QCOMPARE(header_first.info().commandLineHelpHeader(), widgets.text());
    }
    Bench b(false);
    QCOMPARE(b.info().commandLineHelpOptions(), QString::fromStdString(gArgs.GetHelpMessage()));
    QCOMPARE(b.info().commandLineHelpHeader(), widgets.text());
    QVERIFY2(b.info().commandLineHelpHeader().contains(QLatin1String("gridcoinresearch [")),
             qPrintable(b.info().commandLineHelpHeader()));
    QVERIFY(b.info().commandLineHelpOptions().contains(QLatin1String("-debuginfotestoption=<n>")));
    // The texts are built once.
    const QString options = b.info().commandLineHelpOptions();
    gArgs.AddArg("-debuginfotestlater=<n>", "An option added after the first read", ArgsManager::ALLOW_ANY, OptionsCategory::OPTIONS);
    QCOMPARE(b.info().commandLineHelpOptions(), options);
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

void QmlDebugInfoTests::diagnosticsOffGuiThread()
{
    qml_test::Latch latch;
    Bench b;
    // Declared after the bench: on a failed check the call is let go before
    // the bench joins it.
    qml_test::ScopeExit release([&latch] { latch.open = true; });
    b.harness.node.setDiagnostics(Results(12, interfaces::DiagnosticStatus::PASS));
    b.harness.node.m_diagnostics_latch = &latch;
    QSignalSpy running(&b.diagnostics(), &Diagnostics::runningChanged);

    const quint64 first = b.diagnostics().run();
    QVERIFY(first != 0);
    QVERIFY(b.diagnostics().running());
    QCOMPARE(b.diagnostics().overallStatus(), Diagnostics::Testing);
    QCOMPARE(Role(b.diagnostics().rows(), 11, "status").toInt(), int(Diagnostics::Testing));
    QCOMPARE(running.count(), 1);
    QCOMPARE(b.diagnostics().run(), quint64(0));
    QCOMPARE(running.count(), 1);
    QVERIFY(qml_test::PumpUntil([&] { return b.harness.node.m_diagnostics_calls == 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(b.harness.node.m_diagnostics_thread.load() != std::this_thread::get_id(),
             "the diagnostics ran on the GUI thread");
    // They can take long: the calls of the serial lane do not wait for them.
    QVERIFY2(b.settle(), "the diagnostics hold up the serial lane");
    QVERIFY(b.diagnostics().running());

    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return !b.diagnostics().running(); }, qml_test::WAIT_BOUND));
    QCOMPARE(b.diagnostics().overallStatus(), Diagnostics::Passed);
    // A call of the refused run could still be in the pool.
    QThreadPool::globalInstance()->waitForDone();
    qml_test::PumpFor(50ms);
    QCOMPARE(b.harness.node.m_diagnostics_calls.load(), 1);
    QCOMPARE(running.count(), 2);
    const quint64 next = b.diagnostics().run();
    QVERIFY(next != 0);
    QVERIFY(next != first);
    QVERIFY(qml_test::PumpUntil([&] { return !b.diagnostics().running(); }, qml_test::WAIT_BOUND));
}

void QmlDebugInfoTests::diagnosticsVerdict()
{
    using interfaces::DiagnosticStatus;
    Bench b;
    Diagnostics& diagnostics = b.diagnostics();
    QCOMPARE(diagnostics.rows()->rowCount(), 12);
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Unknown);

    auto results = Results(12, DiagnosticStatus::PASS);
    results[0].status = static_cast<int>(DiagnosticStatus::WARNING);
    results[0].result_string = "Warning: 2 connections";
    results[0].tip_string = "the tip";
    // Tests this version does not know, before those it knows and after them.
    for (const int id : {12, -1}) {
        results.insert(results.begin(),
                       interfaces::DiagnosticResult{id, static_cast<int>(DiagnosticStatus::FAIL), {}, {}});
    }
    results.push_back({99, static_cast<int>(DiagnosticStatus::FAIL), {}, {}});
    QVERIFY(b.diagnose(results));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Warning);
    QVERIFY(diagnostics.overallTip().startsWith(QLatin1String("One or more tests have generated a warning status.")));
    QCOMPARE(Role(diagnostics.rows(), 0, "testId").toInt(), 0);
    QCOMPARE(Role(diagnostics.rows(), 0, "status").toInt(), int(Diagnostics::Warning));
    QCOMPARE(Role(diagnostics.rows(), 0, "resultText").toString(), QStringLiteral("Warning: 2 connections"));
    QCOMPARE(Role(diagnostics.rows(), 0, "tipText").toString(), QStringLiteral("the tip"));
    QCOMPARE(Role(diagnostics.rows(), 1, "resultText").toString(), QStringLiteral("Passed"));

    results = Results(12, DiagnosticStatus::PASS);
    results[5].status = static_cast<int>(DiagnosticStatus::FAIL);
    QVERIFY(b.diagnose(results));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Failed);
    QVERIFY(diagnostics.overallTip().startsWith(QLatin1String("One or more tests have failed.")));

    QVERIFY(b.diagnose(Results(12, DiagnosticStatus::NONE)));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::NA);
    QVERIFY(diagnostics.overallTip().isEmpty());

    // A test without a result: the whole stays open, and the next run may start.
    QVERIFY(b.diagnose(Results(11, DiagnosticStatus::PASS)));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Testing);
    QVERIFY(!diagnostics.running());
    QVERIFY(b.diagnose(Results(12, DiagnosticStatus::PASS)));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Passed);
}

void QmlDebugInfoTests::diagnosticsWords()
{
    using interfaces::DiagnosticStatus;
    Bench b;
    Diagnostics& diagnostics = b.diagnostics();
    QAbstractItemModel* const rows = diagnostics.rows();
    // Before the first run there is nothing to read.
    QVERIFY(diagnostics.overallText().isEmpty());
    QVERIFY(diagnostics.overallTip().isEmpty());
    for (int row = 0; row < 12; ++row) {
        QCOMPARE(Role(rows, row, "testId").toInt(), row);
        QCOMPARE(Role(rows, row, "status").toInt(), int(Diagnostics::Unknown));
        QVERIFY(Role(rows, row, "resultText").toString().isEmpty());
    }

    const struct {
        int node_status;
        Diagnostics::Status status;
        const char* word;
        const char* tip;
    } cases[] = {
        {static_cast<int>(DiagnosticStatus::PASS), Diagnostics::Passed, "Passed",
         "All tests passed. Your wallet operation is normal."},
        {static_cast<int>(DiagnosticStatus::WARNING), Diagnostics::Warning, "Warning",
         "One or more tests have generated a warning status. Wallet operation may be degraded. Please see "
         "the individual test tooltips for details and recommended action(s)."},
        {static_cast<int>(DiagnosticStatus::FAIL), Diagnostics::Failed, "Failed",
         "One or more tests have failed. Proper wallet operation may be significantly degraded or impossible. "
         "Please see the individual test tooltips for details and recommended action(s)."},
        {static_cast<int>(DiagnosticStatus::NONE), Diagnostics::NA, "N/A", ""},
        // A status this version does not know.
        {17, Diagnostics::NA, "N/A", ""},
    };
    for (const auto& expected : cases) {
        auto results = Results(12, DiagnosticStatus::PASS);
        for (interfaces::DiagnosticResult& result : results) result.status = expected.node_status;
        QVERIFY2(b.diagnose(results), expected.word);
        QCOMPARE(diagnostics.overallStatus(), expected.status);
        QCOMPARE(diagnostics.overallText(), QString::fromLatin1(expected.word));
        QCOMPARE(diagnostics.overallTip(), QString::fromLatin1(expected.tip));
        for (int row = 0; row < 12; ++row) {
            QCOMPARE(Role(rows, row, "status").toInt(), int(expected.status));
            QCOMPARE(Role(rows, row, "resultText").toString(), QString::fromLatin1(expected.word));
            QVERIFY(Role(rows, row, "tipText").toString().isEmpty());
        }
    }
}

void QmlDebugInfoTests::diagnosticsRunStartsClean()
{
    qml_test::Latch latch;
    Bench b;
    qml_test::ScopeExit release([&latch] { latch.open = true; });
    Diagnostics& diagnostics = b.diagnostics();
    auto results = Results(12, interfaces::DiagnosticStatus::FAIL);
    for (interfaces::DiagnosticResult& result : results) {
        result.result_string = "an old result";
        result.tip_string = "an old tip";
    }
    QVERIFY(b.diagnose(results));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Failed);

    // The next run shows nothing of the last one while it is going.
    b.harness.node.m_diagnostics_latch = &latch;
    QVERIFY(diagnostics.run() != 0);
    QCOMPARE(diagnostics.overallText(), QStringLiteral("Testing..."));
    QVERIFY(diagnostics.overallTip().isEmpty());
    for (int row = 0; row < 12; ++row) {
        QCOMPARE(Role(diagnostics.rows(), row, "status").toInt(), int(Diagnostics::Testing));
        QCOMPARE(Role(diagnostics.rows(), row, "resultText").toString(), QStringLiteral("Testing..."));
        QVERIFY(Role(diagnostics.rows(), row, "tipText").toString().isEmpty());
    }
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return !diagnostics.running(); }, qml_test::WAIT_BOUND));
    QCOMPARE(Role(diagnostics.rows(), 11, "tipText").toString(), QStringLiteral("an old tip"));
}

void QmlDebugInfoTests::diagnosticsCutOffByDetach()
{
    qml_test::Latch latch;
    Bench b;
    qml_test::ScopeExit release([&latch] { latch.open = true; });
    Diagnostics& diagnostics = b.diagnostics();
    // Only the adapter is detached here: the front end closes the runner too,
    // which alone would refuse the run and drop the results.
    diagnostics.detach();
    QCOMPARE(diagnostics.run(), quint64(0));
    QVERIFY(!diagnostics.running());
    diagnostics.attach(b.harness.client, b.fe.callRunner());

    b.harness.node.setDiagnostics(Results(12, interfaces::DiagnosticStatus::PASS));
    b.harness.node.m_diagnostics_latch = &latch;
    QVERIFY(diagnostics.run() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return b.harness.node.m_diagnostics_calls == 1; }, qml_test::WAIT_BOUND));
    QSignalSpy running(&diagnostics, &Diagnostics::runningChanged);
    QSignalSpy overall(&diagnostics, &Diagnostics::overallChanged);
    QSignalSpy rows(diagnostics.rows(), &QAbstractItemModel::dataChanged);
    diagnostics.detach();
    latch.open = true;
    QThreadPool::globalInstance()->waitForDone();
    qml_test::PumpFor(50ms);
    QVERIFY2(diagnostics.overallStatus() == Diagnostics::Testing, "a run delivered its results after the detach");
    QCOMPARE(Role(diagnostics.rows(), 11, "status").toInt(), int(Diagnostics::Testing));
    QCOMPARE(running.count(), 0);
    QCOMPARE(overall.count(), 0);
    QCOMPARE(rows.count(), 0);

    // A new attach clears what the lost run left, and a new run can start.
    diagnostics.attach(b.harness.client, b.fe.callRunner());
    QVERIFY(!diagnostics.running());
    QCOMPARE(running.count(), 1);
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Unknown);
    QCOMPARE(Role(diagnostics.rows(), 11, "status").toInt(), int(Diagnostics::Unknown));
    QVERIFY(Role(diagnostics.rows(), 11, "resultText").toString().isEmpty());
    QVERIFY(b.diagnose(Results(12, interfaces::DiagnosticStatus::PASS)));
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Passed);

    // The results of a finished run stay over a detach and an attach.
    running.clear();
    diagnostics.detach();
    diagnostics.attach(b.harness.client, b.fe.callRunner());
    QCOMPARE(running.count(), 0);
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Passed);
    QCOMPARE(Role(diagnostics.rows(), 11, "resultText").toString(), QStringLiteral("Passed"));
}

void QmlDebugInfoTests::diagnosticsRefusedByClosedRunner()
{
    Bench b;
    Diagnostics& diagnostics = b.diagnostics();
    QSignalSpy running(&diagnostics, &Diagnostics::runningChanged);
    b.fe.callRunner().close();
    QCOMPARE(diagnostics.run(), quint64(0));
    QVERIFY2(!diagnostics.running(), "a refused run is shown as running");
    QCOMPARE(running.count(), 0);
    QCOMPARE(diagnostics.overallStatus(), Diagnostics::Unknown);
    QCOMPARE(Role(diagnostics.rows(), 0, "status").toInt(), int(Diagnostics::Unknown));
    QCOMPARE(b.harness.node.m_diagnostics_calls.load(), 0);
}

void QmlDebugInfoTests::diagnosticsDetachedWithTheClient()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    ClientDetachFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    qml_test::ScopeExit detach([&fe] {
        fe.detachModels();
        QThreadPool::globalInstance()->waitForDone();
    });
    fe.attachModels(harness.bundle());
    // The runner is still open: only the adapter's own detach refuses the run.
    fe.detachClient();
    QVERIFY2(fe.provider().diagnostics().run() == 0, "the front end left the diagnostics attached");
    QCOMPARE(harness.node.m_diagnostics_calls.load(), 0);
}

void QmlDebugInfoTests::debugInfoUnattachedSafe()
{
    Bench b(false);
    QSignalSpy messages(&b.fe.provider().shell(), &ShellAdapter::coreMessage);
    QCOMPARE(b.diagnostics().run(), quint64(0));
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(messages.count(), 0);
    b.harness.pushTip(100, 1700000000);
    b.fe.attachModels(b.harness.bundle());
    QVERIFY(b.settle());
    // The fake's path names no file. While it is known, a message says so.
    QVERIFY(!b.info().openDebugLog());
    QCOMPARE(messages.count(), 1);

    b.fe.detachModels();
    QCOMPARE(b.diagnostics().run(), quint64(0));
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
    QCOMPARE(b.harness.node.m_diagnostics_calls.load(), 0);
}
