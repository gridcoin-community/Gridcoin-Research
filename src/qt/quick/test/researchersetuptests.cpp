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

#include <QSignalSpy>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <exception>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

using Setup = ResearcherSetup;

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
    QSignalSpy results{&setup, &Setup::resultAfterClose};

    Fixture()
    {
        setup.attach(harness.researcher, harness.researcher_context, runner);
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

    bool idle()
    {
        return qml_test::PumpUntil([this] { return !setup.busy(); }, qml_test::WAIT_BOUND);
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
    for (const Setup::Choice choice : {Setup::SoloChoice, Setup::PoolChoice}) {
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
    QCOMPARE(opened(staker_with_cpid), Setup::NoncruncherChoice);
    // Solo and pool cannot be chosen yet, so they are not preselected either.
    QCOMPARE(opened(Cruncher()), Setup::NoChoice);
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
    for (const bool saved : {false, true}) {
        Fixture f;
        f.context().m_switch_mode_result = saved;
        f.context().m_in_switch_mode = [&f] { f.gate.wait(); };
        f.open(Newcomer());
        f.setup.setChosenMode(Setup::NoncruncherChoice);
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
            QVERIFY(f.results.at(0).at(1).toString().contains(QStringLiteral("staking-only mode")));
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
        f.open(Newcomer());
        f.setup.setChosenMode(Setup::NoncruncherChoice);
        f.setup.next();
        QVERIFY(qml_test::PumpUntil([&] { return f.context().callCount("switchMode") == 1; }, qml_test::WAIT_BOUND));

        // The wizard is open again when the first one's save ends.
        f.setup.close();
        f.setup.requestOpen();
        QCOMPARE(f.setup.page(), Setup::ModePage);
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
    QVERIFY(f.idle());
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
    QVERIFY(f.idle());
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
}
