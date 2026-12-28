// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/votingsummary.h>

#include <interfaces/voting.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/voting/votingmodel.h>

#include <QJSEngine>

#include <memory>
#include <string>

namespace {

//! VotingModel::getCurrentPollTitle's rule for an available title: cut to 80
//! characters, with '_' shown as ' '.
QString PollTitleText(const std::string& title)
{
    return QString::fromStdString(title).left(80).replace(QChar('_'), QChar(' '), Qt::CaseSensitive);
}

} // namespace

//! What a title read reads. A plain value.
struct VotingSummary::TitleResult {
    QString title;
};

VotingSummary::VotingSummary(int marker, std::chrono::milliseconds refresh_interval)
    : QObject(nullptr), m_marker(marker)
{
    m_refresh_timer.setInterval(refresh_interval);
    connect(&m_refresh_timer, &QTimer::timeout, this, &VotingSummary::postRead);
}

VotingSummary* VotingSummary::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("VotingSummary::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->votingSummary(), QJSEngine::CppOwnership);
    return &provider->votingSummary();
}

void VotingSummary::attach(VotingModel& voting, interfaces::VotingManager& voting_manager, QmlCallRunner& runner)
{
    m_voting = &voting;
    m_voting_manager = &voting_manager;
    m_runner = &runner;
    // A read posted by an earlier attach never delivers.
    m_read_in_flight = false;
    m_read_dirty = false;

    m_connections.push_back(connect(&voting, &VotingModel::newPollReceived, this, &VotingSummary::postRead));
    // Polls wait for the sync: the title is read when they become available,
    // not only by the timer a minute on, and emptied when they stop being
    // available.
    m_connections.push_back(connect(&voting, &VotingModel::availableChanged, this, &VotingSummary::postRead));
    m_refresh_timer.start();
    postRead();
}

void VotingSummary::detach()
{
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    m_refresh_timer.stop();
    ++m_epoch;
    m_voting = nullptr;
    m_voting_manager = nullptr;
    m_runner = nullptr;
    setAvailable(false);
}

void VotingSummary::postRead()
{
    if (!m_voting || !m_voting_manager || !m_runner) return;
    // Before the in-flight return, so the change shows without the read.
    setAvailable(m_voting->available());
    if (m_read_in_flight) {
        m_read_dirty = true;
        return;
    }

    // Polls wait for the sync. VotingModel::available() is GUI thread only,
    // so it is read here: while polls are unavailable the title is empty, as
    // getCurrentPollTitle returns it, and nothing is read. This check comes
    // after the in-flight one, so a change that arrives while a read is in
    // flight marks the read dirty and its re-read reaches this check.
    if (!m_voting->available()) {
        setTitle(QString());
        return;
    }

    // The manager is read directly, and getCurrentPollTitle's rule applied
    // here: the model's own pass-through reads its availability, which the
    // GUI thread writes.
    interfaces::VotingManager& manager = *m_voting_manager;
    auto result = std::make_shared<TitleResult>();
    const uint64_t epoch = m_epoch;
    if (m_runner->postSerial([&manager, result] { result->title = PollTitleText(manager.currentPollTitle()); },
                             [this, result, epoch] { deliverRead(epoch, *result); })) {
        m_read_in_flight = true;
        m_read_dirty = false;
    }
}

void VotingSummary::deliverRead(uint64_t epoch, const TitleResult& result)
{
    if (epoch != m_epoch) return;
    m_read_in_flight = false;
    // Polls that stopped being available while the read was in flight show
    // no title, whatever the read found.
    setTitle(m_voting->available() ? result.title : QString());
    if (m_read_dirty) postRead();
}

void VotingSummary::setAvailable(bool available)
{
    if (available == m_available) return;
    m_available = available;
    emit availableChanged();
}

void VotingSummary::setTitle(const QString& title)
{
    if (title == m_current_poll_title) return;
    m_current_poll_title = title;
    emit currentPollTitleChanged();
}
