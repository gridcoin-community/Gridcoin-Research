// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_POLLSUBMITTER_H
#define BITCOIN_QT_QUICK_POLLSUBMITTER_H

#include <QtQml/qqmlregistration.h>

#include <QList>
#include <QObject>
#include <QString>
#include <QtGlobal>

#include <cstdint>
#include <optional>
#include <type_traits>
#include <vector>

class QQmlEngine;
class QJSEngine;
class VotingModel;
class WalletOpGate;

namespace interfaces {
class VotingManager;
struct VotingSubmitResult;
} // namespace interfaces

//! The QML singleton `PollActions`: sends a vote for the vote window. It is
//! owned by QmlProvider, which hands QML this instance through create().
//!
//! One request at a time. A request first asks the wallet-operation gate for
//! the wallet, which may ask for the passphrase, and then sends the vote once
//! with VotingManager::submitVote on the call runner's serial lane. It ends in
//! finished(). Nothing is ever sent again by itself. A request that lost the
//! connection to the core during the send brings no signal and stays open until
//! detach(): the vote may have been sent, and the runner's policy quits the
//! application.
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

    //! The model and the manager must outlive the matching detach().
    void attach(VotingModel& voting, interfaces::VotingManager& voting_manager);
    //! Drops the request without finished(). Called after the runner was
    //! drained, so no send runs.
    void detach();

    //! Votes for the answers at `choices`, which count from 0 in the poll's own
    //! order, in the poll `poll_id`. Returns the request's id; finished() comes
    //! later, never from inside this call. Returns 0, and does nothing, while
    //! unattached, when `choices` is empty, or when one of them is below 0 or
    //! above 255. `title` is only for the message of resultAfterClose().
    Q_INVOKABLE quint64 vote(const QString& poll_id, const QString& title, const QList<int>& choices);
    //! The user closed the window that made the request `id`; a window that is
    //! only hidden must not call this. A vote that is not being sent yet is
    //! given up.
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
    //! The request `id` ended. `text` says why for Failed and Busy; `txid` is
    //! set for Sent.
    void finished(quint64 id, PollSubmitter::Outcome outcome, const QString& text, const QString& txid);
    //! The result of a send whose window was closed meanwhile, for a message.
    //! Its text holds the poll's title, so it is plain text.
    void resultAfterClose(const QString& title, const QString& text);

private:
    //! The one open request.
    struct Request
    {
        quint64 id{0};
        quint64 gate_id{0};
        QString poll_id;
        QString title;
        std::vector<uint8_t> choices;
        //! The send was posted: it can no longer be taken back.
        bool in_flight{false};
        bool window_closed{false};
    };

    bool attached() const { return m_voting && m_voting_manager; }
    void onGranted(quint64 gate_id);
    void deliverResult(quint64 id, const interfaces::VotingSubmitResult& result);
    //! Ends the open request: lets go of the gate, then tells the result.
    void finish(Outcome outcome, const QString& text, const QString& txid);
    //! finished() for a request that was refused at once, on a later turn.
    void refuse(quint64 id, Outcome outcome, const QString& text);

    int m_marker;
    WalletOpGate& m_gate;
    VotingModel* m_voting{nullptr};
    interfaces::VotingManager* m_voting_manager{nullptr};
    quint64 m_next_id{0};
    //! Moved by every detach(); a refusal of an earlier epoch is not told.
    uint64_t m_epoch{0};
    std::optional<Request> m_request;
};

static_assert(!std::is_default_constructible_v<PollSubmitter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_POLLSUBMITTER_H
