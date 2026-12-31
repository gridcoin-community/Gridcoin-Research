// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/researchersetup.h>

#include <interfaces/researcher.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/researcher/researchermodel.h>
#include <util.h> /* for LogPrintf */

#include <QCoreApplication>
#include <QJSEngine>

#include <atomic>
#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace {

QString NotInSyncText()
{
    return QCoreApplication::translate("QObject", "The wallet must be in sync to manage beacons. Please wait "
                                                  "for synchronization to complete before using the researcher "
                                                  "and beacon configuration wizard.");
}

//! The pages this module has a view for.
bool PageExists(ResearcherSetup::Page page)
{
    switch (page) {
    case ResearcherSetup::ModePage:
    case ResearcherSetup::ModeDetailPage:
    case ResearcherSetup::NoncruncherPage:
        return true;
    case ResearcherSetup::EmailPage:
    case ResearcherSetup::ProjectsPage:
    case ResearcherSetup::BeaconPage:
    case ResearcherSetup::AuthPage:
    case ResearcherSetup::SummaryPage:
    case ResearcherSetup::PoolPage:
    case ResearcherSetup::PoolSummaryPage:
    case ResearcherSetup::ProofPage:
        return false;
    }
    return false;
}

//! The pages that end the setup.
bool FinalPage(ResearcherSetup::Page page)
{
    return page == ResearcherSetup::SummaryPage || page == ResearcherSetup::PoolSummaryPage ||
           page == ResearcherSetup::NoncruncherPage;
}

} // namespace

//! A mode the user chose, on its way to the core.
struct ResearcherSetup::Save {
    interfaces::ResearcherMode mode;
    std::string email;
    //! Set by the one that makes the call: the lane, or detach() for a save the
    //! lane never started.
    std::atomic<bool> claimed{false};
    bool saved{false};

    Save(interfaces::ResearcherMode mode_in, std::string email_in) : mode(mode_in), email(std::move(email_in)) {}
};

ResearcherSetup::StartState ResearcherSetup::StateOf(const ResearcherModel& researcher)
{
    StartState state;
    state.noncruncher = researcher.configuredForNoncruncherMode();
    state.pool_mode = researcher.detectedPoolMode();
    state.split_cpid = researcher.hasSplitCpid();
    state.renewable_beacon = researcher.hasRenewableBeacon();
    state.action_needed = researcher.actionNeeded();
    state.eligible_projects = researcher.hasEligibleProjects();
    state.pool_projects = researcher.hasPoolProjects();
    return state;
}

ResearcherSetup::Page ResearcherSetup::StartPage(const StartState& state)
{
    if (state.noncruncher) return NoncruncherPage;
    if (state.pool_mode) return PoolSummaryPage;
    // A split CPID also needs action, but its warning is on the summary, and
    // it matters more than renewing the beacon.
    if (state.split_cpid) return SummaryPage;
    if (state.renewable_beacon) return BeaconPage;
    if (!state.action_needed) return SummaryPage;
    return ModePage;
}

ResearcherSetup::Page ResearcherSetup::NextPage(Page page, Choice choice)
{
    if (page != ModePage && page != ModeDetailPage) return page;
    switch (choice) {
    case SoloChoice:
        return EmailPage;
    case PoolChoice:
        return PoolPage;
    case NoncruncherChoice:
        return NoncruncherPage;
    case NoChoice:
        return ModePage;
    }
    return ModePage;
}

ResearcherSetup::Choice ResearcherSetup::PreselectedChoice(const StartState& state)
{
    if (state.noncruncher) return NoncruncherChoice;
    if (state.eligible_projects) return SoloChoice;
    if (state.pool_projects) return PoolChoice;
    return NoChoice;
}

bool ResearcherSetup::modeAvailable(Choice choice)
{
    return choice != NoChoice && PageExists(NextPage(ModePage, choice));
}

ResearcherSetup::ResearcherSetup(int marker, ShellAdapter& shell)
    : QObject(nullptr), m_marker(marker), m_shell(shell)
{
}

ResearcherSetup::~ResearcherSetup() = default;

ResearcherSetup* ResearcherSetup::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("ResearcherSetup::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->researcherSetup(), QJSEngine::CppOwnership);
    return &provider->researcherSetup();
}

void ResearcherSetup::attach(ResearcherModel& researcher, interfaces::ResearcherContext& context, QmlCallRunner& runner)
{
    m_researcher = &researcher;
    m_context = &context;
    m_runner = &runner;
}

void ResearcherSetup::detach()
{
    // The runner is drained, so no serial call runs. A save it never started is
    // made here, or the user's choice would be lost at quit without a word. Only
    // the last one counts: it replaces the ones before it. One that started is
    // not made again, also when it threw.
    if (m_context && m_save && !m_save->claimed.exchange(true)) {
        try {
            if (!m_context->switchMode(m_save->mode, m_save->email)) {
                LogPrintf("WARN: ResearcherSetup: a mode that was queued at quit was not saved");
            }
        } catch (const std::exception& e) {
            LogPrintf("WARN: ResearcherSetup: saving a mode queued at quit was not completed: %s", e.what());
        } catch (...) {
            LogPrintf("WARN: ResearcherSetup: saving a mode queued at quit was not completed");
        }
    }
    m_save.reset();
    ++m_epoch;
    m_open = false;
    m_researcher = nullptr;
    m_context = nullptr;
    m_runner = nullptr;
}

void ResearcherSetup::requestOpen()
{
    if (!attached() || m_shell.quitRequested()) return;
    if (m_open) {
        emit openRequested();
        return;
    }
    if (m_researcher->outOfSync()) {
        emit notInSync(QCoreApplication::translate("QObject", "Wallet Not In Sync"), NotInSyncText());
        return;
    }

    // No call was made yet, so the model's state is as good as any.
    const StartState state = StateOf(*m_researcher);
    const Page start = StartPage(state);
    m_open = true;
    m_page = PageExists(start) ? start : ModePage;
    m_history.clear();
    m_choice = PreselectedChoice(state);
    if (!modeAvailable(m_choice)) m_choice = NoChoice;
    m_error.clear();
    m_saved = m_page == NoncruncherPage;
    m_busy = false;
    emit viewChanged();
    emit changed();
    emit openRequested();
}

void ResearcherSetup::close()
{
    if (!m_open) return;
    m_open = false;
    ++m_epoch;
}

void ResearcherSetup::enter(Page page)
{
    if (FinalPage(page)) {
        m_history.clear();
    } else {
        m_history.push_back(m_page);
    }
    m_page = page;
    m_error.clear();
    m_saved = false;
}

void ResearcherSetup::back()
{
    if (!canGoBack()) return;
    m_page = m_history.back();
    m_history.pop_back();
    m_error.clear();
    emit viewChanged();
    emit changed();
}

void ResearcherSetup::next()
{
    if (!canContinue()) return;
    switch (m_page) {
    case ModePage:
    case ModeDetailPage:
        enter(NextPage(m_page, m_choice));
        // Staking only has nothing to ask, so its page saves the mode at once.
        if (m_page == NoncruncherPage) post();
        emit viewChanged();
        emit changed();
        return;
    default:
        return;
    }
}

void ResearcherSetup::startOver()
{
    if (!canStartOver()) return;
    m_history.clear();
    m_page = ModePage;
    m_error.clear();
    m_saved = false;
    emit viewChanged();
    emit changed();
}

void ResearcherSetup::showModeDetail()
{
    if (!m_open || m_busy || m_page != ModePage) return;
    enter(ModeDetailPage);
    emit viewChanged();
    emit changed();
}

void ResearcherSetup::setChosenMode(Choice choice)
{
    if (m_busy || choice == m_choice) return;
    if (choice != NoChoice && !modeAvailable(choice)) return;
    m_choice = choice;
    emit changed();
}

QString ResearcherSetup::unavailableText() const
{
    return QCoreApplication::translate("ResearcherSetup", "Solo and pool setup are not available here yet.");
}

bool ResearcherSetup::canGoBack() const
{
    return m_open && !m_busy && !m_history.empty();
}

bool ResearcherSetup::canContinue() const
{
    if (!m_open || m_busy) return false;
    switch (m_page) {
    case ModePage:
    case ModeDetailPage:
        return m_choice != NoChoice;
    default:
        return false;
    }
}

bool ResearcherSetup::canStartOver() const
{
    return m_open && !m_busy && m_page != ModePage;
}

void ResearcherSetup::post()
{
    m_error.clear();
    m_busy = true;

    // The closure keeps the interface and the save, not this adapter.
    interfaces::ResearcherContext& context = *m_context;
    auto save = std::make_shared<Save>(interfaces::ResearcherMode::NONCRUNCHER, std::string());
    m_save = save;
    auto call = [&context, save] {
        if (!save->claimed.exchange(true)) save->saved = context.switchMode(save->mode, save->email);
    };
    const bool posted = m_runner->postSerial(std::move(call),
                                             [this, save, epoch = m_epoch] { deliver(save->saved, epoch); });
    // Refused only once the runner is closed, at quit.
    if (!posted) m_busy = false;
    emit changed();
}

void ResearcherSetup::deliver(bool saved, quint64 epoch)
{
    if (!attached()) return;
    // The rest of the front end shows the change with the next push.
    m_researcher->requestUpdate();
    if (epoch != m_epoch) {
        if (!saved) {
            emit resultAfterClose(QCoreApplication::translate("ResearcherWizard", "Researcher Configuration"),
                                  saveError());
        }
        return;
    }

    m_busy = false;
    if (!saved) {
        m_error = saveError();
        emit changed();
        return;
    }

    // The page is the one the user's choice led to, whatever mode an older
    // push still shows.
    m_saved = true;
    emit viewChanged();
    emit changed();
}

QString ResearcherSetup::saveError()
{
    return QCoreApplication::translate("ResearcherSetup",
                                       "An error occurred while saving the staking-only mode to the "
                                       "configuration file. Please see debug.log for details.");
}
