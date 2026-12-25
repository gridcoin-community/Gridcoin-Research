// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/researchersetup.h>

#include <interfaces/researcher.h>
#include <qt/guilog.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/researcher/projecttablemodel.h>
#include <qt/researcher/researchermodel.h>
#include <util.h> /* for LogPrintf */

#include <QCoreApplication>
#include <QIdentityProxyModel>
#include <QJSEngine>
#include <QModelIndex>
#include <QRegularExpression>
#include <QVariant>

#include <atomic>
#include <exception>
#include <utility>

namespace {

//! ResearcherModel's mask strings, as ResearcherSummary shows them.
const QString CPID_MASK(32, QLatin1Char('#'));
const QString MAGNITUDE_MASK(QStringLiteral("#"));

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
    case ResearcherSetup::EmailPage:
    case ResearcherSetup::ProjectsPage:
    case ResearcherSetup::NoncruncherPage:
        return true;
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

//! Reads the researcher's configuration again. As ResearcherModel does, a
//! failure is no reason to stop; a lost connection is left to the runner.
void ReloadAndCarryOn(interfaces::ResearcherContext& context,
                      const std::function<bool(const std::string&)>& is_disconnect)
{
    try {
        context.reload();
    } catch (const std::exception& e) {
        if (is_disconnect && is_disconnect(e.what())) throw;
        GUILogPrintf("ResearcherSetup: the reload threw: %s", e.what());
    } catch (...) {
        GUILogPrintf("ResearcherSetup: the reload threw a non-standard exception");
    }
}

} // namespace

//! A mode the user chose, on its way to the core.
struct ResearcherSetup::Save {
    interfaces::ResearcherMode mode;
    std::string email;
    //! Set by the one that makes the call: the lane, or detach() for a save the
    //! lane never started.
    std::atomic<bool> claimed{false};
    //! GUI thread: the call has returned, and the model does not show it yet.
    bool delivered{false};

    Save(interfaces::ResearcherMode mode_in, std::string email_in) : mode(mode_in), email(std::move(email_in)) {}
};

struct ResearcherSetup::StateRead {
    //! What switchMode() returned; true for a job without one.
    bool saved{true};
    interfaces::ResearcherSnapshot snapshot;

    //! Whether the model shows what the core reported, as far as the start of
    //! the wizard depends on it.
    bool shownBy(const ResearcherModel& model) const
    {
        return model.email() == QString::fromStdString(snapshot.email) &&
               model.configuredForNoncruncherMode() == snapshot.configured_for_noncruncher_mode &&
               model.detectedPoolMode() == snapshot.detected_pool_mode &&
               model.hasEligibleProjects() == snapshot.has_eligible_projects &&
               model.hasPoolProjects() == snapshot.has_pool_projects;
    }
};

//! The project table with its CPID and magnitude cells masked on demand.
class ResearcherSetup::MaskedProjects : public QIdentityProxyModel
{
public:
    QVariant data(const QModelIndex& index, int role) const override
    {
        const QVariant value = QIdentityProxyModel::data(index, role);
        if (!m_masked || role != Qt::DisplayRole) return value;
        if (index.column() == ProjectTableModel::Cpid && !value.toString().isEmpty()) return CPID_MASK;
        if (index.column() == ProjectTableModel::Magnitude) return MAGNITUDE_MASK;
        return value;
    }

    void setMasked(bool masked)
    {
        if (masked == m_masked) return;
        m_masked = masked;
        if (rowCount() == 0) return;
        emit dataChanged(index(0, 0), index(rowCount() - 1, columnCount() - 1), {Qt::DisplayRole});
    }

private:
    bool m_masked{false};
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

//! The choice that leads to `mode`.
static ResearcherSetup::Choice ChoiceOf(interfaces::ResearcherMode mode)
{
    switch (mode) {
    case interfaces::ResearcherMode::SOLO:
        return ResearcherSetup::SoloChoice;
    case interfaces::ResearcherMode::POOL:
        return ResearcherSetup::PoolChoice;
    case interfaces::ResearcherMode::NONCRUNCHER:
        return ResearcherSetup::NoncruncherChoice;
    }
    return ResearcherSetup::NoChoice;
}

bool ResearcherSetup::modeAvailable(Choice choice)
{
    return choice != NoChoice && PageExists(NextPage(ModePage, choice));
}

bool ResearcherSetup::EmailAccepted(const QString& email)
{
    // The pattern of the BOINC server, as the Widgets email page has it.
    static const QRegularExpression pattern(
        QRegularExpression::anchoredPattern(QStringLiteral("([^@]+)@([^@\\.]+)\\.([^@]{2,})")));
    return pattern.match(email).hasMatch();
}

ResearcherSetup::ResearcherSetup(int marker, ShellAdapter& shell)
    : QObject(nullptr), m_marker(marker), m_shell(shell), m_projects(std::make_unique<MaskedProjects>())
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

void ResearcherSetup::attach(ResearcherModel& researcher, interfaces::ResearcherContext& context,
                             OptionsModel* options, QmlCallRunner& runner,
                             std::function<bool(const std::string&)> is_disconnect)
{
    m_researcher = &researcher;
    m_context = &context;
    m_runner = &runner;
    m_is_disconnect = std::move(is_disconnect);
    m_reading = false;
    if (!m_table) {
        // Rows only, never refresh(): no ResearcherModel.
        m_table = std::make_unique<ProjectTableModel>(nullptr, false);
        m_projects->setSourceModel(m_table.get());
    }

    m_connections.push_back(connect(&researcher, &ResearcherModel::researcherChanged, this, &ResearcherSetup::onPushed));
    if (options) {
        m_connections.push_back(
            connect(options, &OptionsModel::MaskValuesChanged, this, &ResearcherSetup::onMaskValuesChanged));
    }
    m_masked = options && options->getMaskValues();
    m_projects->setMasked(m_masked);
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
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    ++m_epoch;
    m_open = false;
    m_read_again = false;
    m_researcher = nullptr;
    m_context = nullptr;
    m_runner = nullptr;
    m_is_disconnect = nullptr;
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

    // The model shows a mode saved here only with a later push. Until then the
    // wizard starts over, with the choice and the email of that save.
    const StartState state = StateOf(*m_researcher);
    const Page start = m_save ? ModePage : StartPage(state);
    m_open = true;
    m_page = PageExists(start) ? start : ModePage;
    m_history.clear();
    m_choice = m_save ? ChoiceOf(m_save->mode) : PreselectedChoice(state);
    if (!modeAvailable(m_choice)) m_choice = NoChoice;
    m_email = m_save ? QString::fromStdString(m_save->email) : m_researcher->email();
    m_error.clear();
    m_boinc_missing = false;
    m_saved = m_page == NoncruncherPage;
    m_busy = false;
    m_loading = false;
    m_eligible = m_researcher->hasEligibleProjects();
    m_cpid = m_researcher->formatCpid();
    m_boinc_path = m_researcher->formatBoincPath();
    m_table->setRows({});
    emit viewChanged();
    emit changed();
    emit openRequested();
}

void ResearcherSetup::close()
{
    if (!m_open) return;
    m_open = false;
    m_read_again = false;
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
    m_boinc_missing = false;
    m_saved = false;
}

void ResearcherSetup::back()
{
    if (!canGoBack()) return;
    m_page = m_history.back();
    m_history.pop_back();
    m_error.clear();
    m_boinc_missing = false;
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
        if (m_page == NoncruncherPage) post(Step::SaveNoncruncher);
        emit viewChanged();
        emit changed();
        return;
    case EmailPage:
        post(Step::SaveSolo);
        return;
    case ProjectsPage:
        post(Step::Check);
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
    m_boinc_missing = false;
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

void ResearcherSetup::refresh()
{
    if (!m_open || m_busy || m_page != ProjectsPage) return;
    post(Step::Reload);
}

void ResearcherSetup::sortProjects(int column)
{
    if (!m_table) return;
    const bool reversed = column == m_sort_column && m_sort_order == Qt::AscendingOrder;
    m_sort_column = column;
    m_sort_order = reversed ? Qt::DescendingOrder : Qt::AscendingOrder;
    m_table->sort(m_sort_column, m_sort_order);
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
    return QCoreApplication::translate("ResearcherSetup", "Pool setup is not available here yet.");
}

void ResearcherSetup::setEmail(const QString& email)
{
    if (m_busy || email == m_email) return;
    m_email = email;
    emit changed();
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
    case EmailPage:
        return EmailAccepted(m_email);
    case ProjectsPage:
        return m_eligible && !m_boinc_missing;
    default:
        return false;
    }
}

bool ResearcherSetup::canStartOver() const
{
    return m_open && !m_busy && m_page != ModePage;
}

QString ResearcherSetup::cpid() const
{
    return m_masked ? CPID_MASK : m_cpid;
}

QAbstractItemModel* ResearcherSetup::projects() const
{
    return m_projects.get();
}

void ResearcherSetup::post(Step step)
{
    m_error.clear();
    m_busy = true;

    // The closure keeps the interface, the save and the read, not this adapter.
    interfaces::ResearcherContext& context = *m_context;
    auto read = std::make_shared<StateRead>();
    std::shared_ptr<Save> save;
    if (step == Step::SaveSolo) {
        save = std::make_shared<Save>(interfaces::ResearcherMode::SOLO, m_email.toStdString());
    } else if (step == Step::SaveNoncruncher) {
        save = std::make_shared<Save>(interfaces::ResearcherMode::NONCRUNCHER, std::string());
    }
    if (save) m_save = save;
    auto call = [&context, read, save, step, is_disconnect = m_is_disconnect] {
        if (save && !save->claimed.exchange(true)) read->saved = context.switchMode(save->mode, save->email);
        // switchMode() returns early for the email it has already, so the
        // projects are read again by a reload of their own.
        if (step == Step::SaveSolo || step == Step::Reload) ReloadAndCarryOn(context, is_disconnect);
        read->snapshot = context.snapshot();
    };
    const bool posted = m_runner->postSerial(std::move(call), [this, read, save, step, epoch = m_epoch] {
        // A save replaced by a later one says nothing about the present mode.
        if (save && save == m_save) {
            if (!read->saved || read->shownBy(*m_researcher)) {
                m_save.reset();
            } else {
                m_save->delivered = true;
            }
        }
        deliver(step, *read, epoch);
    });
    // Refused only once the runner is closed, at quit.
    if (!posted) m_busy = false;
    emit changed();
}

void ResearcherSetup::deliver(Step step, const StateRead& read, quint64 epoch)
{
    if (!attached()) return;
    // The rest of the front end shows the change with the next push.
    if (step != Step::Check) m_researcher->requestUpdate();
    if (epoch != m_epoch) {
        if (!read.saved) {
            emit resultAfterClose(QCoreApplication::translate("ResearcherWizard", "Researcher Configuration"),
                                  saveError(step));
        }
        return;
    }

    const interfaces::ResearcherSnapshot& snapshot = read.snapshot;
    m_busy = false;
    m_eligible = snapshot.has_eligible_projects;
    m_cpid = QString::fromStdString(snapshot.cpid);
    m_boinc_path = QString::fromStdString(snapshot.boinc_data_dir);

    if (!read.saved) {
        m_error = saveError(step);
        emit changed();
        return;
    }

    bool complete = false;
    switch (step) {
    case Step::SaveSolo:
        enter(ProjectsPage);
        [[fallthrough]];
    case Step::Reload:
        // A user without BOINC would see a table of projects that are all not
        // attached. With an eligible project the folder does not matter.
        m_boinc_missing = snapshot.boinc_data_dir.empty() && !snapshot.has_eligible_projects &&
                          !snapshot.configured_for_noncruncher_mode;
        if (!m_boinc_missing) readProjects();
        break;
    case Step::SaveNoncruncher:
        // The page is the one the user's choice led to, whatever mode an older
        // push still shows.
        m_saved = true;
        break;
    case Step::Check:
        complete = snapshot.has_eligible_projects && !snapshot.out_of_sync;
        if (snapshot.out_of_sync) m_error = NotInSyncText();
        break;
    }
    emit viewChanged();
    emit changed();
    if (complete) emit finished();
}

void ResearcherSetup::readProjects()
{
    m_loading = true;
    if (m_reading) {
        m_read_again = true;
        return;
    }
    m_reading = true;

    // On the pooled lane: the read can be slow and must not hold up the
    // serial one.
    interfaces::ResearcherContext& context = *m_context;
    auto rows = std::make_shared<std::vector<interfaces::ResearcherProjectRow>>();
    const bool posted = m_runner->postPooled([&context, rows] { *rows = context.projects(/*extended=*/false); },
                                             [this, rows, epoch = m_epoch] { deliverProjects(*rows, epoch); });
    if (!posted) {
        m_reading = false;
        m_loading = false;
    }
}

void ResearcherSetup::deliverProjects(const std::vector<interfaces::ResearcherProjectRow>& rows, quint64 epoch)
{
    m_reading = false;
    if (!attached()) return;
    if (m_read_again) {
        // These rows are older than the last request.
        m_read_again = false;
        readProjects();
        return;
    }
    if (epoch != m_epoch) return;

    std::vector<ProjectRow> table;
    table.reserve(rows.size());
    for (const auto& row : rows) table.push_back(ResearcherModel::mapProjectRow(row));
    m_loading = false;
    m_table->setRows(std::move(table));
    emit changed();
}

void ResearcherSetup::onPushed()
{
    if (m_save && m_save->delivered) m_save.reset();

    // While a call runs the push may be older than the call; the read after it
    // brings the state.
    if (!m_open || m_busy) return;
    const bool eligible = m_researcher->hasEligibleProjects();
    const QString cpid = m_researcher->formatCpid();
    const QString boinc_path = m_researcher->formatBoincPath();
    if (eligible == m_eligible && cpid == m_cpid && boinc_path == m_boinc_path) return;
    m_eligible = eligible;
    m_cpid = cpid;
    m_boinc_path = boinc_path;
    emit changed();
}

void ResearcherSetup::onMaskValuesChanged(bool masked)
{
    m_masked = masked;
    m_projects->setMasked(masked);
    emit changed();
}

QString ResearcherSetup::saveError(Step step)
{
    if (step == Step::SaveSolo) {
        return QCoreApplication::translate("ResearcherWizardProjectsPage",
                                           "An error occurred while saving the email address to the "
                                           "configuration file. Please see debug.log for details.");
    }
    return QCoreApplication::translate("ResearcherSetup",
                                       "An error occurred while saving the staking-only mode to the "
                                       "configuration file. Please see debug.log for details.");
}
