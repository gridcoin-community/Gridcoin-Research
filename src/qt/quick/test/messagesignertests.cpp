// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "messagesignertests.h"

#include "interfacefakes_qml.h"
#include "qmltestutil.h"
#include "signingfakes.h"

#include <chainparams.h>
#include <interfaces/wallet.h>
#include <key_io.h>
#include <pubkey.h>
#include <qt/guiipcworker.h>
#include <qt/quick/messagesigner.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/test/modelfakes.h>
#include <uint256.h>

#include <QByteArray>
#include <QChar>
#include <QClipboard>
#include <QGuiApplication>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QSignalSpy>
#include <QString>
#include <QTest>
#include <QUrl>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Outcome = MessageSigner::Outcome;
using SignStatus = interfaces::MessageSignStatus;
using VerifyStatus = interfaces::MessageVerifyStatus;
using qml_test::SigningFakeWallet;

const std::string PASSPHRASE = "correct horse";
const std::string LOST = "IPC client method called after disconnect.";

const QString CHECK_ADDRESS = QStringLiteral(" Please check the address and try again.");
const QString CHECK_SIGNATURE = QStringLiteral(" Please check the signature and try again.");
const QString INVALID_ADDRESS = QStringLiteral("The entered address is invalid.") + CHECK_ADDRESS;
const QString NO_KEY_ADDRESS = QStringLiteral("The entered address does not refer to a key.") + CHECK_ADDRESS;
const QString NOT_DECODED = QStringLiteral("The signature could not be decoded.") + CHECK_SIGNATURE;
const QString NOT_RECOVERED = QStringLiteral("The signature did not match the message digest.") + CHECK_SIGNATURE;
const QString TOO_LONG = QStringLiteral("The message is too long. A message can have at most 1 MB.");
const QString BUSY = QStringLiteral("Another wallet operation is in progress. Please try again when it has finished.");
const QString CANCELLED = QStringLiteral("Wallet unlock was cancelled.");

QString Address(unsigned char b)
{
    return QString::fromStdString(qml_test::BookAddress(b));
}

//! `size` bytes that differ from each other, as a signature.
std::vector<unsigned char> RawSignature(std::size_t size = CPubKey::COMPACT_SIGNATURE_SIZE)
{
    std::vector<unsigned char> raw;
    for (std::size_t i = 0; i < size; ++i) raw.push_back(static_cast<unsigned char>(i + 1));
    return raw;
}

QString Base64(const std::vector<unsigned char>& raw)
{
    const QByteArray bytes(reinterpret_cast<const char*>(raw.data()), static_cast<int>(raw.size()));
    return QString::fromLatin1(bytes.toBase64());
}

//! A locked, a staking-only, an unlocked and an unencrypted wallet.
struct State {
    const char* name;
    bool crypted;
    bool locked;
    bool staking_only;
    bool asks() const { return locked || staking_only; }
};
const std::vector<State> STATES{{"locked", true, true, false},
                                {"staking only", true, false, true},
                                {"unlocked", true, false, false},
                                {"unencrypted", false, false, false}};

//! What a test declares: the scripted wallet, the modal worker that checks
//! passphrases, a runner, and a provider (installed) with the gate and the
//! signer attached. Each passphrase prompt is counted, and answered from the
//! event loop: with the passphrase, or by a cancel when `cancel_prompt` is set.
//! With `hold_prompt` it is left open.
struct SignHarness {
    SignHarness()
    {
        wallet.setPassphrase(PASSPHRASE);
        QmlProvider::install(&provider);
        attach();
        QObject::connect(&gate, &WalletOpGate::unlockRequested, &context,
                         [this](quint64 id) {
                             ++prompts;
                             if (hold_prompt) return;
                             if (cancel_prompt) {
                                 gate.cancelUnlock(id);
                             } else {
                                 gate.answerUnlock(id, QString::fromStdString(PASSPHRASE));
                             }
                         },
                         Qt::QueuedConnection);
    }
    SignHarness(const SignHarness&) = delete;
    SignHarness& operator=(const SignHarness&) = delete;

    //! As QmlFrontEnd::attachModels, with a new runner: a drained one stays
    //! closed.
    void attach()
    {
        runner = std::make_unique<QmlCallRunner>(QmlCallRunner::DisconnectPolicy{
            [](const std::string& what) { return what.find("disconnect") != std::string::npos; },
            [this](const std::string&) { ++disconnects; }, qml_test::RecordFailure});
        gate.attach(wallet_ptr, *runner);
        signer.attach(wallet, *runner);
    }
    //! As the front end's teardown.
    void detach()
    {
        runner->drain();
        gate.detach();
        signer.detach();
    }
    void setState(const State& state) { wallet.setLockState(state.crypted, state.locked, state.staking_only); }

    //! True once `count` requests have ended, and no more.
    bool ended(int count)
    {
        return qml_test::PumpUntil([&] { return finished.count() >= count; }, qml_test::WAIT_BOUND) && finished.count() == count;
    }
    //! True once the wallet has `count` message calls.
    bool called(std::size_t count)
    {
        return qml_test::PumpUntil([&] { return wallet.messageCalls() >= count; }, qml_test::WAIT_BOUND) &&
               wallet.messageCalls() == count;
    }
    //! Runs what is queued on the serial lane; gives the lane's thread.
    bool settle(std::thread::id* lane = nullptr)
    {
        auto delivered = std::make_shared<bool>(false);
        auto thread = std::make_shared<std::thread::id>();
        if (!runner->postSerial([thread] { *thread = std::this_thread::get_id(); }, [delivered] { *delivered = true; })) {
            return false;
        }
        if (!qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND)) return false;
        if (lane) *lane = *thread;
        return true;
    }
    //! The same, and past a prompt the lane asks for and the check of its answer
    //! on the modal worker.
    bool settleAll()
    {
        if (!settle() || !settle()) return false;
        worker.Drain();
        return settle();
    }
    quint64 id(int index) const { return finished.at(index).at(0).toULongLong(); }
    Outcome outcome(int index) const { return finished.at(index).at(1).value<Outcome>(); }
    QString text(int index) const { return finished.at(index).at(2).toString(); }
    QString signature(int index) const { return finished.at(index).at(3).toString(); }

    std::shared_ptr<SigningFakeWallet> wallet_ptr{std::make_shared<SigningFakeWallet>()};
    SigningFakeWallet& wallet{*wallet_ptr};
    std::atomic<int> disconnects{0};
    qt_test::FakeLatch latch;
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    std::unique_ptr<QmlCallRunner> runner;
    qml_test::QueuingFrontEnd frontend;
    QmlProvider provider{frontend};
    WalletOpGate& gate{provider.walletOps()};
    MessageSigner& signer{provider.messageSigner()};
    QObject context;
    QSignalSpy finished{&signer, &MessageSigner::finished};
    QSignalSpy busy_changes{&signer, &MessageSigner::busyChanged};
    int prompts{0};
    bool hold_prompt{false};
    bool cancel_prompt{false};
    qml_test::ScopeExit uninstall{[] { QmlProvider::install(nullptr); }};
    qml_test::ScopeExit teardown{[this] {
        latch.open = true;
        detach();
    }};
};

} // namespace

void QmlMessageSignerTests::initTestCase()
{
    SelectParams(CBaseChainParams::REGTEST);
}

void QmlMessageSignerTests::signAsksOnce()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::signAsksOnce");
    for (const State& state : STATES) {
        SignHarness h;
        h.setState(state);
        const quint64 id = h.signer.sign(Address(1), QStringLiteral("hello"));
        QVERIFY2(id != 0, state.name);
        QVERIFY(h.signer.busy());
        QVERIFY2(h.ended(1), state.name);
        QCOMPARE(h.id(0), id);
        QCOMPARE(h.outcome(0), MessageSigner::Signed);
        QVERIFY(!h.signer.busy());
        // No second answer comes from the lane, and no second request: that one
        // would ask from the lane and begin on the modal worker.
        QVERIFY(h.settleAll());
        QCOMPARE(h.finished.count(), 1);
        QCOMPARE(h.busy_changes.count(), 2);

        const int asked = state.asks() ? 1 : 0;
        QCOMPARE(h.prompts, asked);
        QCOMPARE(h.wallet.beginCalls(), asked);
        QCOMPARE(h.wallet.endCalls(), asked);
        QCOMPARE(h.wallet.messageCalls(), std::size_t{1});
        const SigningFakeWallet::MessageCall call = h.wallet.messageLog().front();
        QVERIFY(!call.verify);
        QCOMPARE(call.address, Address(1).toStdString());
        QCOMPARE(call.message, std::string("hello"));
        // The end came after the call.
        QCOMPARE(call.ends_before, 0);
        // Granted by the gate also where nothing is asked: it read the state.
        QCOMPARE(h.wallet.lockStateCalls(), 1);
        for (const auto& logged : h.wallet.log()) {
            if (logged.method != qt_test::ScriptedWallet::Method::BeginElevation) continue;
            QVERIFY2(logged.kind == CapabilityKind::SignMessage, "the capability is not one for signing");
        }
    }
}

void QmlMessageSignerTests::signLeavesTheWalletAsItWas()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::signLeavesTheWalletAsItWas");
    for (const State& state : STATES) {
        if (!state.asks()) continue;
        SignHarness h;
        h.setState(state);
        int count = 0;
        const auto unchanged = [&] {
            // The capability ends on the serial lane, after the answer is there.
            // A second one would begin on the modal worker.
            if (!h.settleAll()) return false;
            const interfaces::WalletLockState now = h.wallet.lockState();
            return !h.wallet.capability() && h.wallet.beginCalls() == h.wallet.endCalls() &&
                   now.crypted && now.locked == state.locked && now.unlocked_for_staking_only == state.staking_only;
        };
        for (const SignStatus status : {SignStatus::OK, SignStatus::KeyNotAvailable, SignStatus::SigningFailed,
                                        SignStatus::Refused}) {
            h.wallet.m_sign_status = status;
            QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
            QVERIFY(h.ended(++count));
            QVERIFY2(unchanged(), qPrintable(QStringLiteral("%1, after status %2")
                                                 .arg(QString::fromLatin1(state.name))
                                                 .arg(static_cast<int>(status))));
            QCOMPARE(h.wallet.beginCalls(), count);
        }
        h.cancel_prompt = true;
        QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
        QVERIFY(h.ended(++count));
        QCOMPARE(h.outcome(count - 1), MessageSigner::Cancelled);
        QVERIFY2(unchanged(), state.name);
        QCOMPARE(h.wallet.beginCalls(), count - 1);
    }
}

void QmlMessageSignerTests::bothCallsOffTheGuiThread()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::bothCallsOffTheGuiThread");
    for (const bool verify : {false, true}) {
        SignHarness h;
        std::thread::id lane;
        QVERIFY(h.settle(&lane));
        h.wallet.m_message_latch = &h.latch;
        const quint64 id = verify ? h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature()))
                                  : h.signer.sign(Address(1), QStringLiteral("hello"));
        // Read before anything else runs: a call made here would have waited
        // for the latch and returned.
        const int returned = h.wallet.m_message_returns;
        QCOMPARE(returned, 0);
        QVERIFY(id != 0);
        QVERIFY(h.called(1));
        qml_test::PumpFor(50ms);
        QVERIFY(h.signer.busy());
        QCOMPARE(h.finished.count(), 0);
        QVERIFY(h.wallet.messageLog().front().thread != std::this_thread::get_id());
        QVERIFY2(h.wallet.messageLog().front().thread == lane, "the call did not run on the serial lane");
        h.latch.open = true;
        QVERIFY(h.ended(1));
        QVERIFY(!h.signer.busy());
    }
}

void QmlMessageSignerTests::signStatusTexts()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::signStatusTexts");
    struct Row {
        SignStatus status;
        Outcome outcome;
        QString text;
        QString signature;
    };
    const std::vector<Row> rows{
        {SignStatus::OK, MessageSigner::Signed, QStringLiteral("Message signed."),
         QString::fromLatin1(SigningFakeWallet::MARKER)},
        {SignStatus::KeyNotAvailable, MessageSigner::Failed,
         QStringLiteral("Private key for the entered address is not available."), QString()},
        {SignStatus::SigningFailed, MessageSigner::Failed, QStringLiteral("Message signing failed."), QString()},
        {SignStatus::Refused, MessageSigner::Failed,
         QStringLiteral("The wallet did not allow the signature: it is locked or unlocked for staking only. "
                        "Sign again and enter the wallet passphrase."),
         QString()},
    };
    SignHarness h;
    h.wallet.setLockState(true, true, false);
    int count = 0;
    for (const Row& row : rows) {
        h.wallet.m_sign_status = row.status;
        QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
        QVERIFY(h.ended(++count));
        QCOMPARE(h.outcome(count - 1), row.outcome);
        QCOMPARE(h.text(count - 1), row.text);
        QCOMPARE(h.signature(count - 1), row.signature);
        // One prompt for each request: no answer, not even the wallet's own
        // refusal, opens a second one. The lane would ask for it by the first
        // settle, and it is counted before the second is through.
        QVERIFY(h.settle());
        QVERIFY(h.settle());
        QCOMPARE(h.prompts, count);
    }
}

void QmlMessageSignerTests::badAddressAsksNothing()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::badAddressAsksNothing");
    SignHarness h;
    h.wallet.setLockState(true, true, false);
    QString wrong_checksum = Address(1);
    const QChar last = wrong_checksum.back();
    wrong_checksum.chop(1);
    wrong_checksum.append(last == QLatin1Char('1') ? QLatin1Char('2') : QLatin1Char('1'));
    const QString script = QString::fromStdString(
        EncodeDestination(CScriptID(uint160(std::vector<unsigned char>(20, 7)))));
    const std::vector<std::pair<QString, QString>> rows{
        {QString(), INVALID_ADDRESS}, {wrong_checksum, INVALID_ADDRESS}, {script, NO_KEY_ADDRESS}};

    int count = 0;
    for (const bool verify : {false, true}) {
        for (const auto& row : rows) {
            const quint64 id = verify ? h.signer.verify(row.first, QStringLiteral("hello"), Base64(RawSignature()))
                                      : h.signer.sign(row.first, QStringLiteral("hello"));
            QVERIFY(id != 0);
            QVERIFY2(h.finished.count() == count, "the answer came inside the request");
            QVERIFY(h.ended(++count));
            QCOMPARE(h.id(count - 1), id);
            QCOMPARE(h.outcome(count - 1), MessageSigner::BadAddress);
            QCOMPARE(h.text(count - 1), row.second);
        }
    }
    QVERIFY(h.settle());
    QCOMPARE(h.wallet.messageCalls(), std::size_t{0});
    QCOMPARE(h.wallet.lockStateCalls(), 0);
    QCOMPARE(h.prompts, 0);
}

void QmlMessageSignerTests::addressIsCleaned()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::addressIsCleaned");
    SignHarness h;
    QString raw = Address(1);
    raw.insert(10, QChar(0x200B));
    raw.insert(5, QLatin1Char(' '));
    raw = QChar(0xFEFF) + QStringLiteral(" ") + raw + QStringLiteral("\n");
    QVERIFY(h.signer.sign(raw, QStringLiteral("hello")) != 0);
    QVERIFY(h.ended(1));
    QCOMPARE(h.outcome(0), MessageSigner::Signed);
    QVERIFY(h.signer.verify(raw, QStringLiteral("hello"), Base64(RawSignature())) != 0);
    QVERIFY(h.ended(2));
    QCOMPARE(h.outcome(1), MessageSigner::Verified);
    QCOMPARE(h.wallet.messageCalls(), std::size_t{2});
    for (const auto& call : h.wallet.messageLog()) QCOMPARE(call.address, Address(1).toStdString());
}

void QmlMessageSignerTests::verifyNeedsNoUnlock()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::verifyNeedsNoUnlock");
    SignHarness h;
    h.wallet.setLockState(true, true, false);
    h.hold_prompt = true;
    QVERIFY(h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature())) != 0);
    QVERIFY(h.ended(1));
    QCOMPARE(h.outcome(0), MessageSigner::Verified);
    // The gate would read the wallet's state on the lane, and ask after that.
    QVERIFY(h.settle());
    QCOMPARE(h.wallet.lockStateCalls(), 0);
    QCOMPARE(h.prompts, 0);
    QCOMPARE(h.wallet.beginCalls(), 0);

    // Beside another operation's prompt, which stays open.
    const quint64 other = h.gate.begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {});
    QVERIFY(other != 0);
    QVERIFY(qml_test::PumpUntil([&] { return h.prompts == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature())) != 0);
    QVERIFY(h.ended(2));
    QCOMPARE(h.outcome(1), MessageSigner::Verified);
    QVERIFY(h.gate.busy());
    QCOMPARE(h.prompts, 1);
    QCOMPARE(h.wallet.beginCalls(), 0);
    QVERIFY(h.gate.cancelUnlock(other));
}

void QmlMessageSignerTests::verifyStatusTexts()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::verifyStatusTexts");
    SignHarness h;
    const auto verify = [&](const QString& signature, int count) {
        return h.signer.verify(Address(1), QStringLiteral("hello"), signature) != 0 && h.ended(count);
    };

    // 65 bytes in Base64 but for one character that is none.
    QString damaged = Base64(RawSignature());
    damaged[10] = QLatin1Char('!');
    QVERIFY(verify(damaged, 1));
    QCOMPARE(h.outcome(0), MessageSigner::BadSignature);
    QCOMPARE(h.text(0), NOT_DECODED);
    QVERIFY(verify(Base64(RawSignature(64)), 2));
    QCOMPARE(h.outcome(1), MessageSigner::BadSignature);
    QCOMPARE(h.text(1), NOT_RECOVERED);
    QVERIFY(verify(Base64(RawSignature(66)), 3));
    QCOMPARE(h.outcome(2), MessageSigner::BadSignature);
    QCOMPARE(h.text(2), NOT_RECOVERED);
    QVERIFY(h.settle());
    QCOMPARE(h.wallet.messageCalls(), std::size_t{0});

    struct Row {
        VerifyStatus status;
        Outcome outcome;
        QString text;
    };
    const std::vector<Row> rows{
        {VerifyStatus::OK, MessageSigner::Verified, QStringLiteral("Message verified.")},
        {VerifyStatus::RecoverFailed, MessageSigner::BadSignature, NOT_RECOVERED},
        {VerifyStatus::AddressMismatch, MessageSigner::NotVerified, QStringLiteral("Message verification failed.")},
    };
    int count = 3;
    for (const Row& row : rows) {
        h.wallet.m_verify_status = row.status;
        QVERIFY(verify(Base64(RawSignature()), ++count));
        QCOMPARE(h.outcome(count - 1), row.outcome);
        QCOMPARE(h.text(count - 1), row.text);
        QCOMPARE(h.signature(count - 1), QString());
    }

    // Broken over lines, as a mail program does.
    h.wallet.m_verify_status = VerifyStatus::OK;
    QString broken = Base64(RawSignature());
    broken.insert(40, QStringLiteral("\r\n "));
    QVERIFY(verify(QStringLiteral(" ") + broken + QStringLiteral("\n"), ++count));
    QCOMPARE(h.outcome(count - 1), MessageSigner::Verified);
    QVERIFY(h.wallet.messageLog().back().signature == RawSignature());
}

// A signature covers the exact bytes, so the dialog's message must reach the
// wallet as the Widgets dialog's would.
void QmlMessageSignerTests::messageBytesAreTheWidgetsOnes()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::messageBytesAreTheWidgetsOnes");
    SignHarness h;
    QQmlEngine engine;
    engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
    QQmlComponent component(&engine);
    component.setData("import QtQuick\nimport QtQuick.Controls\nimport Gridcoin.App\n"
                      "ApplicationWindow { width: 900; height: 700; visible: true; SignVerifyDialog { } }\n",
                      QUrl(QStringLiteral("qrc:/qmltest/signwrapper.qml")));
    std::unique_ptr<QObject> window(component.create());
    QVERIFY2(window, qPrintable(component.errorString()));
    QObject* address = window->findChild<QObject*>(QStringLiteral("signAddress"));
    QObject* area = window->findChild<QObject*>(QStringLiteral("signMessage"));
    QObject* start = window->findChild<QObject*>(QStringLiteral("signStart"));
    QVERIFY(address);
    QVERIFY(area);
    QVERIFY(start);
    address->setProperty("text", Address(1));

    const std::vector<QString> messages{
        QStringLiteral("\tone\ttwo"),
        QStringLiteral("  ends in spaces   "),
        QStringLiteral("\n\nempty lines\n\n\nand more\n"),
        QStringLiteral("no") + QChar(0x00A0) + QStringLiteral("break"),
        QString::fromUtf8("emoji \xF0\x9F\x98\x80 and \xC3\xA9"),
        QStringLiteral("<b>bold</b> &amp; <br>"),
    };
    std::size_t calls = 0;
    for (const bool paste : {false, true}) {
        for (const QString& message : messages) {
            QPlainTextEdit widget;
            if (paste) {
                QGuiApplication::clipboard()->setText(message);
                widget.paste();
                area->setProperty("text", QString());
                QVERIFY(QMetaObject::invokeMethod(area, "paste"));
            } else {
                widget.setPlainText(message);
                area->setProperty("text", message);
            }
            const std::string expected = widget.toPlainText().toStdString();
            QVERIFY(!expected.empty());
            QVERIFY(QMetaObject::invokeMethod(start, "clicked"));
            QVERIFY(h.called(++calls));
            QVERIFY(h.ended(static_cast<int>(calls)));
            const std::string signed_bytes = h.wallet.messageLog().back().message;
            QVERIFY2(signed_bytes == expected,
                     qPrintable(QStringLiteral("signed %1, Widgets signs %2")
                                    .arg(QString::fromLatin1(QByteArray::fromStdString(signed_bytes).toHex()),
                                         QString::fromLatin1(QByteArray::fromStdString(expected).toHex()))));
        }
    }
}

void QmlMessageSignerTests::tooLong()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::tooLong");
    SignHarness h;
    // What the text calls 1 MB.
    QCOMPARE(MessageSigner::MAX_MESSAGE_BYTES, std::size_t{1000000});
    // The last character has two bytes in UTF-8. The second message has as many
    // characters as the limit has bytes.
    const int limit = static_cast<int>(MessageSigner::MAX_MESSAGE_BYTES);
    const QString at_limit = QString(limit - 2, QLatin1Char('a')) + QChar(0x00E9);
    const QString over = QString(limit - 1, QLatin1Char('a')) + QChar(0x00E9);
    int count = 0;
    std::size_t calls = 0;
    for (const bool verify : {false, true}) {
        const auto request = [&](const QString& message) {
            return verify ? h.signer.verify(Address(1), message, Base64(RawSignature()))
                          : h.signer.sign(Address(1), message);
        };
        QVERIFY(request(at_limit) != 0);
        QVERIFY(h.ended(++count));
        QCOMPARE(h.outcome(count - 1), verify ? MessageSigner::Verified : MessageSigner::Signed);
        QCOMPARE(h.wallet.messageCalls(), ++calls);
        QCOMPARE(h.wallet.messageLog().back().message.size(), MessageSigner::MAX_MESSAGE_BYTES);

        QVERIFY(request(over) != 0);
        QVERIFY(h.ended(++count));
        QCOMPARE(h.outcome(count - 1), MessageSigner::TooLong);
        QCOMPARE(h.text(count - 1), TOO_LONG);
        QVERIFY(h.settle());
        QCOMPARE(h.wallet.messageCalls(), calls);
    }
}

void QmlMessageSignerTests::busyAndCancel()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::busyAndCancel");
    SignHarness h;
    h.wallet.setLockState(true, true, false);
    h.hold_prompt = true;
    const quint64 other = h.gate.begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {});
    QVERIFY(other != 0);
    QVERIFY(qml_test::PumpUntil([&] { return h.prompts == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
    QCOMPARE(h.finished.count(), 0);
    QVERIFY(h.ended(1));
    QCOMPARE(h.outcome(0), MessageSigner::Busy);
    QCOMPARE(h.text(0), BUSY);
    QVERIFY(!h.signer.busy());
    QVERIFY(h.gate.cancelUnlock(other));

    // One request at a time.
    h.hold_prompt = false;
    h.cancel_prompt = true;
    QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
    QCOMPARE(h.signer.sign(Address(1), QStringLiteral("hello")), quint64{0});
    QCOMPARE(h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature())), quint64{0});
    QVERIFY(h.ended(2));
    QCOMPARE(h.outcome(1), MessageSigner::Cancelled);
    QCOMPARE(h.text(1), CANCELLED);
    QVERIFY(!h.signer.busy());
    QVERIFY(h.settle());
    QCOMPARE(h.wallet.messageCalls(), std::size_t{0});

    h.cancel_prompt = false;
    QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
    QVERIFY(h.ended(3));
    QCOMPARE(h.outcome(2), MessageSigner::Signed);
    QCOMPARE(h.wallet.messageCalls(), std::size_t{1});

    // The next request can start where the last one's end is heard.
    quint64 next = 0;
    QObject::connect(&h.signer, &MessageSigner::finished, &h.context, [&h, &next] {
        if (next == 0) next = h.signer.sign(Address(1), QStringLiteral("again"));
    });
    const quint64 id = h.signer.sign(Address(1), QStringLiteral("hello"));
    QVERIFY(id != 0);
    QVERIFY(h.ended(5));
    QCOMPARE(h.id(3), id);
    QCOMPARE(h.id(4), next);
    QCOMPARE(h.outcome(4), MessageSigner::Signed);
    QCOMPARE(h.wallet.messageLog().back().message, std::string("again"));
}

void QmlMessageSignerTests::detachAndLostConnection()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::detachAndLostConnection");

    // Detached with the passphrase prompt open.
    {
        SignHarness h;
        h.wallet.setLockState(true, true, false);
        h.hold_prompt = true;
        QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return h.prompts == 1; }, qml_test::WAIT_BOUND));
        h.detach();
        QVERIFY(!h.signer.busy());
        QCOMPARE(h.signer.sign(Address(1), QStringLiteral("hello")), quint64{0});
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
    }

    // Detached with a call held: the drain before it waits for the call.
    for (const bool verify : {false, true}) {
        SignHarness h;
        h.wallet.m_message_latch = &h.latch;
        QVERIFY((verify ? h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature()))
                        : h.signer.sign(Address(1), QStringLiteral("hello"))) != 0);
        QVERIFY(h.called(1));
        std::thread opener([&h] {
            std::this_thread::sleep_for(100ms);
            h.latch.open = true;
        });
        h.runner->drain();
        const int returned = h.wallet.m_message_returns;
        opener.join();
        QVERIFY2(returned == 1, "the drain returned while the call used the wallet");
        h.gate.detach();
        h.signer.detach();
        QVERIFY(!h.signer.busy());
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
    }

    // An answer still queued at the detach is for nobody, also not for the next
    // attachment's request.
    {
        SignHarness h;
        const quint64 old_id = h.signer.sign(QStringLiteral("no address"), QStringLiteral("hello"));
        QVERIFY(old_id != 0);
        h.detach();
        h.attach();
        h.wallet.m_message_latch = &h.latch;
        const quint64 id = h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature()));
        QVERIFY(id != 0);
        QVERIFY(id != old_id);
        QVERIFY(h.called(1));
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
        // The first request's begin and end, and the second one's begin.
        QCOMPARE(h.busy_changes.count(), 3);
        QVERIFY(h.signer.busy());
        h.latch.open = true;
        QVERIFY(h.ended(1));
        QCOMPARE(h.id(0), id);
        QCOMPARE(h.outcome(0), MessageSigner::Verified);
    }

    // Only the signer detached: what the lane or the gate still brings is for
    // nobody, and the capability ends all the same.
    for (const bool verify : {false, true}) {
        SignHarness h;
        h.wallet.setLockState(true, true, false);
        h.wallet.m_message_latch = &h.latch;
        QVERIFY((verify ? h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature()))
                        : h.signer.sign(Address(1), QStringLiteral("hello"))) != 0);
        QVERIFY(h.called(1));
        h.signer.detach();
        h.latch.open = true;
        // The answer comes with the first, and the end that it posts runs before
        // the second.
        QVERIFY(h.settle());
        QVERIFY(h.settle());
        QCOMPARE(h.finished.count(), 0);
        QCOMPARE(h.busy_changes.count(), 2);
        QCOMPARE(h.wallet.beginCalls(), verify ? 0 : 1);
        QCOMPARE(h.wallet.endCalls(), verify ? 0 : 1);
        QVERIFY(!h.wallet.capability());
        QVERIFY(!h.gate.busy());
    }
    {
        SignHarness h;
        h.wallet.setLockState(true, true, false);
        h.hold_prompt = true;
        QSignalSpy asked(&h.gate, &WalletOpGate::unlockRequested);
        QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return asked.count() == 1; }, qml_test::WAIT_BOUND));
        h.signer.detach();
        QVERIFY(h.gate.cancelUnlock(asked.at(0).at(0).toULongLong()));
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
        QCOMPARE(h.busy_changes.count(), 2);
    }

    // A lost connection is the front end's to handle: no text here.
    for (const bool verify : {false, true}) {
        SignHarness h;
        h.wallet.setLockState(true, true, false);
        h.wallet.setMessageThrow(LOST);
        QVERIFY((verify ? h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature()))
                        : h.signer.sign(Address(1), QStringLiteral("hello"))) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return h.disconnects == 1; }, qml_test::WAIT_BOUND));
        // The lane still runs: this runner's policy only counts. What the failed
        // call left there comes with the first, and a prompt which that asks for,
        // with its answer's capability, before the second is through.
        QVERIFY(h.settle());
        QVERIFY(h.settleAll());
        QCOMPARE(h.disconnects.load(), 1);
        QCOMPARE(h.finished.count(), 0);
        QCOMPARE(h.wallet.beginCalls(), verify ? 0 : 1);
        QCOMPARE(h.wallet.endCalls(), verify ? 0 : 1);
        QVERIFY(!h.wallet.capability());
    }
}

void QmlMessageSignerTests::engineDoesNotOwnTheSigner()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::engineDoesNotOwnTheSigner");
    qml_test::QueuingFrontEnd frontend;
    auto provider = std::make_unique<QmlProvider>(frontend);
    QmlProvider::install(provider.get());
    qml_test::ScopeExit uninstall([] { QmlProvider::install(nullptr); });
    const int provider_marker = provider->marker();
    const QPointer<MessageSigner> signer(&provider->messageSigner());

    bool same = false;
    int marker = -1;
    QString errors;
    {
        QQmlEngine engine;
        engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport Gridcoin.Qml\n"
                          "QtObject { property QtObject signer: MessageSigner; property int marker: MessageSigner.marker }\n",
                          QUrl(QStringLiteral("qrc:/qmltest/signerowner.qml")));
        const std::unique_ptr<QObject> object(component.create());
        errors = component.errorString();
        if (object) {
            same = object->property("signer").value<QObject*>() == signer.data();
            marker = object->property("marker").toInt();
        }
    }
    const bool alive = !signer.isNull();
    // An engine that deleted the signer would make the provider's own delete a
    // second one.
    if (!alive) (void)provider.release();
    QVERIFY2(errors.isEmpty(), qPrintable(errors));
    QVERIFY2(alive, "the engine deleted the provider's signer");
    QVERIFY2(same, "QML has another signer than the provider");
    QCOMPARE(marker, provider_marker);
}

// The runner closes when the teardown starts, at quit or after a lost
// connection. A request whose message call it refuses gets no answer, and is
// never reported as one that failed.
void QmlMessageSignerTests::refusedCallsLeaveNoAnswer()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::refusedCallsLeaveNoAnswer");

    // Closed before the request: there is none.
    {
        SignHarness h;
        h.runner->drain();
        QCOMPARE(h.signer.sign(Address(1), QStringLiteral("hello")), quint64{0});
        QCOMPARE(h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature())), quint64{0});
        QVERIFY(!h.signer.busy());
        qml_test::PumpFor(50ms);
        QCOMPARE(h.busy_changes.count(), 0);
        QCOMPARE(h.finished.count(), 0);
    }

    // Closed by whoever hears that the request began.
    {
        SignHarness h;
        QObject::connect(&h.signer, &MessageSigner::busyChanged, &h.context, [&h] {
            if (h.signer.busy()) h.runner->drain();
        });
        QCOMPARE(h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature())), quint64{0});
        QVERIFY2(!h.signer.busy(), "the refused request is still open");
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
        QCOMPARE(h.wallet.messageCalls(), std::size_t{0});
    }

    // To sign, the gate is asked then, and it refuses.
    {
        SignHarness h;
        QObject::connect(&h.signer, &MessageSigner::busyChanged, &h.context, [&h] {
            if (h.signer.busy()) h.runner->drain();
        });
        QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
        QVERIFY(h.ended(1));
        QCOMPARE(h.outcome(0), MessageSigner::Busy);
        QVERIFY2(!h.signer.busy(), "the refused request is still open");
        QCOMPARE(h.wallet.messageCalls(), std::size_t{0});
    }

    // Closed while the passphrase prompt is open, and the passphrase accepted:
    // the request stays open until the detach, which also ends the capability.
    {
        SignHarness h;
        h.wallet.setLockState(true, true, false);
        h.hold_prompt = true;
        QSignalSpy asked(&h.gate, &WalletOpGate::unlockRequested);
        QSignalSpy accepted(&h.gate, &WalletOpGate::unlockAccepted);
        QVERIFY(h.signer.sign(Address(1), QStringLiteral("hello")) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return asked.count() == 1; }, qml_test::WAIT_BOUND));
        h.runner->drain();
        QVERIFY(h.gate.answerUnlock(asked.at(0).at(0).toULongLong(), QString::fromStdString(PASSPHRASE)));
        QVERIFY(qml_test::PumpUntil([&] { return accepted.count() == 1; }, qml_test::WAIT_BOUND));
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
        QVERIFY(h.signer.busy());
        h.detach();
        QVERIFY(!h.signer.busy());
        qml_test::PumpFor(50ms);
        QCOMPARE(h.finished.count(), 0);
        QCOMPARE(h.wallet.messageCalls(), std::size_t{0});
        QCOMPARE(h.wallet.beginCalls(), 1);
        QCOMPARE(h.wallet.endCalls(), 1);
        QVERIFY(!h.wallet.capability());
    }
}

// The dialog's controls follow a binding on busy, which reads it again only
// when it is told to: an end that is not signalled leaves them disabled.
void QmlMessageSignerTests::busyIsSignalledAtEachEnd()
{
    qml_test::Watchdog watchdog("QmlMessageSignerTests::busyIsSignalledAtEachEnd");
    const std::vector<bool> once{true, false};
    {
        SignHarness h;
        // What busy was each time it was signalled.
        std::vector<bool> heard;
        QObject::connect(&h.signer, &MessageSigner::busyChanged, &h.context, [&] { heard.push_back(h.signer.busy()); });
        int count = 0;
        const auto ends = [&](quint64 id, Outcome outcome) {
            const bool told = id != 0 && h.ended(++count) && h.outcome(count - 1) == outcome && heard == once;
            heard.clear();
            return told;
        };
        const QString hello = QStringLiteral("hello");
        const QString good = Base64(RawSignature());

        const std::vector<std::pair<SignStatus, Outcome>> sign_ends{{SignStatus::OK, MessageSigner::Signed},
                                                                    {SignStatus::KeyNotAvailable, MessageSigner::Failed},
                                                                    {SignStatus::SigningFailed, MessageSigner::Failed},
                                                                    {SignStatus::Refused, MessageSigner::Failed}};
        for (const auto& row : sign_ends) {
            h.wallet.m_sign_status = row.first;
            QVERIFY2(ends(h.signer.sign(Address(1), hello), row.second), qPrintable(QString::number(static_cast<int>(row.first))));
        }
        const std::vector<std::pair<VerifyStatus, Outcome>> verify_ends{
            {VerifyStatus::OK, MessageSigner::Verified},
            {VerifyStatus::RecoverFailed, MessageSigner::BadSignature},
            {VerifyStatus::AddressMismatch, MessageSigner::NotVerified}};
        for (const auto& row : verify_ends) {
            h.wallet.m_verify_status = row.first;
            QVERIFY2(ends(h.signer.verify(Address(1), hello, good), row.second), qPrintable(QString::number(static_cast<int>(row.first))));
        }
        QVERIFY(ends(h.signer.sign(QStringLiteral("x"), hello), MessageSigner::BadAddress));
        QVERIFY(ends(h.signer.verify(Address(1), hello, QStringLiteral("!")), MessageSigner::BadSignature));
        const QString over(static_cast<int>(MessageSigner::MAX_MESSAGE_BYTES) + 1, QLatin1Char('a'));
        QVERIFY(ends(h.signer.sign(Address(1), over), MessageSigner::TooLong));

        h.wallet.setLockState(true, true, false);
        h.cancel_prompt = true;
        QVERIFY(ends(h.signer.sign(Address(1), hello), MessageSigner::Cancelled));
        h.hold_prompt = true;
        const quint64 other = h.gate.begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {});
        QVERIFY(other != 0);
        QVERIFY(qml_test::PumpUntil([&] { return h.prompts == 2; }, qml_test::WAIT_BOUND));
        QVERIFY(ends(h.signer.sign(Address(1), hello), MessageSigner::Busy));
        QVERIFY(h.gate.cancelUnlock(other));

        // The detach drops a request without an answer, and signals that too.
        // It takes no other one, also while the gate and the runner still would.
        const std::size_t calls = h.wallet.messageCalls();
        QVERIFY(h.signer.sign(Address(1), hello) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return h.prompts == 3; }, qml_test::WAIT_BOUND));
        h.signer.detach();
        QVERIFY(heard == once);
        QCOMPARE(h.signer.sign(Address(1), hello), quint64{0});
        QCOMPARE(h.signer.verify(Address(1), hello, good), quint64{0});
        QVERIFY(h.settle());
        QVERIFY(heard == once);
        QCOMPARE(h.wallet.messageCalls(), calls);
        QCOMPARE(h.finished.count(), count);
    }

    // A request that the runner refuses, closed by whoever hears that it began.
    {
        SignHarness h;
        std::vector<bool> heard;
        QObject::connect(&h.signer, &MessageSigner::busyChanged, &h.context, [&] {
            heard.push_back(h.signer.busy());
            if (h.signer.busy()) h.runner->drain();
        });
        QCOMPARE(h.signer.verify(Address(1), QStringLiteral("hello"), Base64(RawSignature())), quint64{0});
        QVERIFY(heard == once);
    }
}
