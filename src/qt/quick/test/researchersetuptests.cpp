// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "researchersetuptests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "windowtestutil.h"

#include <interfaces/gui_state.h>
#include <interfaces/researcher.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/researchersetup.h>
#include <qt/quick/researchersummary.h>
#include <qt/quick/shelladapter.h>
#include <qt/researcher/projecttablemodel.h>

#include <QAbstractItemModel>
#include <QSignalSpy>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

using Setup = ResearcherSetup;

const std::string DISCONNECT = "IPC client method call interrupted by disconnect.";
const QString EMAIL = QStringLiteral("someone@example.com");
const QString CPID = QStringLiteral("0123456789abcdef0123456789abcdef");

//! A researcher the wizard has something to do for, so it opens on the mode
//! page: a BOINC folder, but nothing in it.
interfaces::ResearcherSnapshot Newcomer()
{
    interfaces::ResearcherSnapshot snapshot;
    snapshot.action_needed = true;
    snapshot.boinc_data_dir = "/boinc";
    return snapshot;
}

//! The same with an eligible project.
interfaces::ResearcherSnapshot Cruncher()
{
    interfaces::ResearcherSnapshot snapshot = Newcomer();
    snapshot.cpid = CPID.toStdString();
    snapshot.has_cpid = true;
    snapshot.has_eligible_projects = true;
    return snapshot;
}

interfaces::ResearcherProjectRow Project(const std::string& name)
{
    interfaces::ResearcherProjectRow row;
    row.name = name;
    return row;
}

//! An attached adapter with its own runner, whose lost connections and
//! failures are counted here.
struct Fixture {
    //! Holds a call a hook makes wait on it. Opened at the end, so that no
    //! worker outlives the fakes.
    qml_test::Latch gate;
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    //! GUI thread only.
    int failures{0};
    qml_test::QueuingFrontEnd frontend;
    ShellAdapter shell{frontend, 1};
    QmlCallRunner runner{QmlCallRunner::DisconnectPolicy{
        IsDisconnect,
        [this](const std::string&) { ++disconnects; },
        [this](std::exception_ptr) { ++failures; }}};
    ResearcherSetup setup{1, shell};
    QSignalSpy views{&setup, &Setup::viewChanged};
    QSignalSpy changes{&setup, &Setup::changed};
    QSignalSpy opens{&setup, &Setup::openRequested};
    QSignalSpy notices{&setup, &Setup::notInSync};
    QSignalSpy finishes{&setup, &Setup::finished};
    QSignalSpy results{&setup, &Setup::resultAfterClose};

    Fixture()
    {
        setup.attach(harness.researcher, harness.researcher_context, &harness.options, runner, IsDisconnect);
    }

    ~Fixture()
    {
        gate.open = true;
        runner.drain();
        setup.detach();
        QThreadPool::globalInstance()->waitForDone();
    }

    static bool IsDisconnect(const std::string& what)
    {
        return what.find("interrupted by disconnect") != std::string::npos;
    }

    qt_test::FakeResearcherContext& context() { return harness.researcher_context; }

    //! Pushes `pushed` without changing what the interface answers.
    void push(const interfaces::ResearcherSnapshot& pushed)
    {
        harness.push([&pushed](interfaces::GuiStateSnapshot& next) {
            next.has_researcher = true;
            next.researcher = pushed;
        });
    }

    //! Makes `state` the core's and the model's, and opens the wizard.
    void open(const interfaces::ResearcherSnapshot& state)
    {
        context().m_snapshot = state;
        harness.pushResearcher();
        setup.requestOpen();
    }

    void toEmail()
    {
        setup.setChosenMode(Setup::SoloChoice);
        setup.next();
        setup.setEmail(EMAIL);
    }

    bool idle()
    {
        return qml_test::PumpUntil([this] { return !setup.busy(); }, qml_test::WAIT_BOUND);
    }

    //! Waits for the calls and the project rows.
    bool settle()
    {
        return qml_test::PumpUntil([this] { return !setup.busy() && !setup.loadingProjects(); }, qml_test::WAIT_BOUND);
    }

    //! Opens in `state` and goes on to the project page.
    bool toProjects(const interfaces::ResearcherSnapshot& state)
    {
        open(state);
        toEmail();
        setup.next();
        return settle() && setup.page() == Setup::ProjectsPage;
    }

    //! A no-op through the serial lane: everything posted before it has been
    //! delivered when this returns true.
    bool probe()
    {
        bool delivered = false;
        if (!runner.postSerial([] {}, [&delivered] { delivered = true; })) return false;
        // The bound is far above what a no-op needs; giving up earlier would
        // leave the delivery with a dangling reference.
        return qml_test::PumpUntil([&delivered] { return delivered; }, 30s);
    }

    QString cell(int row, int column, int role = Qt::DisplayRole)
    {
        QAbstractItemModel* projects = setup.projects();
        return projects->data(projects->index(row, column), role).toString();
    }
};

} // namespace

void QmlResearcherSetupTests::startPageOrder()
{
    Setup::StartState state;
    QCOMPARE(Setup::StartPage(state), Setup::SummaryPage);

    state.action_needed = true;
    QCOMPARE(Setup::StartPage(state), Setup::ModePage);

    state.renewable_beacon = true;
    QCOMPARE(Setup::StartPage(state), Setup::BeaconPage);

    // A split CPID matters more than a beacon to renew.
    state.split_cpid = true;
    QCOMPARE(Setup::StartPage(state), Setup::SummaryPage);

    state.split_cpid = false;
    state.pool_mode = true;
    QCOMPARE(Setup::StartPage(state), Setup::PoolSummaryPage);
    state.split_cpid = true;
    QCOMPARE(Setup::StartPage(state), Setup::PoolSummaryPage);

    // Staking only comes first, whatever else holds.
    state.noncruncher = true;
    QCOMPARE(Setup::StartPage(state), Setup::NoncruncherPage);
}

void QmlResearcherSetupTests::outOfSyncShowsTheNotice()
{
    Fixture f;
    // No researcher state was pushed yet: the model is out of sync.
    f.setup.requestOpen();
    QCOMPARE(f.opens.count(), 0);
    QCOMPARE(f.notices.count(), 1);
    QCOMPARE(f.notices.at(0).at(0).toString(), QStringLiteral("Wallet Not In Sync"));
    QCOMPARE(f.notices.at(0).at(1).toString(),
             QStringLiteral("The wallet must be in sync to manage beacons. Please wait for synchronization to complete "
                            "before using the researcher and beacon configuration wizard."));

    f.open(Newcomer());
    QCOMPARE(f.opens.count(), 1);
    QCOMPARE(f.notices.count(), 1);
}

void QmlResearcherSetupTests::pendingBeaconStartsOnTheSummary()
{
    Fixture f;
    interfaces::ResearcherSnapshot pending = Cruncher();
    pending.has_pending_beacon = true;
    pending.pending_beacon_present = true;
    // As the core says once a beacon is on its way.
    pending.action_needed = false;
    f.push(pending);
    QCOMPARE(Setup::StartPage(Setup::StateOf(f.harness.researcher)), Setup::SummaryPage);
}

void QmlResearcherSetupTests::missingPagesOpenAsTheModePage()
{
    interfaces::ResearcherSnapshot summary = Cruncher();
    summary.action_needed = false;
    interfaces::ResearcherSnapshot renewable = Cruncher();
    renewable.has_renewable_beacon = true;
    interfaces::ResearcherSnapshot pool = Newcomer();
    pool.detected_pool_mode = true;
    pool.has_pool_projects = true;

    const std::vector<std::pair<interfaces::ResearcherSnapshot, Setup::Page>> cases{
        {summary, Setup::SummaryPage},
        {renewable, Setup::BeaconPage},
        {pool, Setup::PoolSummaryPage},
    };
    for (const auto& [state, start] : cases) {
        Fixture f;
        f.open(state);
        QCOMPARE(Setup::StartPage(Setup::StateOf(f.harness.researcher)), start);
        QCOMPARE(f.opens.count(), 1);
        QCOMPARE(f.setup.page(), Setup::ModePage);
    }
}

void QmlResearcherSetupTests::modesWithoutPagesCannotBeContinued()
{
    QVERIFY(Setup::modeAvailable(Setup::NoncruncherChoice));
    QVERIFY(!Setup::modeAvailable(Setup::NoChoice));

    Fixture f;
    f.open(Newcomer());
    QVERIFY(!f.setup.unavailableText().isEmpty());
    for (const Setup::Choice choice : {Setup::PoolChoice}) {
        QVERIFY(!Setup::modeAvailable(choice));
        f.setup.setChosenMode(choice);
        QCOMPARE(f.setup.chosenMode(), Setup::NoChoice);
        QVERIFY(!f.setup.canContinue());
        f.setup.next();
        QCOMPARE(f.setup.page(), Setup::ModePage);
    }
}

void QmlResearcherSetupTests::pagesFollowTheChoice()
{
    for (const Setup::Page page : {Setup::ModePage, Setup::ModeDetailPage}) {
        QCOMPARE(Setup::NextPage(page, Setup::NoChoice), Setup::ModePage);
        QCOMPARE(Setup::NextPage(page, Setup::SoloChoice), Setup::EmailPage);
        QCOMPARE(Setup::NextPage(page, Setup::PoolChoice), Setup::PoolPage);
        QCOMPARE(Setup::NextPage(page, Setup::NoncruncherChoice), Setup::NoncruncherPage);
    }

    Fixture f;
    f.open(Newcomer());
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QVERIFY(!f.setup.canGoBack());
    QVERIFY(!f.setup.canStartOver());
    QVERIFY(!f.setup.canContinue());

    f.setup.showModeDetail();
    QCOMPARE(f.setup.page(), Setup::ModeDetailPage);
    QVERIFY(f.setup.canGoBack());
    f.setup.back();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QVERIFY(!f.setup.canGoBack());

    f.setup.showModeDetail();
    f.setup.startOver();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QVERIFY(!f.setup.canGoBack());
}

void QmlResearcherSetupTests::openingPreselectsTheMode()
{
    const auto opened = [](const interfaces::ResearcherSnapshot& state) {
        Fixture f;
        f.open(state);
        return f.setup.chosenMode();
    };

    interfaces::ResearcherSnapshot staker = Newcomer();
    staker.configured_for_noncruncher_mode = true;
    interfaces::ResearcherSnapshot pool = Newcomer();
    pool.has_pool_projects = true;
    interfaces::ResearcherSnapshot staker_with_cpid = Cruncher();
    staker_with_cpid.configured_for_noncruncher_mode = true;

    QCOMPARE(opened(staker), Setup::NoncruncherChoice);
    QCOMPARE(opened(Cruncher()), Setup::SoloChoice);
    QCOMPARE(opened(staker_with_cpid), Setup::NoncruncherChoice);
    // The pool cannot be chosen yet, so it is not preselected either.
    QCOMPARE(opened(pool), Setup::NoChoice);
    QCOMPARE(opened(Newcomer()), Setup::NoChoice);

    // Staking only is in use already, so there is nothing to wait for.
    {
        Fixture f;
        f.open(staker);
        QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
        QVERIFY(f.setup.saved());
        QVERIFY(!f.setup.canGoBack());
        QVERIFY(f.setup.canStartOver());
    }

    Setup::StartState state;
    state.pool_projects = true;
    QCOMPARE(Setup::PreselectedChoice(state), Setup::PoolChoice);
    state.eligible_projects = true;
    QCOMPARE(Setup::PreselectedChoice(state), Setup::SoloChoice);
    state.noncruncher = true;
    QCOMPARE(Setup::PreselectedChoice(state), Setup::NoncruncherChoice);
}

void QmlResearcherSetupTests::modeDetailChoiceCounts()
{
    Fixture f;
    f.open(Newcomer());
    f.setup.showModeDetail();
    QCOMPARE(f.setup.page(), Setup::ModeDetailPage);
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    f.setup.next();
    QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
}

void QmlResearcherSetupTests::stakingOnlyIsSavedOffTheGuiThread()
{
    std::atomic<bool> waiting{false};
    Fixture f;
    f.context().m_in_switch_mode = [&] {
        waiting = true;
        f.gate.wait();
        waiting = false;
    };
    f.open(Newcomer());
    f.setup.setChosenMode(Setup::NoncruncherChoice);

    const int requests = f.harness.gui_state.m_request_update_calls;
    bool ticked = false;
    bool ticked_while_waiting = false;
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return waiting.load(); }, qml_test::WAIT_BOUND));
    QTimer::singleShot(0, &f.setup, [&] {
        ticked = true;
        ticked_while_waiting = waiting;
    });
    QVERIFY(qml_test::PumpUntil([&] { return ticked; }, qml_test::WAIT_BOUND));
    QVERIFY2(ticked_while_waiting, "no timer ran while the save waited");
    QVERIFY(f.setup.busy());
    QVERIFY(!f.setup.canContinue());
    QVERIFY(!f.setup.canStartOver());
    // The choice stays what is being saved.
    f.setup.setChosenMode(Setup::NoChoice);
    QCOMPARE(f.setup.chosenMode(), Setup::NoncruncherChoice);

    f.gate.open = true;
    QVERIFY(f.idle());
    QVERIFY(f.setup.saved());
    // A second save would have been delivered by then.
    QVERIFY(f.probe());
    QCOMPARE(f.context().callCount("switchMode"), 1);
    const qt_test::FakeResearcherContext::Call call = f.context().calls().at(0);
    QVERIFY2(call.thread != std::this_thread::get_id(), "the mode was saved on the GUI thread");
    QVERIFY(call.mode == interfaces::ResearcherMode::NONCRUNCHER);
    QCOMPARE(call.email, std::string());
    // The rest of the front end hears of it with a push.
    QCOMPARE(f.harness.gui_state.m_request_update_calls, requests + 1);
}

void QmlResearcherSetupTests::closedWhileSaving()
{
    const std::vector<std::pair<Setup::Choice, bool>> cases{
        {Setup::NoncruncherChoice, false},
        {Setup::NoncruncherChoice, true},
        {Setup::SoloChoice, false},
        {Setup::SoloChoice, true},
    };
    for (const auto& [choice, saved] : cases) {
        Fixture f;
        f.context().m_switch_mode_result = saved;
        f.context().m_in_switch_mode = [&f] { f.gate.wait(); };
        f.open(Newcomer());
        if (choice == Setup::SoloChoice) {
            f.toEmail();
        } else {
            f.setup.setChosenMode(choice);
        }
        f.setup.next();
        QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));
        const int views = f.views.count();
        const int requests = f.harness.gui_state.m_request_update_calls;
        const int changes = f.changes.count();

        f.setup.close();
        f.gate.open = true;
        QVERIFY(f.probe());
        QCOMPARE(f.results.count(), saved ? 0 : 1);
        QCOMPARE(f.views.count(), views);
        QCOMPARE(f.changes.count(), changes);
        QCOMPARE(f.harness.gui_state.m_request_update_calls, requests + 1);
        if (!saved) {
            QCOMPARE(f.results.at(0).at(0).toString(), QStringLiteral("Researcher Configuration"));
            QVERIFY(f.results.at(0).at(1).toString().contains(
                choice == Setup::SoloChoice ? QStringLiteral("email address") : QStringLiteral("staking-only mode")));
        }

        // The wizard opens again from its start.
        f.setup.requestOpen();
        QCOMPARE(f.setup.page(), Setup::ModePage);
        QVERIFY(!f.setup.busy());
    }
}

void QmlResearcherSetupTests::reopenedWhileSaving()
{
    for (const bool saved : {false, true}) {
        Fixture f;
        f.context().m_switch_mode_result = saved;
        f.context().m_in_switch_mode = [&f] { f.gate.wait(); };
        interfaces::ResearcherSnapshot solo = Newcomer();
        solo.email = "old@example.com";
        f.open(solo);
        f.setup.setChosenMode(Setup::NoncruncherChoice);
        f.setup.next();
        QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));

        // The wizard is open again when the first one's save ends. The core
        // clears the email for this mode.
        f.setup.close();
        f.setup.requestOpen();
        QCOMPARE(f.setup.page(), Setup::ModePage);
        QCOMPARE(f.setup.chosenMode(), Setup::NoncruncherChoice);
        QCOMPARE(f.setup.email(), QString());
        const int views = f.views.count();
        const int changes = f.changes.count();
        f.gate.open = true;
        QVERIFY(f.probe());
        QCOMPARE(f.setup.page(), Setup::ModePage);
        QVERIFY(!f.setup.saved());
        QCOMPARE(f.setup.errorText(), QString());
        QCOMPARE(f.views.count(), views);
        QCOMPARE(f.changes.count(), changes);
        QCOMPARE(f.results.count(), saved ? 0 : 1);
    }
}

void QmlResearcherSetupTests::oldPushKeepsTheStakingOnlyPage()
{
    Fixture f;
    f.context().m_in_switch_mode = [&f] {
        f.gate.wait();
        f.context().m_snapshot.configured_for_noncruncher_mode = true;
    };
    f.open(Cruncher());
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    f.setup.next();
    QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
    QVERIFY(!f.setup.saved());
    QVERIFY(!f.setup.canGoBack());
    QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));

    // Pushed after the call was made, computed before it.
    interfaces::ResearcherSnapshot old = Cruncher();
    old.email = "old@example.com";
    f.push(old);
    f.gate.open = true;
    QVERIFY(f.settle());
    QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
    QVERIFY(f.setup.saved());

    old.email = "older@example.com";
    f.push(old);
    QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
    QVERIFY(f.setup.saved());
}

void QmlResearcherSetupTests::failedStakingOnlySwitchShowsAnError()
{
    Fixture f;
    f.context().m_switch_mode_result = false;
    f.open(Newcomer());
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    f.setup.next();
    QVERIFY(f.settle());
    QVERIFY(!f.setup.errorText().isEmpty());
    QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
    QVERIFY(!f.setup.saved());

    f.setup.startOver();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QVERIFY(f.setup.errorText().isEmpty());

    // A wizard that is opened again does not show it either.
    f.setup.next();
    QVERIFY(f.idle());
    QVERIFY(!f.setup.errorText().isEmpty());
    f.setup.close();
    f.setup.requestOpen();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QVERIFY(f.setup.errorText().isEmpty());
}

void QmlResearcherSetupTests::actionNeededNotifiesOnce()
{
    Fixture f;
    interfaces::ResearcherSnapshot state = Cruncher();
    state.action_needed = false;
    f.push(state);
    ResearcherSummary summary(1);
    qml_test::ScopeExit detach([&summary] { summary.detach(); });
    summary.attach(f.harness.researcher, &f.harness.options);
    QVERIFY(!summary.actionNeeded());

    QSignalSpy changed(&summary, &ResearcherSummary::summaryChanged);
    state.action_needed = true;
    f.push(state);
    QCOMPARE(changed.count(), 1);
    QVERIFY(summary.actionNeeded());
}

void QmlResearcherSetupTests::backFromTheEmailPage()
{
    Fixture f;
    f.open(Newcomer());
    f.setup.setChosenMode(Setup::SoloChoice);
    f.setup.next();
    QCOMPARE(f.setup.page(), Setup::EmailPage);
    f.setup.back();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QVERIFY(!f.setup.canGoBack());

    // Back goes through the help page if the user came that way.
    f.setup.showModeDetail();
    f.setup.next();
    QCOMPARE(f.setup.page(), Setup::EmailPage);
    f.setup.back();
    QCOMPARE(f.setup.page(), Setup::ModeDetailPage);

    // The error of a save that failed stays behind.
    f.context().m_switch_mode_result = false;
    f.setup.next();
    f.setup.setEmail(EMAIL);
    f.setup.next();
    QVERIFY(f.settle());
    QVERIFY(!f.setup.errorText().isEmpty());
    f.setup.back();
    QCOMPARE(f.setup.page(), Setup::ModeDetailPage);
    QVERIFY(f.setup.errorText().isEmpty());
}

void QmlResearcherSetupTests::emailCheck()
{
    for (const char* email : {"a@b.cd", "first.last@example.com", "a b@example.org", "a@b.c.de"}) {
        QVERIFY2(Setup::EmailAccepted(QString::fromLatin1(email)), email);
    }
    for (const char* email : {"a@b", "", "a", "@b.cd", "a@.cd", "a@b.c", "a@b@c.de", "a@b.cd@e"}) {
        QVERIFY2(!Setup::EmailAccepted(QString::fromLatin1(email)), email);
    }

    Fixture f;
    f.open(Newcomer());
    f.toEmail();
    QVERIFY(f.setup.canContinue());
    f.setup.setEmail(QStringLiteral("a@b"));
    QVERIFY(!f.setup.canContinue());
    f.setup.next();
    QVERIFY(!f.setup.busy());
}

void QmlResearcherSetupTests::saveRunsOffTheGuiThreadInOrder()
{
    Fixture f;
    f.open(Newcomer());
    f.toEmail();
    const int requests = f.harness.gui_state.m_request_update_calls;
    f.setup.next();
    QVERIFY(f.settle());
    // A call too many on either lane would be logged by then.
    QVERIFY(f.probe());
    QThreadPool::globalInstance()->waitForDone();

    const std::vector<qt_test::FakeResearcherContext::Call> calls = f.context().calls();
    QCOMPARE(calls.size(), size_t{4});
    QCOMPARE(calls[0].name, std::string("switchMode"));
    QVERIFY2(calls[0].thread != std::this_thread::get_id(), "the mode was saved on the GUI thread");
    QVERIFY(calls[0].mode == interfaces::ResearcherMode::SOLO);
    QCOMPARE(calls[0].email, EMAIL.toStdString());
    QCOMPARE(calls[1].name, std::string("reload"));
    QCOMPARE(calls[2].name, std::string("snapshot"));
    QVERIFY(calls[1].thread == calls[0].thread);
    QVERIFY(calls[2].thread == calls[0].thread);
    QCOMPARE(calls[3].name, std::string("projects"));
    QCOMPARE(f.setup.page(), Setup::ProjectsPage);
    // The rest of the front end hears of it with a push.
    QCOMPARE(f.harness.gui_state.m_request_update_calls, requests + 1);
}

void QmlResearcherSetupTests::failedSaveKeepsThePage()
{
    Fixture f;
    f.context().m_switch_mode_result = false;
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(f.settle());
    QCOMPARE(f.setup.page(), Setup::EmailPage);
    QCOMPARE(f.setup.errorText(),
             QStringLiteral("An error occurred while saving the email address to the configuration file. "
                            "Please see debug.log for details."));

    // The next try starts without the error.
    f.context().m_switch_mode_result = true;
    f.setup.next();
    QVERIFY(f.setup.errorText().isEmpty());
    QVERIFY(f.settle());
    QCOMPARE(f.setup.page(), Setup::ProjectsPage);
}

void QmlResearcherSetupTests::failedReloadGoesOn()
{
    for (const bool standard : {true, false}) {
        Fixture f;
        f.context().m_in_reload = [standard] {
            if (standard) throw std::runtime_error("no such folder");
            throw 1;
        };
        f.open(Newcomer());
        f.toEmail();
        f.setup.next();
        QVERIFY(qml_test::PumpUntil([&] { return f.setup.page() == Setup::ProjectsPage || f.failures > 0; }, qml_test::WAIT_BOUND));
        QCOMPARE(f.failures, 0);
        QCOMPARE(f.setup.page(), Setup::ProjectsPage);
        QVERIFY(f.settle());
        QCOMPARE(f.disconnects.load(), 0);
    }
}

void QmlResearcherSetupTests::lostConnectionInReloadIsReported()
{
    Fixture f;
    f.context().m_in_reload = [] { throw std::runtime_error(DISCONNECT); };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(f.probe());
    QCOMPARE(f.disconnects.load(), 1);
    QCOMPARE(f.failures, 0);
    QCOMPARE(f.context().callCount("snapshot"), 0);
}

void QmlResearcherSetupTests::refreshesDuringAReadMakeOneMore()
{
    Fixture f;
    f.context().m_in_projects = [&f] {
        // One read runs at a time, so the hook alone changes the rows.
        const int read = f.context().callCount("projects");
        if (read == 1) f.gate.wait();
        f.context().m_projects = {Project(read == 1 ? "first read" : "second read")};
    };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(f.idle());
    QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("projects") == 1; }, qml_test::WAIT_BOUND));

    f.setup.refresh();
    QVERIFY(f.idle());
    f.setup.refresh();
    QVERIFY(f.idle());
    QVERIFY(f.probe());
    QCOMPARE(f.context().callCount("reload"), 3);
    QVERIFY(f.setup.loadingProjects());

    // The first read is not delivered before events are processed again, so
    // these are the reads that did not wait for it.
    f.gate.open = true;
    QThreadPool::globalInstance()->waitForDone();
    QCOMPARE(f.context().callCount("projects"), 1);
    QVERIFY(f.settle());
    QCOMPARE(f.cell(0, ProjectTableModel::Name), QStringLiteral("second read"));
    QThreadPool::globalInstance()->waitForDone();
    QCOMPARE(f.context().callCount("projects"), 2);
}

void QmlResearcherSetupTests::projectReadLeavesTheSerialLane()
{
    Fixture f;
    f.context().m_in_projects = [&f] { f.gate.wait(); };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("projects") == 1; }, qml_test::WAIT_BOUND));

    auto delivered = std::make_shared<bool>(false);
    QVERIFY(f.runner.postSerial([] {}, [delivered] { *delivered = true; }));
    QVERIFY2(qml_test::PumpUntil([&] { return *delivered; }, qml_test::WAIT_BOUND), "a serial job waited for the project read");
    QVERIFY(f.setup.loadingProjects());
}

void QmlResearcherSetupTests::lateProjectReadIsSilent()
{
    for (const bool detach : {false, true}) {
        Fixture f;
        f.context().m_projects = {Project("late")};
        f.context().m_in_projects = [&f] { f.gate.wait(); };
        f.open(Newcomer());
        f.toEmail();
        f.setup.next();
        QVERIFY(qml_test::PumpUntil([&] { return !f.setup.busy() && f.context().callCount("projects") == 1; }, qml_test::WAIT_BOUND));

        // A second read waits for the first.
        f.setup.refresh();
        QVERIFY(f.idle());

        if (detach) {
            f.setup.detach();
        } else {
            f.setup.close();
        }
        f.changes.clear();
        f.views.clear();
        f.gate.open = true;
        QThreadPool::globalInstance()->waitForDone();
        // The delivery is queued by now.
        qml_test::PumpFor(50ms);
        QCOMPARE(f.changes.count(), 0);
        QCOMPARE(f.views.count(), 0);
        QCOMPARE(f.finishes.count(), 0);
        QCOMPARE(f.results.count(), 0);
        QCOMPARE(f.setup.projects()->rowCount(), 0);
        QThreadPool::globalInstance()->waitForDone();
        QCOMPARE(f.context().callCount("projects"), 1);
    }
}

void QmlResearcherSetupTests::nextWizardReadsItsOwnProjects()
{
    Fixture f;
    f.context().m_in_projects = [&f] {
        // One read runs at a time, so the hook alone changes the rows.
        const int read = f.context().callCount("projects");
        if (read == 1) f.gate.wait();
        f.context().m_projects = {Project(read == 1 ? "first wizard" : "second wizard")};
    };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return !f.setup.busy() && f.context().callCount("projects") == 1; }, qml_test::WAIT_BOUND));

    // The read of the closed wizard still runs when the next one asks.
    f.setup.close();
    f.setup.requestOpen();
    f.toEmail();
    f.setup.next();
    QVERIFY(f.idle());
    QCOMPARE(f.setup.page(), Setup::ProjectsPage);
    QVERIFY(f.setup.loadingProjects());

    // The first read is not delivered before events are processed again, so
    // these are the reads that did not wait for it.
    f.gate.open = true;
    QThreadPool::globalInstance()->waitForDone();
    QCOMPARE(f.context().callCount("projects"), 1);
    QVERIFY2(f.settle(), "the wizard waits for its projects without end");
    QCOMPARE(f.context().callCount("projects"), 2);
    QCOMPARE(f.setup.projects()->rowCount(), 1);
    QCOMPARE(f.cell(0, ProjectTableModel::Name), QStringLiteral("second wizard"));
}

void QmlResearcherSetupTests::continueReadsTheStateAgain()
{
    Fixture f;
    QVERIFY(f.toProjects(Newcomer()));
    QVERIFY(!f.setup.boincMissing());
    QVERIFY(!f.setup.canContinue());

    // A push offers Continue, but the core says otherwise when asked.
    f.push(Cruncher());
    QVERIFY(f.setup.canContinue());
    QCOMPARE(f.setup.cpid(), CPID);
    f.setup.next();
    QVERIFY(f.settle());
    QCOMPARE(f.finishes.count(), 0);
    QCOMPARE(f.setup.page(), Setup::ProjectsPage);
    QVERIFY(!f.setup.canContinue());

    f.context().m_snapshot = Cruncher();
    f.setup.refresh();
    QVERIFY(f.settle());
    QVERIFY(f.setup.canContinue());

    // Out of sync, the page stays too, and says why.
    f.context().m_snapshot.out_of_sync = true;
    f.setup.next();
    QVERIFY(f.settle());
    QCOMPARE(f.finishes.count(), 0);
    QVERIFY(f.setup.errorText().contains(QStringLiteral("must be in sync")));

    f.context().m_snapshot.out_of_sync = false;
    f.setup.next();
    QVERIFY(f.settle());
    QCOMPARE(f.finishes.count(), 1);
}

void QmlResearcherSetupTests::missingBoincIsDecidedFromTheRead()
{
    // A folder and an attached project without a CPID: the table, with the
    // core's reason.
    {
        Fixture f;
        interfaces::ResearcherProjectRow row = Project("attached");
        row.whitelisted = interfaces::ResearcherProjectRow::WhitelistStatus::WHITELISTED;
        row.error_kind = interfaces::ResearcherProjectRow::ErrorKind::CORE_MESSAGE;
        row.error_message = "no cpid";
        f.context().m_projects = {row};
        QVERIFY(f.toProjects(Newcomer()));
        QVERIFY(!f.setup.boincMissing());
        QCOMPARE(f.cell(0, ProjectTableModel::Eligible), QStringLiteral("no cpid"));
    }
    // A folder and nothing attached: the table.
    {
        Fixture f;
        interfaces::ResearcherProjectRow row = Project("unattached");
        row.whitelisted = interfaces::ResearcherProjectRow::WhitelistStatus::WHITELISTED;
        row.error_kind = interfaces::ResearcherProjectRow::ErrorKind::NOT_ATTACHED;
        f.context().m_projects = {row};
        QVERIFY(f.toProjects(Newcomer()));
        QVERIFY(!f.setup.boincMissing());
        QCOMPARE(f.setup.projects()->rowCount(), 1);
    }
    // No folder but an eligible project, as with a CPID set by hand.
    {
        Fixture f;
        interfaces::ResearcherSnapshot state = Cruncher();
        state.boinc_data_dir.clear();
        QVERIFY(f.toProjects(state));
        QVERIFY(!f.setup.boincMissing());
        QVERIFY(f.setup.canContinue());
    }
    // Neither: BOINC is missing, until Try Again finds a folder.
    {
        Fixture f;
        interfaces::ResearcherSnapshot state = Newcomer();
        state.boinc_data_dir.clear();
        QVERIFY(f.toProjects(state));
        QVERIFY(f.setup.boincMissing());
        QVERIFY(!f.setup.canContinue());
        QCOMPARE(f.context().callCount("projects"), 0);

        // A push of an eligible project does not end the page by itself.
        interfaces::ResearcherSnapshot pushed = Cruncher();
        pushed.boinc_data_dir.clear();
        f.push(pushed);
        QVERIFY(f.setup.eligible());
        QVERIFY(!f.setup.canContinue());

        f.context().m_in_reload = [&f] { f.context().m_snapshot.boinc_data_dir = "/boinc"; };
        f.setup.refresh();
        QVERIFY(f.settle());
        QVERIFY(!f.setup.boincMissing());
        QCOMPARE(f.context().callCount("reload"), 2);
        QCOMPARE(f.context().callCount("projects"), 1);
    }
    // Nor is it missing while the core still says staking only.
    {
        Fixture f;
        f.context().m_in_switch_mode = [&f] { f.context().m_snapshot.configured_for_noncruncher_mode = true; };
        interfaces::ResearcherSnapshot state = Newcomer();
        state.boinc_data_dir.clear();
        QVERIFY(f.toProjects(state));
        QVERIFY(!f.setup.boincMissing());
    }
    // The last push still shows staking only without a folder; the read after
    // the switch has one.
    {
        Fixture f;
        interfaces::ResearcherSnapshot staker = Newcomer();
        staker.boinc_data_dir.clear();
        staker.configured_for_noncruncher_mode = true;
        f.context().m_in_switch_mode = [&f] { f.context().m_snapshot = Newcomer(); };
        f.open(staker);
        QCOMPARE(f.setup.page(), Setup::NoncruncherPage);
        QVERIFY(f.setup.saved());
        f.setup.startOver();
        f.toEmail();
        f.setup.next();
        QVERIFY(f.settle());
        QCOMPARE(f.setup.page(), Setup::ProjectsPage);
        QVERIFY(!f.setup.boincMissing());
    }
}

void QmlResearcherSetupTests::waitEndsWithTheRead()
{
    // A push that arrives during the call, with the researcher as it was
    // before, ends no wait.
    {
        Fixture f;
        f.context().m_in_switch_mode = [&f] {
            f.gate.wait();
            f.context().m_snapshot = Newcomer();
        };
        f.open(Cruncher());
        f.toEmail();
        f.setup.next();
        QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));
        interfaces::ResearcherSnapshot old = Cruncher();
        old.cpid = "f" + old.cpid.substr(1);
        f.push(old);
        QVERIFY(!f.setup.canContinue());
        QVERIFY(f.setup.busy());
        QCOMPARE(f.setup.page(), Setup::EmailPage);

        f.gate.open = true;
        QVERIFY(f.settle());
        QCOMPARE(f.setup.page(), Setup::ProjectsPage);
        QVERIFY(!f.setup.canContinue());
    }
    // The same while the read after the call waits, on the project page.
    {
        Fixture f;
        QVERIFY(f.toProjects(Cruncher()));
        QVERIFY(f.setup.canContinue());
        f.context().m_in_snapshot = [&f] { f.gate.wait(); };
        f.setup.refresh();
        QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("snapshot") == 2; }, qml_test::WAIT_BOUND));
        QVERIFY(!f.setup.canContinue());
        interfaces::ResearcherSnapshot pushed = Cruncher();
        pushed.cpid = "f" + pushed.cpid.substr(1);
        f.push(pushed);
        QVERIFY(!f.setup.canContinue());
        QVERIFY(f.setup.busy());

        // The wizard can still be closed, and opened again.
        f.setup.close();
        f.setup.requestOpen();
        QCOMPARE(f.opens.count(), 2);
        QCOMPARE(f.setup.page(), Setup::ModePage);
        QVERIFY(f.setup.canContinue());
        f.gate.open = true;
        QVERIFY(f.probe());
        QCOMPARE(f.setup.page(), Setup::ModePage);
    }
}

void QmlResearcherSetupTests::maskHidesTheTableToo()
{
    Fixture f;
    const QString mask(32, QLatin1Char('#'));
    interfaces::ResearcherProjectRow row = Project("project");
    row.cpid = CPID.toStdString();
    row.magnitude = 12.5;
    f.context().m_projects = {row, Project("without a cpid")};
    f.harness.options.setMaskValues(true);
    QVERIFY(f.toProjects(Cruncher()));
    QCOMPARE(f.setup.cpid(), mask);
    QCOMPARE(f.cell(0, ProjectTableModel::Cpid), mask);
    QCOMPARE(f.cell(0, ProjectTableModel::Magnitude), QStringLiteral("#"));
    QCOMPARE(f.cell(0, ProjectTableModel::Name), QStringLiteral("project"));
    QCOMPARE(f.cell(1, ProjectTableModel::Name), QStringLiteral("without a cpid"));
    QCOMPARE(f.cell(1, ProjectTableModel::Cpid), QString());

    QSignalSpy cells(f.setup.projects(), &QAbstractItemModel::dataChanged);
    f.changes.clear();
    f.harness.options.setMaskValues(false);
    QVERIFY2(f.changes.count() > 0, "the page was not told of the mask");
    QCOMPARE(f.setup.cpid(), CPID);
    QCOMPARE(f.cell(0, ProjectTableModel::Cpid), CPID);
    QCOMPARE(f.cell(0, ProjectTableModel::Magnitude), QStringLiteral("12.5"));
    QCOMPARE(cells.count(), 1);

    // The mask is on when the wallet starts.
    f.setup.detach();
    f.harness.options.setMaskValues(true);
    f.setup.attach(f.harness.researcher, f.harness.researcher_context, &f.harness.options, f.runner, Fixture::IsDisconnect);
    QVERIFY(f.toProjects(Cruncher()));
    QCOMPARE(f.setup.cpid(), mask);
    QCOMPARE(f.cell(0, ProjectTableModel::Cpid), mask);
    f.harness.options.setMaskValues(false);
}

void QmlResearcherSetupTests::reopeningForgetsTheEmailAndTheRows()
{
    Fixture f;
    f.context().m_projects = {Project("project")};
    interfaces::ResearcherSnapshot state = Cruncher();
    state.email = "saved@example.com";
    QVERIFY(f.toProjects(state));
    QCOMPARE(f.setup.email(), EMAIL);
    QCOMPARE(f.setup.projects()->rowCount(), 1);

    f.setup.close();
    f.setup.requestOpen();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QCOMPARE(f.setup.email(), QStringLiteral("saved@example.com"));
    QCOMPARE(f.setup.projects()->rowCount(), 0);
    QVERIFY(!f.setup.canGoBack());
}

void QmlResearcherSetupTests::refreshShowsWhatItRead()
{
    Fixture f;
    QVERIFY(f.toProjects(Newcomer()));
    QVERIFY(f.setup.cpid().isEmpty());

    // The core finds a project in another folder, and no push says so yet.
    f.context().m_snapshot = Cruncher();
    f.context().m_snapshot.boinc_data_dir = "/other";
    const int requests = f.harness.gui_state.m_request_update_calls;
    f.setup.refresh();
    QVERIFY(f.settle());
    QCOMPARE(f.setup.cpid(), CPID);
    QCOMPARE(f.setup.boincPath(), QStringLiteral("/other"));
    QVERIFY(f.setup.eligible());
    // The rest of the front end hears of it with a push.
    QVERIFY(f.probe());
    QCOMPARE(f.harness.gui_state.m_request_update_calls, requests + 1);

    interfaces::ResearcherSnapshot pushed = Cruncher();
    pushed.boinc_data_dir = "/pushed";
    f.push(pushed);
    QCOMPARE(f.setup.boincPath(), QStringLiteral("/pushed"));
}

void QmlResearcherSetupTests::tableSortsByTheColumn()
{
    Fixture f;
    interfaces::ResearcherProjectRow a = Project("a");
    a.rac = 2;
    interfaces::ResearcherProjectRow b = Project("b");
    b.rac = 1;
    interfaces::ResearcherProjectRow c = Project("c");
    c.rac = 3;
    f.context().m_projects = {b, a, c};
    QVERIFY(f.toProjects(Cruncher()));
    const auto first = [&f] { return f.cell(0, ProjectTableModel::Name); };
    QCOMPARE(first(), QStringLiteral("a"));
    // Another column starts upwards, and a second click turns it round.
    f.setup.sortProjects(ProjectTableModel::RecentAverageCredit);
    QCOMPARE(first(), QStringLiteral("b"));
    f.setup.sortProjects(ProjectTableModel::RecentAverageCredit);
    QCOMPARE(first(), QStringLiteral("c"));
    f.setup.sortProjects(ProjectTableModel::Name);
    QCOMPARE(first(), QStringLiteral("a"));
    f.setup.sortProjects(ProjectTableModel::Name);
    QCOMPARE(first(), QStringLiteral("c"));

    // New rows keep the order.
    f.setup.refresh();
    QVERIFY(f.settle());
    QCOMPARE(first(), QStringLiteral("c"));
}

void QmlResearcherSetupTests::reopenedBeforeTheSaveIsShown()
{
    enum Ending { Waits, Saved, Refused };
    interfaces::ResearcherSnapshot staker = Newcomer();
    staker.configured_for_noncruncher_mode = true;
    interfaces::ResearcherSnapshot solo = Newcomer();
    solo.email = "old@example.com";
    for (const interfaces::ResearcherSnapshot& pushed : {staker, solo}) {
        for (const Ending ending : {Waits, Saved, Refused}) {
            Fixture f;
            f.context().m_switch_mode_result = ending != Refused;
            f.context().m_in_switch_mode = [&f, ending] {
                f.gate.wait();
                if (ending == Refused) return;
                f.context().m_snapshot = Newcomer();
                f.context().m_snapshot.email = EMAIL.toStdString();
            };
            f.open(pushed);
            f.setup.startOver();
            f.toEmail();
            f.setup.next();
            QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));
            if (ending == Saved) {
                f.gate.open = true;
                QVERIFY(f.settle());
            }

            // No push shows the new mode yet.
            f.setup.close();
            f.setup.requestOpen();
            QCOMPARE(f.setup.page(), Setup::ModePage);
            QVERIFY(!f.setup.saved());
            QCOMPARE(f.setup.chosenMode(), Setup::SoloChoice);
            QCOMPARE(f.setup.email(), EMAIL);

            // The end of the save changes nothing the user sees or typed.
            f.gate.open = true;
            QVERIFY(f.probe());
            QCOMPARE(f.setup.page(), Setup::ModePage);
            QCOMPARE(f.setup.email(), EMAIL);
            QCOMPARE(f.results.count(), ending == Refused ? 1 : 0);

            f.setup.close();
            f.setup.requestOpen();
            QCOMPARE(f.setup.email(), ending == Refused ? QString::fromStdString(pushed.email) : EMAIL);

            // Once a push has come, the model counts again.
            interfaces::ResearcherSnapshot later = Newcomer();
            later.email = "later@example.com";
            f.push(later);
            f.setup.close();
            f.setup.requestOpen();
            QCOMPARE(f.setup.email(), QStringLiteral("later@example.com"));
        }
    }

    // The core has the mode and the email already, so no push follows.
    Fixture f;
    interfaces::ResearcherSnapshot state = Newcomer();
    state.email = "someone@example.com";
    f.open(state);
    f.toEmail();
    f.setup.setEmail(QStringLiteral("Someone@Example.com"));
    f.setup.next();
    QVERIFY(f.settle());
    f.setup.close();
    f.setup.requestOpen();
    QCOMPARE(f.setup.email(), QStringLiteral("someone@example.com"));
    QCOMPARE(f.setup.chosenMode(), Setup::NoChoice);

    // The same again, but the core finds a project now.
    f.context().m_in_reload = [&f] { f.context().m_snapshot.has_eligible_projects = true; };
    f.toEmail();
    f.setup.next();
    QVERIFY(f.settle());
    f.setup.close();
    f.setup.requestOpen();
    QCOMPARE(f.setup.chosenMode(), Setup::SoloChoice);
}

void QmlResearcherSetupTests::attachedAgainReadsTheProjects()
{
    Fixture f;
    f.context().m_in_projects = [&f] { f.gate.wait(); };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return !f.setup.busy() && f.context().callCount("projects") == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(f.setup.loadingProjects());

    // A new wizard waits for no read of the one before it.
    f.setup.close();
    f.setup.requestOpen();
    QVERIFY(!f.setup.loadingProjects());

    // Nor does a new attach.
    f.setup.detach();
    f.setup.attach(f.harness.researcher, f.harness.researcher_context, &f.harness.options, f.runner, Fixture::IsDisconnect);
    f.setup.requestOpen();
    f.toEmail();
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return !f.setup.busy() && f.context().callCount("projects") == 2; }, qml_test::WAIT_BOUND));
}

void QmlResearcherSetupTests::savingKeepsTheAnswers()
{
    Fixture f;
    f.context().m_in_switch_mode = [&f] { f.gate.wait(); };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(f.setup.busy());

    // The page still shows the email and the mode that are being saved.
    f.setup.setEmail(QStringLiteral("other@example.com"));
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    QCOMPARE(f.setup.email(), EMAIL);
    QCOMPARE(f.setup.chosenMode(), Setup::SoloChoice);
    f.gate.open = true;
    QVERIFY(f.settle());
    QCOMPARE(f.setup.page(), Setup::ProjectsPage);
    QCOMPARE(f.setup.email(), EMAIL);
}

void QmlResearcherSetupTests::reopeningForgetsTheChoice()
{
    Fixture f;
    f.open(Newcomer());
    f.setup.showModeDetail();
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    QVERIFY(f.setup.canGoBack());

    f.setup.close();
    f.setup.requestOpen();
    QCOMPARE(f.setup.page(), Setup::ModePage);
    QCOMPARE(f.setup.chosenMode(), Setup::NoChoice);
    QVERIFY(!f.setup.canGoBack());
    QVERIFY(!f.setup.canContinue());
    QVERIFY(f.probe());
    QCOMPARE(f.context().callCount("switchMode"), 0);
}

void QmlResearcherSetupTests::detachEndsTheSetup()
{
    Fixture f;
    f.open(Newcomer());
    f.setup.showModeDetail();
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    QVERIFY(f.setup.canGoBack());
    QVERIFY(f.setup.canContinue());
    QVERIFY(f.setup.canStartOver());

    f.views.clear();
    f.changes.clear();
    f.opens.clear();
    f.setup.detach();
    QVERIFY(!f.setup.canGoBack());
    QVERIFY(!f.setup.canContinue());
    QVERIFY(!f.setup.canStartOver());

    // The window can still be there for a moment.
    f.setup.next();
    f.setup.back();
    f.setup.startOver();
    f.setup.requestOpen();
    QCOMPARE(f.setup.page(), Setup::ModeDetailPage);
    QVERIFY(f.probe());
    QCOMPARE(f.views.count(), 0);
    QCOMPARE(f.changes.count(), 0);
    QCOMPARE(f.opens.count(), 0);
    QCOMPARE(f.notices.count(), 0);
    QCOMPARE(f.context().callCount("switchMode"), 0);
}

void QmlResearcherSetupTests::detachedWhileSaving()
{
    Fixture f;
    f.context().m_switch_mode_result = false;
    f.context().m_in_switch_mode = [&f] { f.gate.wait(); };
    f.open(Newcomer());
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));

    f.setup.detach();
    f.changes.clear();
    f.views.clear();
    f.gate.open = true;
    QVERIFY(f.probe());
    QCOMPARE(f.changes.count(), 0);
    QCOMPARE(f.views.count(), 0);
    QCOMPARE(f.results.count(), 0);
    QCOMPARE(f.context().callCount("switchMode"), 1);
}

void QmlResearcherSetupTests::laterSaveSurvivesARefusedOne()
{
    qml_test::Latch first;
    Fixture f;
    qml_test::ScopeExit release{[&first] { first.open = true; }};
    f.context().m_switch_mode_result = false;
    f.context().m_in_switch_mode = [&first] { first.wait(); };
    f.open(Newcomer());
    f.toEmail();
    f.setup.next();
    QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));

    // The next wizard saves another mode, which another call holds up.
    std::atomic<bool> held{false};
    QVERIFY(f.runner.postSerial([&] { held = true; f.gate.wait(); }, [] {}));
    f.setup.close();
    f.setup.requestOpen();
    f.setup.setChosenMode(Setup::NoncruncherChoice);
    f.setup.next();
    first.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return held.load() && f.results.count() == 1; }, qml_test::WAIT_BOUND));

    f.setup.detach();
    QCOMPARE(f.context().callCount("switchMode"), 2);
    QVERIFY(f.context().calls().back().mode == interfaces::ResearcherMode::NONCRUNCHER);
}

void QmlResearcherSetupTests::queuedSaveIsMadeAtQuit()
{
    enum Ending { Saved, Refused, Throws, ThrowsOther };
    for (const Ending ending : {Saved, Refused, Throws, ThrowsOther}) {
        qml_test::LogCapture capture;
        Fixture f;
        f.context().m_switch_mode_result = ending == Saved;
        f.context().m_in_switch_mode = [ending] {
            if (ending == Throws) throw std::runtime_error("the core is gone");
            if (ending == ThrowsOther) throw 1;
        };
        f.open(Newcomer());

        // Another call holds the lane when the user leaves.
        std::atomic<bool> held{false};
        QVERIFY(f.runner.postSerial([&] { held = true; f.gate.wait(); }, [] {}));
        QVERIFY(qml_test::PumpUntil([&] { return held.load(); }, qml_test::WAIT_BOUND));
        f.setup.setChosenMode(Setup::NoncruncherChoice);
        f.setup.next();
        f.setup.close();
        QCOMPARE(f.context().callCount("switchMode"), 0);
        // A push from before the save does not stand for it.
        interfaces::ResearcherSnapshot other = Newcomer();
        other.email = "other@example.com";
        f.push(other);

        f.setup.detach();
        QCOMPARE(f.context().callCount("switchMode"), 1);
        const qt_test::FakeResearcherContext::Call call = f.context().calls().at(0);
        QVERIFY(call.mode == interfaces::ResearcherMode::NONCRUNCHER);
        QCOMPARE(call.email, std::string());
        QCOMPARE(capture.count("a mode that was queued at quit was not saved"), ending == Refused ? 1 : 0);
        QCOMPARE(capture.count("saving a mode queued at quit was not completed"),
                 ending == Throws || ending == ThrowsOther ? 1 : 0);

        // The lane is free again: the save is not made a second time.
        f.gate.open = true;
        QVERIFY(f.probe());
        QCOMPARE(f.context().callCount("switchMode"), 1);
        QCOMPARE(f.results.count(), 0);
        QCOMPARE(f.failures, 0);
    }

    // The solo mode keeps its email address.
    {
        Fixture f;
        f.open(Newcomer());
        f.toEmail();
        std::atomic<bool> held{false};
        QVERIFY(f.runner.postSerial([&] { held = true; f.gate.wait(); }, [] {}));
        QVERIFY(qml_test::PumpUntil([&] { return held.load(); }, qml_test::WAIT_BOUND));
        f.setup.next();
        f.setup.detach();
        QCOMPARE(f.context().callCount("switchMode"), 1);
        const qt_test::FakeResearcherContext::Call call = f.context().calls().at(0);
        QVERIFY(call.mode == interfaces::ResearcherMode::SOLO);
        QCOMPARE(call.email, EMAIL.toStdString());
    }
}
