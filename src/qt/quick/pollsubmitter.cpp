// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/pollsubmitter.h>

#include <amount.h>
#include <interfaces/researcher.h>
#include <interfaces/voting.h>
#include <interfaces/wallet.h>
#include <qt/bitcoinunits.h>
#include <qt/guilog.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/voting/votingmodel.h>

#include <QCoreApplication>
#include <QJSEngine>
#include <QMetaObject>
#include <QStringList>
#include <QVariant>
#include <QVariantList>

#include <exception>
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

//! Runs `read` in a serial call. False, once logged, when it threw. A lost
//! connection is thrown on: the runner answers it.
bool ReadOrLog(const std::function<bool(const std::string&)>& is_disconnect, const std::function<void()>& read)
{
    try {
        read();
        return true;
    } catch (const std::exception& e) {
        if (is_disconnect && is_disconnect(e.what())) throw;
        GUILogPrintf("PollActions: a read for a new poll failed: %s", e.what());
    } catch (...) {
        GUILogPrintf("PollActions: a read for a new poll failed with an unknown exception");
    }
    return false;
}

//! The create window's fields as the core takes them, by the rules of the
//! Widgets poll wizard.
interfaces::PollSubmission SubmissionOf(const QVariantMap& poll)
{
    interfaces::PollSubmission submission;
    submission.type = poll.value(QStringLiteral("type")).toInt();
    submission.title = poll.value(QStringLiteral("title")).toString().toStdString();
    submission.duration_days = poll.value(QStringLiteral("days")).toInt();
    submission.question = poll.value(QStringLiteral("question")).toString().toStdString();
    submission.url = poll.value(QStringLiteral("url")).toString().toStdString();
    // The window's lists start at Balance and at Yes/No/Abstain.
    submission.weight_type =
        poll.value(QStringLiteral("weightType")).toInt() + static_cast<int>(interfaces::PollWeightType::BALANCE);
    submission.response_type = poll.value(QStringLiteral("responseType")).toInt() + 1;
    for (const QString& choice : poll.value(QStringLiteral("choices")).toStringList()) {
        submission.choices.push_back(choice.toStdString());
    }
    for (const QVariant& item : poll.value(QStringLiteral("fields")).toList()) {
        const QVariantMap field = item.toMap();
        submission.additional_fields.push_back({field.value(QStringLiteral("name")).toString().toStdString(),
                                                field.value(QStringLiteral("value")).toString().toStdString(), true});
    }
    return submission;
}

} // namespace

//! What the create window's read brings. A plain value; `types` is empty when
//! the read failed.
struct PollSubmitter::FormRead {
    std::vector<interfaces::PollTypeMeta> types;
    std::vector<interfaces::WhitelistProject> projects;
    bool v3{false};
    int max_project_name{0};
    int max_project_url{0};

    QVariantMap toMap() const;
};

struct PollSubmitter::FeeRead {
    CAmount amount{0};
    bool read{false};
};

QVariantMap PollSubmitter::FormRead::toMap() const
{
    QVariantList type_list;
    for (const interfaces::PollTypeMeta& meta : types) {
        const auto type = static_cast<interfaces::PollType>(meta.type);
        if (type == interfaces::PollType::UNKNOWN) continue;
        type_list << QVariantMap{
            {QStringLiteral("type"), meta.type},
            {QStringLiteral("name"), QString::fromStdString(meta.name)},
            {QStringLiteral("description"), QString::fromStdString(meta.description)},
            {QStringLiteral("minDays"), meta.min_duration_days},
            {QStringLiteral("isProject"), type == interfaces::PollType::PROJECT},
            // Only a survey may be weighed by the balance alone. A project poll
            // is answered with Yes, No or Abstain, as in the Widgets wizard.
            {QStringLiteral("weightLocked"), type != interfaces::PollType::SURVEY},
            {QStringLiteral("responseLocked"), type == interfaces::PollType::PROJECT},
        };
    }
    QVariantList project_list;
    for (const interfaces::WhitelistProject& project : projects) {
        project_list << QVariantMap{{QStringLiteral("name"), QString::fromStdString(project.name)},
                                    {QStringLiteral("url"), QString::fromStdString(project.url)}};
    }
    return {
        {QStringLiteral("types"), type_list},
        {QStringLiteral("projects"), project_list},
        {QStringLiteral("extraFields"), v3},
        {QStringLiteral("maxDays"), VotingModel::maxPollDurationDays()},
        {QStringLiteral("maxTitle"), VotingModel::maxPollTitleLength()},
        {QStringLiteral("maxQuestion"), VotingModel::maxPollQuestionLength()},
        {QStringLiteral("maxUrl"), VotingModel::maxPollUrlLength()},
        {QStringLiteral("maxChoice"), VotingModel::maxPollChoiceLabelLength()},
        {QStringLiteral("maxChoices"), interfaces::poll_limits::MAX_CHOICES},
        {QStringLiteral("maxProjectName"), max_project_name},
        {QStringLiteral("maxProjectUrl"), max_project_url},
    };
}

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

void PollSubmitter::attach(VotingModel& voting, interfaces::VotingManager& voting_manager,
                           interfaces::ResearcherContext& researcher_context, QmlCallRunner& runner,
                           std::function<bool(const std::string&)> is_disconnect)
{
    m_voting = &voting;
    m_voting_manager = &voting_manager;
    m_researcher_context = &researcher_context;
    m_runner = &runner;
    m_is_disconnect = std::move(is_disconnect);
}

void PollSubmitter::detach()
{
    ++m_epoch;
    m_voting = nullptr;
    m_voting_manager = nullptr;
    m_researcher_context = nullptr;
    m_runner = nullptr;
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
    request.gate_id = askGate();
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

quint64 PollSubmitter::readPollForm()
{
    if (!attached()) return 0;
    const quint64 id = ++m_next_id;
    auto form = std::make_shared<FormRead>();
    // Polls wait for the sync: nothing is read before it.
    if (!m_voting->available()) {
        later([this, id, form] { emit pollFormRead(id, form->toMap()); });
        return id;
    }
    interfaces::VotingManager& manager = *m_voting_manager;
    interfaces::ResearcherContext& researcher = *m_researcher_context;
    // Refused only by a runner that was closed at quit.
    (void)m_runner->postSerial(
        [&manager, &researcher, form, is_disconnect = m_is_disconnect] {
            const bool read = ReadOrLog(is_disconnect, [&] {
                form->types = manager.getPollTypes();
                form->v3 = manager.pollV3Enabled();
                form->projects = researcher.whitelistProjects();
                form->max_project_name = researcher.maxProjectNameLength();
                form->max_project_url = researcher.maxProjectUrlLength();
            });
            if (!read) *form = FormRead();
        },
        [this, id, form] { emit pollFormRead(id, form->toMap()); });
    return id;
}

quint64 PollSubmitter::createPoll(const QVariantMap& poll)
{
    if (!attached()) return 0;
    const quint64 id = ++m_next_id;
    if (!m_voting->available()) {
        refuse(id, Failed, UnavailableText());
        return id;
    }
    if (m_request) {
        refuse(id, Busy, BusyText());
        return id;
    }
    Request request;
    request.id = id;
    request.step = Step::Fee;
    request.title = poll.value(QStringLiteral("title")).toString();
    request.poll = SubmissionOf(poll);

    interfaces::VotingManager& manager = *m_voting_manager;
    auto fee = std::make_shared<FeeRead>();
    // Refused only by a runner that was closed at quit.
    if (!m_runner->postSerial(
            [&manager, fee, is_disconnect = m_is_disconnect] {
                fee->read = ReadOrLog(is_disconnect, [&] { fee->amount = manager.estimatePollFee(); });
            },
            [this, id, fee] { deliverFee(id, *fee); })) {
        refuse(id, Aborted, QString());
        return id;
    }
    m_request = std::move(request);
    emit requestChanged();
    return id;
}

void PollSubmitter::deliverFee(quint64 id, const FeeRead& fee)
{
    if (!m_request || m_request->id != id) return;
    if (!fee.read) {
        finish(Failed, tr("The fee of the poll could not be read."), QString());
        return;
    }
    m_request->step = Step::FeeAnswer;
    emit feeConfirmationRequested(
        id, QCoreApplication::translate("PollWizardDetailsPage", "Create Poll"),
        QCoreApplication::translate("PollWizardDetailsPage", "This poll will cost %1 plus a transaction fee. Continue?")
            .arg(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, fee.amount)));
}

bool PollSubmitter::confirmFee(quint64 id, bool yes)
{
    if (!m_request || m_request->id != id || m_request->step != Step::FeeAnswer) return false;
    if (!yes) {
        finish(Aborted, QString(), QString());
        return true;
    }
    const quint64 gate_id = askGate();
    if (gate_id == 0) {
        finish(Busy, BusyText(), QString());
        return true;
    }
    m_request->step = Step::Gate;
    m_request->gate_id = gate_id;
    emit requestChanged();
    return true;
}

quint64 PollSubmitter::askGate()
{
    // Neither callback runs before begin() has returned.
    return m_gate.begin(
        CapabilityKind::Contract, [this](quint64 gate_id) { onGranted(gate_id); },
        [this](quint64 gate_id, WalletOpGate::Result) {
            if (m_request && m_request->gate_id == gate_id) finish(Aborted, QString(), QString());
        });
}

void PollSubmitter::windowClosed(quint64 id)
{
    if (!m_request || m_request->id != id) return;
    m_request->window_closed = true;
    if (m_request->step == Step::InFlight) return;
    if (m_request->step != Step::Gate) {
        // The gate was not asked yet, and what the fee's read brings is dropped.
        finish(Aborted, QString(), QString());
        return;
    }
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
    std::function<void(interfaces::Wallet&)> send;
    if (m_request->poll) {
        send = [&manager, poll = *m_request->poll, result](interfaces::Wallet&) { *result = manager.submitPoll(poll); };
    } else {
        send = [&manager, poll_id = m_request->poll_id.toStdString(), choices = m_request->choices,
                result](interfaces::Wallet&) { *result = manager.submitVote(poll_id, choices); };
    }
    // Refused only by a runner that was closed at quit.
    if (!m_gate.post(gate_id, std::move(send), [this, id, result] { deliverResult(id, *result); })) {
        finish(Aborted, QString(), QString());
        return;
    }
    m_request->step = Step::InFlight;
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

    if (!request.window_closed || request.step != Step::InFlight) return;
    if (outcome == Sent) {
        emit resultAfterClose(request.poll ? QCoreApplication::translate("PollWizardSummaryPage", "Poll Created")
                                           : QCoreApplication::translate("VoteWizardSummaryPage", "Vote Submitted"),
                              request.title + QStringLiteral("\n\n") + txid, false);
    } else {
        emit resultAfterClose(request.poll ? tr("Your poll was not created") : tr("Your vote was not sent"),
                              request.title + QStringLiteral("\n\n") + text, true);
    }
}

void PollSubmitter::refuse(quint64 id, Outcome outcome, const QString& text)
{
    later([this, id, outcome, text] { emit finished(id, outcome, text, QString()); });
}

void PollSubmitter::later(std::function<void()> tell)
{
    QMetaObject::invokeMethod(
        this,
        [this, tell = std::move(tell), epoch = m_epoch] {
            if (epoch == m_epoch) tell();
        },
        Qt::QueuedConnection);
}
