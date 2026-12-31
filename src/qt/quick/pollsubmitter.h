// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_POLLSUBMITTER_H
#define BITCOIN_QT_QUICK_POLLSUBMITTER_H

#include <interfaces/voting.h>

#include <QtQml/qqmlregistration.h>

#include <QList>
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtGlobal>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class VotingModel;
class WalletOpGate;

namespace interfaces {
class ResearcherContext;
} // namespace interfaces

//! The QML singleton `PollActions`: sends a vote for the vote window and a new
//! poll for the create window. It is owned by QmlProvider, which hands QML this
//! instance through create().
//!
//! One request at a time. A new poll first reads its fee and asks the user
//! about it. A request then asks the wallet-operation gate for the wallet,
//! which may ask for the passphrase, and sends the vote or the poll once with
//! VotingManager::submitVote or submitPoll on the call runner's serial lane. It
//! ends in finished(). Nothing is ever sent again by itself. A request that
//! lost the connection to the core during the send brings no signal and stays
//! open until detach(): the vote or the poll may have been sent, and the
//! runner's policy quits the application. So does a new poll that lost it while
//! its fee was read.
//!
//! The window can go before its request does. The request lives here, so
//! windowClosed() can give it up while nothing has been sent, and can tell the
//! result of a send that was already under way through resultAfterClose().
class PollSubmitter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(PollActions)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(quint64 requestId READ requestId NOTIFY requestChanged)
    Q_PROPERTY(quint64 unlockId READ unlockId NOTIFY requestChanged)

public:
    enum Outcome { Sent, Aborted, Failed, Busy };
    Q_ENUM(Outcome)

    //! `marker` identifies the provider that owns this instance; `gate` must
    //! outlive it.
    PollSubmitter(int marker, WalletOpGate& gate);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static PollSubmitter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! The model, the two interfaces and the runner must outlive the matching
    //! detach(). `is_disconnect` recognises a lost connection to the core by
    //! the text of the exception.
    void attach(VotingModel& voting, interfaces::VotingManager& voting_manager,
                interfaces::ResearcherContext& researcher_context, QmlCallRunner& runner,
                std::function<bool(const std::string&)> is_disconnect);
    //! Drops the request without finished(). Called after the runner was
    //! drained, so no send runs.
    void detach();

    //! Votes for the answers at `choices`, which count from 0 in the poll's own
    //! order, in the poll `poll_id`. Returns the request's id; finished() comes
    //! later, never from inside this call. Returns 0, and does nothing, while
    //! unattached, when `choices` is empty, or when one of them is below 0 or
    //! above 255. `title` is only for the message of resultAfterClose().
    Q_INVOKABLE quint64 vote(const QString& poll_id, const QString& title, const QList<int>& choices);
    //! Reads what the create window offers: the poll types, the projects and
    //! the limits. pollFormRead() brings it later, never from inside this call,
    //! and not at all when the connection to the core was lost. Returns the
    //! read's id, or 0 while unattached. It is no request.
    Q_INVOKABLE quint64 readPollForm();
    //! Creates the poll `poll`: `type`, `title`, `days`, `question`, `url`,
    //! `weightType` and `responseType` as places in the window's lists,
    //! `choices`, and `fields` with a `name` and a `value` each. The core checks
    //! them all. Reads the fee and asks for it with feeConfirmationRequested();
    //! finished() comes later, never from inside this call. Returns the
    //! request's id, or 0 while unattached.
    Q_INVOKABLE quint64 createPoll(const QVariantMap& poll);
    //! Answers the fee question of the request `id`: only yes goes on. False
    //! when the request does not wait for that answer. finished() may come from
    //! inside this call.
    Q_INVOKABLE bool confirmFee(quint64 id, bool yes);
    //! The user closed the window that made the request `id`; a window that is
    //! only hidden must not call this. A vote or a poll that is not being sent
    //! yet is given up.
    Q_INVOKABLE void windowClosed(quint64 id);

    int marker() const { return m_marker; }
    //! The open request, or 0.
    quint64 requestId() const { return m_request ? m_request->id : 0; }
    //! The open request's id at the wallet-operation gate, or 0. It stays set
    //! after windowClosed() until the gate has let go, so the main window can
    //! tell that a prompt for it is not its own to show.
    quint64 unlockId() const { return m_request ? m_request->gate_id : 0; }

signals:
    void requestChanged();
    //! What readPollForm() found: `types`, each with its `type`, `name`,
    //! `description`, `minDays`, `isProject`, `weightLocked` and
    //! `responseLocked`; `projects`, each with a `name` and a `url`;
    //! `extraFields`, whether a project poll carries the project's name and
    //! address; and the limits. `types` is empty when polls are not available
    //! or the read failed.
    void pollFormRead(quint64 id, const QVariantMap& form);
    //! The poll of the request `id` costs a fee; confirmFee() answers.
    void feeConfirmationRequested(quint64 id, const QString& title, const QString& text);
    //! The request `id` ended. `text` says why for Failed and Busy; `txid` is
    //! set for Sent.
    void finished(quint64 id, PollSubmitter::Outcome outcome, const QString& text, const QString& txid);
    //! The result of a send whose window was closed meanwhile, for a message.
    //! Its text holds the poll's title, so it is plain text. `failed` is false
    //! for a vote or a poll that was sent.
    void resultAfterClose(const QString& title, const QString& text, bool failed);

private:
    //! What a request waits for. Once the send was posted it can no longer be
    //! taken back.
    enum class Step { Fee, FeeAnswer, Gate, InFlight };

    //! The one open request.
    struct Request
    {
        quint64 id{0};
        quint64 gate_id{0};
        QString title;
        Step step{Step::Gate};
        bool window_closed{false};
        //! The vote, for a request without a poll.
        QString poll_id;
        std::vector<uint8_t> choices;
        //! The poll to create, for a request that creates one.
        std::optional<interfaces::PollSubmission> poll;
    };
    struct FormRead;
    struct FeeRead;

    bool attached() const { return m_voting && m_voting_manager && m_researcher_context && m_runner; }
    //! Asks the gate for the wallet; the gate's id, or 0 when it is not free.
    quint64 askGate();
    void deliverFee(quint64 id, const FeeRead& fee);
    void onGranted(quint64 gate_id);
    void deliverResult(quint64 id, const interfaces::VotingSubmitResult& result);
    //! Ends the open request: lets go of the gate, then tells the result.
    void finish(Outcome outcome, const QString& text, const QString& txid);
    //! finished() for a request that was refused at once, on a later turn.
    void refuse(quint64 id, Outcome outcome, const QString& text);
    //! Runs `tell` on a later turn, unless a detach() comes first.
    void later(std::function<void()> tell);

    int m_marker;
    WalletOpGate& m_gate;
    VotingModel* m_voting{nullptr};
    interfaces::VotingManager* m_voting_manager{nullptr};
    interfaces::ResearcherContext* m_researcher_context{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::function<bool(const std::string&)> m_is_disconnect;
    quint64 m_next_id{0};
    //! Moved by every detach(); a refusal or a form of an earlier epoch is not
    //! told.
    uint64_t m_epoch{0};
    std::optional<Request> m_request;
};

static_assert(!std::is_default_constructible_v<PollSubmitter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_POLLSUBMITTER_H
