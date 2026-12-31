// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_MESSAGESIGNER_H
#define BITCOIN_QT_QUICK_MESSAGESIGNER_H

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QtGlobal>

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletOpGate;

namespace interfaces {
class Wallet;
} // namespace interfaces

//! The QML singleton `MessageSigner`: signs a message with the key of one of
//! the wallet's addresses, and verifies a signature somebody else made. It is
//! owned by QmlProvider, which hands QML this instance through create().
//!
//! One request runs at a time. Each returns its id at once and ends with
//! finished(), which is never emitted inside the request. No finished() comes
//! when the runner is closed before the wallet's answer is delivered, or when a
//! wallet call throws, which is for the runner's policy: the request then stays
//! open until detach(), which drops it.
//!
//! The checks of SignVerifyMessageDialog, and two more, of the message's length
//! and the signature's size, run first, on the GUI thread; the wallet call runs
//! on the call runner's serial lane. The texts are that dialog's, but for a
//! message that is too long and for another wallet operation that is open. A
//! signature asks for the passphrase through WalletOps when the wallet needs
//! one, and what the passphrase authorised ends right after the one signature.
//! Verifying needs no key: it never uses the gate, so it works on a locked
//! wallet and while another wallet operation is open. Its own open signature
//! refuses it, as any request.
//!
//! Nothing here logs an address, a message or a signature.
class MessageSigner : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(MessageSigner)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

public:
    //! How a request ended. BadAddress and BadSignature name the field that is
    //! wrong; NotVerified is a signature another key made. Busy is another
    //! wallet operation or passphrase prompt that is open, or a runner that was
    //! closed as a signature began.
    enum Outcome { Signed, Verified, NotVerified, BadAddress, BadSignature, TooLong, Cancelled, Busy, Failed };
    Q_ENUM(Outcome)

    //! The longest message, in bytes of UTF-8, that is handed to the wallet.
    //! SignVerifyMessageDialog has no limit.
    static constexpr std::size_t MAX_MESSAGE_BYTES{1000000};

    //! `marker` identifies the provider that owns this instance; a signature
    //! asks for the wallet through `gate`, which must outlive this object.
    MessageSigner(int marker, WalletOpGate& gate);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static MessageSigner* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! `runner` is the one the gate was attached with. The wallet and the
    //! runner must outlive the matching detach().
    void attach(interfaces::Wallet& wallet, QmlCallRunner& runner);
    //! Drops the open request without finished(). Called after the runner was
    //! drained and the gate detached, so no serial call runs and the gate calls
    //! nothing back.
    void detach();

    // The requests. Each returns an id (from 1), or 0 when unattached, while
    // another request runs, or once the runner is closed.

    //! Signs `message`, exactly as given, with the key of `address`.
    Q_INVOKABLE quint64 sign(const QString& address, const QString& message);
    //! Checks that `signature`, in Base64, is one over `message` by the key of
    //! `address`. White space in the signature is ignored.
    Q_INVOKABLE quint64 verify(const QString& address, const QString& message, const QString& signature);

    int marker() const { return m_marker; }
    bool busy() const { return m_request != 0; }

signals:
    void busyChanged();
    //! The request `id` ended. `text` is the text to show, plain; `signature`
    //! is empty except for Signed.
    void finished(quint64 id, MessageSigner::Outcome outcome, const QString& text, const QString& signature);

private:
    //! Opens a request and returns its id, or 0.
    quint64 open();
    //! `id` is the open request, and was opened in this attachment.
    bool isOpen(quint64 id, uint64_t epoch) const { return m_request == id && m_epoch == epoch; }
    //! Whether the address and the message can go to the wallet. If not, the
    //! request `id` ends from the event loop with the reason. If so,
    //! `address_out` and `message_out` are what the wallet gets.
    bool check(quint64 id, const QString& address, const QString& message, std::string& address_out,
               std::string& message_out);
    //! The gate's request `op` may sign: signs once, then ends `op`.
    void signGranted(quint64 id, quint64 op, const std::string& address, const std::string& message);
    //! Ends the request from the event loop: QML has its id by then.
    void finishLater(quint64 id, Outcome outcome, const QString& text);
    //! Ends the open request, which must be `id`.
    void finish(quint64 id, Outcome outcome, const QString& text, const QString& signature = QString());
    //! Drops the open request, with no finished().
    void dropRequest();

    int m_marker;
    WalletOpGate& m_gate;
    interfaces::Wallet* m_wallet{nullptr};
    QmlCallRunner* m_runner{nullptr};
    //! Moves at every detach(): a delivery from before it does nothing.
    uint64_t m_epoch{0};
    //! The last id given out. An id is never used again.
    quint64 m_next_id{0};
    //! The open request's id, or 0.
    quint64 m_request{0};
};

static_assert(!std::is_default_constructible_v<MessageSigner>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_MESSAGESIGNER_H
