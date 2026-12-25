// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/messagesigner.h>

#include <interfaces/wallet.h>
#include <key_io.h>
#include <pubkey.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <util/strencodings.h>

#include <QChar>
#include <QCoreApplication>
#include <QJSEngine>
#include <QMetaObject>

#include <memory>
#include <utility>
#include <variant>
#include <vector>

namespace {

//! A text of the Widgets dialog, with its context.
QString Tr(const char* text)
{
    return QCoreApplication::translate("SignVerifyMessageDialog", text);
}

QString AddressText(const char* what)
{
    return Tr(what) + QStringLiteral(" ") + Tr("Please check the address and try again.");
}

QString SignatureText(const char* what)
{
    return Tr(what) + QStringLiteral(" ") + Tr("Please check the signature and try again.");
}

QString TooLongText()
{
    return QCoreApplication::translate("MessageSigner", "The message is too long. A message can have at most 1 MB.");
}

QString BusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

//! `address` as typed, without the characters BitcoinAddressValidator removes.
//! Any other wrong character stays, and makes the address invalid.
QString CleanAddress(const QString& address)
{
    QString clean;
    for (const QChar ch : address) {
        if (ch.unicode() == 0x200B || ch.unicode() == 0xFEFF || ch.isSpace()) continue;
        clean.append(ch);
    }
    return clean;
}

//! `signature` without its white space: one copied from a mail can be broken
//! over lines.
QString CleanSignature(const QString& signature)
{
    QString clean;
    for (const QChar ch : signature) {
        if (!ch.isSpace()) clean.append(ch);
    }
    return clean;
}

//! What a serial signMessage gave. A plain value.
struct SignResult {
    interfaces::MessageSignStatus status{interfaces::MessageSignStatus::SigningFailed};
    std::string signature;
};

} // namespace

MessageSigner::MessageSigner(int marker, WalletOpGate& gate) : QObject(nullptr), m_marker(marker), m_gate(gate) {}

MessageSigner* MessageSigner::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("MessageSigner::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->messageSigner(), QJSEngine::CppOwnership);
    return &provider->messageSigner();
}

void MessageSigner::attach(interfaces::Wallet& wallet, QmlCallRunner& runner)
{
    m_wallet = &wallet;
    m_runner = &runner;
}

void MessageSigner::detach()
{
    m_wallet = nullptr;
    m_runner = nullptr;
    ++m_epoch;
    dropRequest();
}

quint64 MessageSigner::open()
{
    if (!m_wallet || !m_runner || m_runner->closed() || busy()) return 0;
    m_request = ++m_next_id;
    emit busyChanged();
    return m_request;
}

void MessageSigner::dropRequest()
{
    if (!busy()) return;
    m_request = 0;
    emit busyChanged();
}

void MessageSigner::finish(quint64 id, Outcome outcome, const QString& text, const QString& signature)
{
    // Closed before the signal: a slot may start the next request at once.
    dropRequest();
    emit finished(id, outcome, text, signature);
}

void MessageSigner::finishLater(quint64 id, Outcome outcome, const QString& text)
{
    const uint64_t epoch = m_epoch;
    QMetaObject::invokeMethod(this,
                              [this, id, epoch, outcome, text] {
                                  if (isOpen(id, epoch)) finish(id, outcome, text);
                              },
                              Qt::QueuedConnection);
}

bool MessageSigner::check(quint64 id, const QString& address, const QString& message, std::string& address_out,
                          std::string& message_out)
{
    address_out = CleanAddress(address).toStdString();
    const CTxDestination destination = DecodeDestination(address_out);
    if (!IsValidDestination(destination)) {
        finishLater(id, BadAddress, AddressText("The entered address is invalid."));
        return false;
    }
    if (!std::holds_alternative<CKeyID>(destination)) {
        finishLater(id, BadAddress, AddressText("The entered address does not refer to a key."));
        return false;
    }
    message_out = message.toStdString();
    if (message_out.size() > MAX_MESSAGE_BYTES) {
        finishLater(id, TooLong, TooLongText());
        return false;
    }
    return true;
}

quint64 MessageSigner::sign(const QString& address, const QString& message)
{
    const quint64 id = open();
    if (id == 0) return 0;
    std::string wallet_address;
    std::string wallet_message;
    if (!check(id, address, message, wallet_address, wallet_message)) return id;

    const uint64_t epoch = m_epoch;
    const quint64 op = m_gate.begin(
        CapabilityKind::SignMessage,
        [this, id, wallet_address, wallet_message](quint64 granted) {
            signGranted(id, granted, wallet_address, wallet_message);
        },
        [this, id, epoch](quint64, WalletOpGate::Result) {
            if (isOpen(id, epoch)) finish(id, Cancelled, Tr("Wallet unlock was cancelled."));
        });
    if (op == 0) finishLater(id, Busy, BusyText());
    return id;
}

void MessageSigner::signGranted(quint64 id, quint64 op, const std::string& address, const std::string& message)
{
    const uint64_t epoch = m_epoch;
    auto result = std::make_shared<SignResult>();
    // A closed runner, at quit or after a lost connection, refuses the post:
    // the request stays open, and detach drops it.
    (void)m_gate.post(op,
        [result, address, message](interfaces::Wallet& wallet) {
            result->status = wallet.signMessage(address, message, result->signature);
        },
        [this, id, op, epoch, result] {
            // First, and whatever the wallet said: the capability is for this
            // one signature.
            m_gate.end(op);
            if (!isOpen(id, epoch)) return;
            switch (result->status) {
            case interfaces::MessageSignStatus::OK:
                finish(id, Signed, Tr("Message signed."), QString::fromStdString(result->signature));
                return;
            case interfaces::MessageSignStatus::KeyNotAvailable:
                finish(id, Failed, Tr("Private key for the entered address is not available."));
                return;
            case interfaces::MessageSignStatus::SigningFailed:
                break;
            case interfaces::MessageSignStatus::Refused:
                // The wallet locked after the grant. The text asks the user to
                // sign again; no second prompt opens here.
                finish(id, Failed, Tr("The wallet did not allow the signature: it is locked or unlocked for "
                                      "staking only. Sign again and enter the wallet passphrase."));
                return;
            }
            finish(id, Failed, Tr("Message signing failed."));
        });
}

quint64 MessageSigner::verify(const QString& address, const QString& message, const QString& signature)
{
    const quint64 id = open();
    if (id == 0) return 0;
    std::string wallet_address;
    std::string wallet_message;
    if (!check(id, address, message, wallet_address, wallet_message)) return id;

    bool invalid = false;
    const std::vector<unsigned char> raw = DecodeBase64(CleanSignature(signature).toStdString().c_str(), &invalid);
    if (invalid) {
        finishLater(id, BadSignature, SignatureText("The signature could not be decoded."));
        return id;
    }
    // No key can be recovered from any other size: the wallet's answer, without
    // the call.
    if (raw.size() != CPubKey::COMPACT_SIGNATURE_SIZE) {
        finishLater(id, BadSignature, SignatureText("The signature did not match the message digest."));
        return id;
    }

    // The wallet outlives the call, since the lane is drained before the wallet
    // is detached.
    interfaces::Wallet& wallet = *m_wallet;
    const uint64_t epoch = m_epoch;
    auto status = std::make_shared<interfaces::MessageVerifyStatus>(interfaces::MessageVerifyStatus::RecoverFailed);
    const bool posted = m_runner->postSerial(
        [&wallet, status, wallet_address, wallet_message, raw] {
            *status = wallet.verifyMessage(wallet_address, wallet_message, raw);
        },
        [this, id, epoch, status] {
            if (!isOpen(id, epoch)) return;
            switch (*status) {
            case interfaces::MessageVerifyStatus::OK:
                finish(id, Verified, Tr("Message verified."));
                return;
            case interfaces::MessageVerifyStatus::RecoverFailed:
                break;
            case interfaces::MessageVerifyStatus::AddressMismatch:
                finish(id, NotVerified, Tr("Message verification failed."));
                return;
            }
            finish(id, BadSignature, SignatureText("The signature did not match the message digest."));
        });
    if (posted) return id;
    dropRequest();
    return 0;
}
