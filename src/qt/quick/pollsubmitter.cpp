// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/pollsubmitter.h>

#include <interfaces/voting.h>
#include <interfaces/wallet.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/voting/votingmodel.h>

#include <QCoreApplication>
#include <QJSEngine>
#include <QMetaObject>

#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace {

QString UnavailableText()
{
    return QCoreApplication::translate("VotingPage", "Polls and voting are available once the wallet is synced.");
}

QString BusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

} // namespace

PollSubmitter::PollSubmitter(int marker, WalletOpGate& gate)
    : QObject(nullptr), m_marker(marker), m_gate(gate)
{
    // The window was closed while the gate still read the lock state, which
    // cannot be cancelled: the prompt it now asks for is. Queued, as in
    // SettingsAdapter, so that every handler of the signal has run.
    connect(
        &m_gate, &WalletOpGate::unlockRequested, this,
        [this](quint64 gate_id) {
            if (m_request && m_request->window_closed && m_request->gate_id == gate_id) m_gate.cancelUnlock(gate_id);
        },
        Qt::QueuedConnection);
}

PollSubmitter* PollSubmitter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("PollSubmitter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->pollActions(), QJSEngine::CppOwnership);
    return &provider->pollActions();
}

void PollSubmitter::attach(VotingModel& voting, interfaces::VotingManager& voting_manager)
{
    m_voting = &voting;
    m_voting_manager = &voting_manager;
}

void PollSubmitter::detach()
{
    ++m_epoch;
    m_voting = nullptr;
    m_voting_manager = nullptr;
    if (!m_request) return;
    m_request.reset();
    emit requestChanged();
}

quint64 PollSubmitter::vote(const QString& poll_id, const QString& title, const QList<int>& choices)
{
    if (!attached() || choices.isEmpty()) return 0;
    Request request;
    for (const int choice : choices) {
        if (choice < 0 || choice > std::numeric_limits<uint8_t>::max()) return 0;
        request.choices.push_back(static_cast<uint8_t>(choice));
    }

    const quint64 id = ++m_next_id;
    // VotingModel::available() is GUI thread only, so it is read here and
    // again before the send.
    if (!m_voting->available()) {
        refuse(id, Failed, UnavailableText());
        return id;
    }
    if (m_request) {
        refuse(id, Busy, BusyText());
        return id;
    }
    // Neither callback runs before begin() has returned.
    request.gate_id = m_gate.begin(
        CapabilityKind::Contract, [this](quint64 gate_id) { onGranted(gate_id); },
        [this](quint64 gate_id, WalletOpGate::Result) {
            if (m_request && m_request->gate_id == gate_id) finish(Aborted, QString(), QString());
        });
    if (request.gate_id == 0) {
        refuse(id, Busy, BusyText());
        return id;
    }
    request.id = id;
    request.poll_id = poll_id;
    request.title = title;
    m_request = std::move(request);
    emit requestChanged();
    return id;
}

void PollSubmitter::windowClosed(quint64 id)
{
    if (!m_request || m_request->id != id) return;
    m_request->window_closed = true;
    if (m_request->in_flight) return;
    // With the prompt open this ends the request before it returns; with a
    // passphrase being checked, once the check has returned. While the lock
    // state is read it does nothing, and the request ends at the prompt or, for
    // a wallet that needs no passphrase, in onGranted().
    m_gate.cancelUnlock(m_request->gate_id);
}

void PollSubmitter::onGranted(quint64 gate_id)
{
    if (!m_request || m_request->gate_id != gate_id) {
        m_gate.end(gate_id);
        return;
    }
    if (m_request->window_closed) {
        finish(Aborted, QString(), QString());
        return;
    }
    // The sync can be lost while the prompt is open.
    if (!m_voting->available()) {
        finish(Failed, UnavailableText(), QString());
        return;
    }

    interfaces::VotingManager& manager = *m_voting_manager;
    auto result = std::make_shared<interfaces::VotingSubmitResult>();
    const quint64 id = m_request->id;
    // Refused only by a runner that was closed at quit.
    if (!m_gate.post(
            gate_id,
            [&manager, poll_id = m_request->poll_id.toStdString(), choices = m_request->choices,
             result](interfaces::Wallet&) { *result = manager.submitVote(poll_id, choices); },
            [this, id, result] { deliverResult(id, *result); })) {
        finish(Aborted, QString(), QString());
        return;
    }
    m_request->in_flight = true;
}

void PollSubmitter::deliverResult(quint64 id, const interfaces::VotingSubmitResult& result)
{
    if (!m_request || m_request->id != id) return;
    switch (result.status) {
    case interfaces::VotingSubmitStatus::OK:
        finish(Sent, QString(), QString::fromStdString(result.txid));
        return;
    case interfaces::VotingSubmitStatus::POLL_NOT_FOUND:
        finish(Failed, QCoreApplication::translate("VotingModel", "Poll not found."), QString());
        return;
    case interfaces::VotingSubmitStatus::POLL_LOAD_FAILED:
        finish(Failed, QCoreApplication::translate("VotingModel", "Failed to load poll from disk"), QString());
        return;
    case interfaces::VotingSubmitStatus::FAILED:
        break;
    }
    finish(Failed, QString::fromStdString(result.error), QString());
}

void PollSubmitter::finish(Outcome outcome, const QString& text, const QString& txid)
{
    const Request request = std::move(*m_request);
    m_request.reset();
    // Does nothing for a request the gate has ended itself.
    m_gate.end(request.gate_id);
    emit requestChanged();
    emit finished(request.id, outcome, text, txid);

    if (!request.window_closed || !request.in_flight) return;
    if (outcome == Sent) {
        emit resultAfterClose(QCoreApplication::translate("VoteWizardSummaryPage", "Vote Submitted"),
                              request.title + QStringLiteral("\n\n") + txid);
    } else {
        emit resultAfterClose(tr("Your vote was not sent"), request.title + QStringLiteral("\n\n") + text);
    }
}

void PollSubmitter::refuse(quint64 id, Outcome outcome, const QString& text)
{
    QMetaObject::invokeMethod(
        this,
        [this, id, outcome, text, epoch = m_epoch] {
            if (epoch == m_epoch) emit finished(id, outcome, text, QString());
        },
        Qt::QueuedConnection);
}
