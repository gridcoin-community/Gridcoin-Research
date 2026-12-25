// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/pollsadapter.h>

#include <interfaces/voting.h>
#include <qt/guilog.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/voting/votingmodel.h>
#include <util.h> /* for GetAdjustedTime */

#include <QCoreApplication>
#include <QDateTime>
#include <QJSEngine>

#include <exception>
#include <memory>
#include <utility>

namespace {

//! A text of the Widgets main window's notices, in its translation.
QString NoticeText(const char* text)
{
    return QCoreApplication::translate("BitcoinGUI", text);
}

} // namespace

//! What a read of the polls brings. A plain value.
struct PollsAdapter::ReadResult {
    std::vector<PollRow> rows;
    bool failed{false};
};

PollsAdapter::PollsAdapter(int marker, std::chrono::milliseconds tick_interval)
    : QObject(nullptr),
      m_marker(marker),
      m_clock([] { return QDateTime::currentSecsSinceEpoch(); }),
      m_active(interfaces::ACTIVE),
      m_completed(interfaces::FINISHED)
{
    m_tick_timer.setInterval(tick_interval);
    connect(&m_tick_timer, &QTimer::timeout, this, &PollsAdapter::tick);
    for (List* list : {&m_active, &m_completed}) {
        list->view.setSourceModel(&list->model);
        list->view.setFilterRole(PollListModel::TitleRole);
        list->view.setFilterCaseSensitivity(Qt::CaseInsensitive);
        list->view.setSortCaseSensitivity(Qt::CaseInsensitive);
    }
    applySort();
}

PollsAdapter* PollsAdapter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("PollsAdapter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->polls(), QJSEngine::CppOwnership);
    return &provider->polls();
}

void PollsAdapter::attach(VotingModel& voting, interfaces::VotingManager& voting_manager, QmlCallRunner& runner,
                          std::function<bool(const std::string&)> is_disconnect)
{
    m_voting = &voting;
    m_options = &voting.getOptionsModel();
    m_voting_manager = &voting_manager;
    m_runner = &runner;
    m_is_disconnect = std::move(is_disconnect);
    // A read posted by an earlier attach never delivers.
    ++m_epoch;
    m_name_after_read = false;
    for (List* list : {&m_active, &m_completed}) {
        list->in_flight = false;
        list->dirty = false;
        empty(*list);
    }
    emit busyChanged();

    m_connections.push_back(connect(&voting, &VotingModel::availableChanged, this, &PollsAdapter::onAvailableChanged));
    m_connections.push_back(connect(&voting, &VotingModel::newPollReceived, this, &PollsAdapter::onNewPoll));
    m_connections.push_back(connect(&voting, &VotingModel::newVoteReceived, this, &PollsAdapter::onNewVote));
    m_tick_timer.start();
    onAvailableChanged();
}

void PollsAdapter::detach()
{
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    m_tick_timer.stop();
    ++m_epoch;
    m_voting = nullptr;
    m_options = nullptr;
    m_voting_manager = nullptr;
    m_runner = nullptr;
}

void PollsAdapter::refresh()
{
    postRead(m_completed_shown ? m_completed : m_active);
}

void PollsAdapter::chooseSort(int column)
{
    if (column < 0 || column >= PollListModel::ColumnCount) return;
    m_sort_ascending = column == m_sort_column ? !m_sort_ascending : true;
    m_sort_column = column;
    applySort();
    emit sortChanged();
}

QVariantMap PollsAdapter::snapshot(const QString& id) const
{
    // The list on the page first: for a while both can have a poll that ended,
    // and its card must open what it shows.
    const PollListModel& shown = m_completed_shown ? m_completed.model : m_active.model;
    const PollListModel& other = m_completed_shown ? m_active.model : m_completed.model;
    const QVariantMap poll = shown.snapshot(id);
    return poll.isEmpty() ? other.snapshot(id) : poll;
}

void PollsAdapter::tick()
{
    m_active.model.setNow(m_clock());
    m_completed.model.setNow(m_clock());
    // Judged now as well as at the delivery: a read can take minutes, or fail,
    // and a poll that is held already need not wait for it.
    nameExpiring();
    m_name_after_read = true;
    readActive();
}

void PollsAdapter::setClock(std::function<qint64()> clock)
{
    m_clock = std::move(clock);
}

void PollsAdapter::setCompletedShown(bool shown)
{
    if (shown == m_completed_shown) return;
    m_completed_shown = shown;
    emit completedShownChanged();
    emit busyChanged();
}

void PollsAdapter::setSearchText(const QString& text)
{
    if (text == m_search_text) return;
    m_search_text = text;
    m_active.view.setFilterFixedString(text);
    m_completed.view.setFilterFixedString(text);
    emit searchTextChanged();
}

void PollsAdapter::onAvailableChanged()
{
    if (!m_voting) return;
    const bool available = m_voting->available();
    if (!available) {
        empty(m_active);
        empty(m_completed);
    }
    if (available != m_available) {
        m_available = available;
        emit availableChanged();
    }
    if (available) readActive();
}

void PollsAdapter::onNewPoll()
{
    if (!m_options->getDisablePollNotifications()) {
        emit notice(NoticeText("New Poll"), NoticeText("A new poll is available. Open Gridcoin to vote."));
    }
    readActive();
}

void PollsAdapter::nameExpiring()
{
    // While notices are disabled no poll counts as named, so enabling them
    // again still names it.
    if (!m_voting || !m_voting->available() || m_options->getDisablePollNotifications()) return;
    const QStringList titles =
        m_active.model.nameExpiring(GetAdjustedTime(), m_options->getPollExpireNotification(), m_named);
    if (titles.isEmpty()) return;
    emit notice(NoticeText("Poll(s) about to expire"),
                NoticeText("The following poll(s) are about to expire:\n") + titles.join(QLatin1Char('\n')) +
                    QLatin1Char('\n') + NoticeText("Open Gridcoin to vote."));
}

void PollsAdapter::onNewVote(const QString& id)
{
    for (List* list : {&m_active, &m_completed}) {
        list->model.markStale(id);
        // The read in flight may have counted the votes before this one.
        if (list->in_flight) list->voted.insert(id);
    }
    readActive();
}

void PollsAdapter::postRead(List& list)
{
    if (!m_voting || !m_voting_manager || !m_runner) return;
    if (list.in_flight) {
        list.dirty = true;
        return;
    }
    list.dirty = false;
    // Polls wait for the sync. VotingModel::available() is GUI thread only, so
    // it is read here and again at the delivery.
    if (!m_voting->available()) return;

    interfaces::VotingManager& manager = *m_voting_manager;
    auto result = std::make_shared<ReadResult>();
    const uint64_t epoch = m_epoch;
    list.voted.clear();
    if (m_runner->postPooled(
            [&manager, flags = list.flags, result, is_disconnect = m_is_disconnect] {
                try {
                    for (const interfaces::PollTableItem& item : manager.buildPollTable(flags)) {
                        result->rows.push_back(PollRow::From(item));
                    }
                } catch (const std::exception& e) {
                    // The runner answers a lost connection. After any other
                    // failure the page keeps its polls and the next trigger
                    // reads again, as in Widgets.
                    if (is_disconnect && is_disconnect(e.what())) throw;
                    GUILogPrintf("Polls: reading the polls failed: %s", e.what());
                    result->failed = true;
                } catch (...) {
                    GUILogPrintf("Polls: reading the polls failed with an unknown exception");
                    result->failed = true;
                }
            },
            [this, &list, epoch, result] { deliverRead(list, epoch, *result); })) {
        list.in_flight = true;
        emit busyChanged();
    }
}

void PollsAdapter::deliverRead(List& list, uint64_t epoch, const ReadResult& result)
{
    if (epoch != m_epoch) return;
    list.in_flight = false;
    // Polls that stopped being available while the read was in flight are not
    // shown, whatever the read found.
    if (!result.failed && m_voting->available()) {
        list.model.setNow(m_clock());
        list.model.merge(result.rows, list.voted);
        list.read = true;
        emit countsChanged();
        if (&list == &m_active && m_name_after_read) {
            // The read the timer asked for may be the next one.
            m_name_after_read = list.dirty;
            nameExpiring();
        }
    }
    if (list.dirty) postRead(list);
    emit busyChanged();
}

void PollsAdapter::empty(List& list)
{
    list.model.merge({}, {});
    list.read = false;
    emit countsChanged();
}

void PollsAdapter::applySort()
{
    for (List* list : {&m_active, &m_completed}) {
        list->view.setSortRole(PollListModel::SortRole + m_sort_column);
        list->view.sort(0, m_sort_ascending ? Qt::AscendingOrder : Qt::DescendingOrder);
    }
}
