// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "walletopgatetests.h"

#include "interfacefakes_qml.h"
#include "qmltestutil.h"

#include <interfaces/wallet.h>
#include <interfaces/wallet_coin_source.h>
#include <key_io.h>
#include <logging.h>
#include <pubkey.h>
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>
#include <qt/walletmodel.h>
#include <uint256.h>

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>
#include <QTest>
#include <QThreadPool>
#include <QUrl>
#include <QVariantMap>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <initializer_list>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Method = qt_test::ScriptedWallet::Method;
using ThrowKind = qt_test::ScriptedWallet::ThrowKind;
using Owner = WalletPromptLatch::Owner;

//! The carried root's URL; these front ends never construct, so it is never
//! loaded.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

const std::string PASSPHRASE = "correct horse";
const std::string DISCONNECT = "IPC client method call interrupted by disconnect.";

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, 2s);
}

//! Waits, without processing events, until `done()` holds or `bound` passes;
//! returns done().
bool WaitNoEvents(const std::function<bool()>& done, std::chrono::milliseconds bound)
{
    const auto deadline = std::chrono::steady_clock::now() + bound;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return done();
}

QString MethodName(Method method)
{
    switch (method) {
    case Method::GetLockState: return QStringLiteral("getLockState");
    case Method::UnlockWallet: return QStringLiteral("unlockWallet");
    case Method::ElevateWallet: return QStringLiteral("elevateWallet");
    case Method::LockWallet: return QStringLiteral("lockWallet");
    case Method::RestrictToStakingOnly: return QStringLiteral("restrictToStakingOnly");
    case Method::BeginElevation: return QStringLiteral("beginElevation");
    case Method::EndElevation: return QStringLiteral("endElevation");
    case Method::FeeRate: return QStringLiteral("getTransactionFeeRate");
    case Method::SendCoins: return QStringLiteral("sendCoins");
    case Method::Op: return QStringLiteral("op");
    }
    return QString();
}

//! A valid address of the selected chain, distinct for each `b`.
QString Address(unsigned char b)
{
    return QString::fromStdString(EncodeDestination(CKeyID(uint160(std::vector<unsigned char>(20, b)))));
}

interfaces::SendCoinsResult SendResult(interfaces::SendCoinsStatus status, int64_t fee = 0)
{
    interfaces::SendCoinsResult result;
    result.status = status;
    result.fee = fee;
    if (status == interfaces::SendCoinsStatus::OK) result.txid_hex = "abcdef";
    return result;
}

//! The logged calls of the methods in `methods`, in log order.
std::vector<Method> LogOrder(const qt_test::ScriptedWallet& wallet, std::initializer_list<Method> methods)
{
    std::vector<Method> order;
    for (const qt_test::ScriptedWallet::Call& call : wallet.log()) {
        for (Method method : methods) {
            if (call.method == method) order.push_back(call.method);
        }
    }
    return order;
}

//! The logged calls of `method`, in order.
std::vector<qt_test::ScriptedWallet::Call> CallsOf(const qt_test::ScriptedWallet& wallet, Method method)
{
    std::vector<qt_test::ScriptedWallet::Call> calls;
    for (const qt_test::ScriptedWallet::Call& call : wallet.log()) {
        if (call.method == method) calls.push_back(call);
    }
    return calls;
}

//! The calls that would change the wallet's lock state for everyone.
int LockStateChanges(const qt_test::ScriptedWallet& wallet)
{
    return wallet.unlockCalls() + wallet.elevateCalls() + wallet.lockCalls() + wallet.restrictCalls();
}

//! Posts the op: a closure that logs Op on the wallet it runs against.
bool PostOp(WalletOpGate& gate, quint64 id)
{
    return gate.post(
        id, [](interfaces::Wallet& wallet) { static_cast<qt_test::ScriptedWallet&>(wallet).recordOp(); }, {});
}

//! The ids the gate granted and refused.
struct Callbacks {
    std::vector<quint64> granted;
    std::vector<std::pair<quint64, WalletOpGate::Result>> refused;
};

//! Records the grant only.
WalletOpGate::Granted RecordGrant(Callbacks& calls)
{
    return [&calls](quint64 id) { calls.granted.push_back(id); };
}

//! Records the grant and posts the op.
WalletOpGate::Granted RecordGrantAndOp(WalletOpGate& gate, Callbacks& calls)
{
    return [&gate, &calls](quint64 id) {
        calls.granted.push_back(id);
        PostOp(gate, id);
    };
}

WalletOpGate::Refused RecordRefusal(Callbacks& calls)
{
    return [&calls](quint64 id, WalletOpGate::Result result) { calls.refused.emplace_back(id, result); };
}

//! Spies on every signal of the gate.
struct Spies {
    explicit Spies(WalletOpGate& gate)
        : requested(&gate, &WalletOpGate::unlockRequested),
          failed(&gate, &WalletOpGate::unlockFailed),
          accepted(&gate, &WalletOpGate::unlockAccepted),
          finished(&gate, &WalletOpGate::finished),
          busy(&gate, &WalletOpGate::busyChanged)
    {
    }
    QSignalSpy requested;
    QSignalSpy failed;
    QSignalSpy accepted;
    QSignalSpy finished;
    QSignalSpy busy;
};

quint64 IdOf(const QSignalSpy& spy, int index)
{
    return spy.at(index).at(0).toULongLong();
}

QString UnlockTitle()
{
    return QCoreApplication::translate("AskPassphraseDialog", "Unlock wallet");
}

QString UnlockText()
{
    return QCoreApplication::translate("AskPassphraseDialog",
                                       "This operation needs your wallet passphrase. It authorises this operation "
                                       "only, and the wallet is left as it was afterwards.");
}

QString WrongText()
{
    return QCoreApplication::translate("AskPassphraseDialog",
                                       "The passphrase entered for the wallet decryption was incorrect.");
}

QString WrongNulText()
{
    return QCoreApplication::translate("AskPassphraseDialog",
                                       "The passphrase entered for the wallet decryption is incorrect. "
                                       "It contains a null character (ie - a zero byte). "
                                       "If the passphrase was set with a version of this software prior to 5.4.6, "
                                       "please try again with only the characters up to — but not including — "
                                       "the first null character. If this is successful, please set a new "
                                       "passphrase to avoid this issue in the future.");
}

QString ExpiredText()
{
    return QCoreApplication::translate("AskPassphraseDialog",
                                       "The passphrase was not accepted. The wallet also locked itself "
                                       "while you were entering it, because the unlock you had asked "
                                       "for ran out, so it is no longer unlocked for staking.");
}

QString Pass()
{
    return QString::fromStdString(PASSPHRASE);
}

//! Waits, without processing events, until the modal worker has ended every job
//! posted before this one: a passphrase check among them has returned, and its
//! outcome is posted.
bool ModalProbeNoEvents()
{
    GuiIpcWorker* const worker = GuiIpcWorker::Current(GuiIpcWorker::Role::Modal);
    if (!worker) return false;
    const std::future<void> done = worker->Post([] {});
    return done.valid() && done.wait_for(10s) == std::future_status::ready;
}

//! Keeps the lines the core logger is given while it lives.
class LogCapture
{
public:
    LogCapture()
        : m_callback(LogInstance().PushBackCallback([this](const std::string& line) {
              std::lock_guard<std::mutex> lock(m_mutex);
              m_lines.push_back(line);
          }))
    {
    }
    ~LogCapture() { LogInstance().DeleteCallback(m_callback); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    //! How many lines contain `text`.
    int count(const std::string& text) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        int n = 0;
        for (const std::string& line : m_lines) {
            if (line.find(text) != std::string::npos) ++n;
        }
        return n;
    }

private:
    mutable std::mutex m_mutex;
    std::vector<std::string> m_lines;
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! The wallet's lock state when a case starts.
enum class Wallet { Unencrypted, Locked, StakingOnly, Unlocked };

//! A front end whose gate is attached to a scripted wallet. The modal worker is
//! made after the wallet and before the front end, as main() makes it before
//! either: it ends its last job before the wallet goes.
struct GateFixture {
    explicit GateFixture(Wallet state, bool with_worker = true)
    {
        wallet.setPassphrase(PASSPHRASE);
        wallet.setLockState(state != Wallet::Unencrypted, state == Wallet::Locked, state == Wallet::StakingOnly);
        if (with_worker) worker.emplace(GuiIpcWorker::Role::Modal);
        fe.emplace(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        gate().attach(wallet_ptr, fe->callRunner());
        spies.emplace(gate());
    }
    ~GateFixture()
    {
        // Whatever a failed check left behind: nothing may stay held.
        latch.open = true;
        fe->detachModels();
    }
    GateFixture(const GateFixture&) = delete;
    GateFixture& operator=(const GateFixture&) = delete;

    WalletOpGate& gate() { return fe->provider().walletOps(); }

    //! Begins a send request and pumps until the passphrase has been asked for
    //! once more; returns its id, or 0.
    quint64 ask(const WalletOpGate::Granted& on_granted)
    {
        const int before = spies->requested.count();
        const quint64 id = gate().begin(CapabilityKind::Send, on_granted, RecordRefusal(calls));
        if (id == 0) return 0;
        const bool asked = qml_test::PumpUntil([&] { return spies->requested.count() == before + 1; }, 2s);
        return asked && IdOf(spies->requested, before) == id ? id : 0;
    }

    //! ask(), then the right passphrase; returns the id once it is granted.
    quint64 grant()
    {
        const size_t before = calls.granted.size();
        const quint64 id = ask(RecordGrant(calls));
        if (id == 0 || !gate().answerUnlock(id, Pass())) return 0;
        return qml_test::PumpUntil([&] { return calls.granted.size() == before + 1; }, 2s) ? id : 0;
    }

    std::shared_ptr<qt_test::ScriptedWallet> wallet_ptr{std::make_shared<qt_test::ScriptedWallet>()};
    qt_test::ScriptedWallet& wallet{*wallet_ptr};
    //! For a case to hold a wallet call with.
    qt_test::FakeLatch latch;
    std::atomic<int> disconnects{0};
    std::optional<GuiIpcWorker> worker;
    std::optional<qml_test::CountingQuitFrontEnd> fe;
    std::optional<Spies> spies;
    Callbacks calls;
};

} // namespace

void QmlWalletOpGateTests::cleanup()
{
    QVERIFY2(GuiIpcWorker::Current(GuiIpcWorker::Role::Modal) == nullptr, "a test left a modal worker");
}

// From each lock state that needs a passphrase, an operation begins one
// capability of its own kind, runs, and ends it. The gate makes no call that
// locks or unlocks the wallet itself.
void QmlWalletOpGateTests::operationRunsUnderOneCapability()
{
    const std::thread::id gui = std::this_thread::get_id();

    for (const Wallet state : {Wallet::Locked, Wallet::StakingOnly}) {
        GateFixture fx(state);
        const interfaces::WalletLockState before = fx.wallet.lockState();

        const quint64 id = fx.gate().begin(CapabilityKind::SignMessage, RecordGrantAndOp(fx.gate(), fx.calls),
                                           RecordRefusal(fx.calls));
        QVERIFY(id != 0);
        QVERIFY(fx.gate().busy());
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->requested.count() == 1; }, 2s));
        QCOMPARE(IdOf(fx.spies->requested, 0), id);
        QCOMPARE(fx.spies->requested.at(0).at(1).toString(), UnlockTitle());
        QCOMPARE(fx.spies->requested.at(0).at(2).toString(), UnlockText());
        QCOMPARE(fx.wallet.opCalls(), 0);

        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(qml_test::PumpUntil([&] { return fx.wallet.opCalls() == 1 || fx.spies->failed.count() == 1; }, 2s));
        QCOMPARE(fx.wallet.unlockCalls(), 0);
        QCOMPARE(fx.spies->failed.count(), 0);
        QCOMPARE(fx.spies->accepted.count(), 1);
        QCOMPARE(fx.calls.granted, std::vector<quint64>{id});

        fx.gate().end(id);
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(LogOrder(fx.wallet, {Method::BeginElevation, Method::Op, Method::EndElevation}),
                 (std::vector<Method>{Method::BeginElevation, Method::Op, Method::EndElevation}));
        QCOMPARE(LockStateChanges(fx.wallet), 0);
        const std::vector<qt_test::ScriptedWallet::Call> begins = CallsOf(fx.wallet, Method::BeginElevation);
        QVERIFY(begins[0].kind == CapabilityKind::SignMessage);
        QCOMPARE(begins[0].passphrase, PASSPHRASE);
        QVERIFY(begins[0].thread != gui);
        QVERIFY(CallsOf(fx.wallet, Method::EndElevation)[0].thread != gui);
        QVERIFY(!fx.wallet.capability().has_value());
        QCOMPARE(fx.wallet.lockState().locked, before.locked);
        QCOMPARE(fx.wallet.lockState().unlocked_for_staking_only, before.unlocked_for_staking_only);
        QCOMPARE(fx.spies->finished.count(), 1);
        QCOMPARE(IdOf(fx.spies->finished, 0), id);
        QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Completed);
        QVERIFY(!fx.gate().busy());
        QVERIFY(fx.calls.refused.empty());
    }
}

// An unencrypted or fully unlocked wallet is granted with no prompt and no
// capability.
void QmlWalletOpGateTests::openWalletIsGrantedAtOnce()
{
    for (const Wallet state : {Wallet::Unencrypted, Wallet::Unlocked}) {
        GateFixture fx(state);

        const quint64 id =
            fx.gate().begin(CapabilityKind::Send, RecordGrantAndOp(fx.gate(), fx.calls), RecordRefusal(fx.calls));
        QVERIFY(id != 0);
        QVERIFY(qml_test::PumpUntil([&] { return fx.wallet.opCalls() == 1; }, 2s));
        fx.gate().end(id);
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(fx.spies->requested.count(), 0);
        QCOMPARE(fx.wallet.beginCalls(), 0);
        QCOMPARE(fx.wallet.endCalls(), 0);
        QCOMPARE(LockStateChanges(fx.wallet), 0);
        QCOMPARE(fx.spies->finished.count(), 1);
    }
}

void QmlWalletOpGateTests::beginReturnsBeforeTheRead()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::beginReturnsBeforeTheRead");
    GateFixture fx(Wallet::Locked);

    fx.wallet.m_read_latch = &fx.latch;
    std::thread opener([&fx] {
        std::this_thread::sleep_for(2s);
        fx.latch.open = true;
    });
    qml_test::ScopeExit join_opener([&opener] { opener.join(); });

    const auto start = std::chrono::steady_clock::now();
    const quint64 id = fx.gate().begin(CapabilityKind::Send, RecordGrant(fx.calls), RecordRefusal(fx.calls));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    QVERIFY(id != 0);
    QVERIFY2(elapsed < 1s, qPrintable(QStringLiteral("begin() took %1 ms").arg(elapsed.count())));
    QCOMPARE(fx.spies->requested.count(), 0);

    // The request follows the read, which follows the latch.
    QVERIFY(qml_test::PumpUntil([&] { return fx.spies->requested.count() == 1; }, 5s));
    QVERIFY(fx.latch.open);
    QCOMPARE(IdOf(fx.spies->requested, 0), id);
}

void QmlWalletOpGateTests::cancelBeforeAnswer()
{
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
    QVERIFY(id != 0);

    QVERIFY(fx.gate().cancelUnlock(id));
    QCOMPARE(fx.spies->finished.count(), 1);
    QCOMPARE(IdOf(fx.spies->finished, 0), id);
    QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Cancelled);
    QCOMPARE(fx.calls.refused.size(), size_t{1});
    QCOMPARE(fx.calls.refused[0].first, id);
    QCOMPARE(fx.calls.refused[0].second, WalletOpGate::Cancelled);
    QVERIFY(SerialProbe(fx.fe->callRunner()));
    QCOMPARE(fx.wallet.beginCalls(), 0);
    QCOMPARE(fx.wallet.endCalls(), 0);
    QCOMPARE(fx.wallet.opCalls(), 0);
    QVERIFY(!fx.gate().busy());
}

// The connection to the core is lost.
void QmlWalletOpGateTests::disconnectDuringUnlock()
{
    const std::thread::id gui = std::this_thread::get_id();

    // During the passphrase check: the loss is reported once, no failure is
    // shown, and nothing escapes.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
        QVERIFY(id != 0);
        fx.wallet.setThrow(Method::BeginElevation, ThrowKind::Runtime, DISCONNECT);
        fx.wallet.setThrow(Method::EndElevation, ThrowKind::Runtime, DISCONNECT);
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(qml_test::PumpUntil([&] { return fx.disconnects.load() == 1; }, 2s));
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        fx.fe->detachModels();
        QCOMPARE(fx.disconnects.load(), 1);
        QVERIFY(qml_test::g_rethrown.empty());
        QVERIFY(qml_test::g_failed.empty());
        QCOMPARE(fx.spies->failed.count(), 0);
        QCOMPARE(fx.spies->accepted.count(), 0);
        QCOMPARE(fx.spies->finished.count(), 0);
        QVERIFY(fx.wallet.endCalls() <= 1);
    }

    // During the operation: the capability is ended on the worker before the
    // loss is classified, and detach ends nothing more.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        QVERIFY(fx.gate().post(id, [](interfaces::Wallet&) { throw std::runtime_error(DISCONNECT); }, {}));
        QVERIFY(qml_test::PumpUntil([&] { return fx.disconnects.load() == 1; }, 2s));
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        const int ends_before_detach = fx.wallet.endCalls();

        fx.fe->detachModels();
        const std::vector<qt_test::ScriptedWallet::Call> ends = CallsOf(fx.wallet, Method::EndElevation);
        QCOMPARE(ends.size(), size_t{1});
        QVERIFY2(ends[0].thread != gui, "the capability was ended on the GUI thread");
        QCOMPARE(ends_before_detach, 1);
        QVERIFY(qml_test::g_rethrown.empty());
    }
}

// Any other exception from the check is the runner's to classify, as fatal.
void QmlWalletOpGateTests::throwingAnswerIsHandedToThePolicy()
{
    QVERIFY2(qml_test::g_failed.empty(), "an earlier test left a failure");
    qml_test::ScopeExit clear_failed([] { qml_test::g_failed.clear(); });

    for (const ThrowKind kind : {ThrowKind::Runtime, ThrowKind::NonStd}) {
        qml_test::g_failed.clear();
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
        QVERIFY(id != 0);
        fx.wallet.setThrow(Method::BeginElevation, kind, "boom");
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(qml_test::PumpUntil([] { return qml_test::g_failed.size() == 1; }, 2s));
        QCOMPARE(QString::fromStdString(qml_test::g_failed.front().first),
                 kind == ThrowKind::Runtime ? QStringLiteral("boom") : QStringLiteral("<non-std>"));
        QCOMPARE(fx.disconnects.load(), 0);
        QCOMPARE(fx.spies->failed.count(), 0);
        QCOMPARE(fx.spies->accepted.count(), 0);
        QVERIFY(!fx.wallet.capability().has_value());
    }
}

void QmlWalletOpGateTests::secondBeginIsBusy()
{
    GateFixture fx(Wallet::Locked);
    Callbacks second_calls;
    const auto second = [&] {
        return fx.gate().begin(CapabilityKind::Send, RecordGrant(second_calls), RecordRefusal(second_calls));
    };

    // While the first request waits for its answer.
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);
    QCOMPARE(second(), quint64{0});
    qml_test::PumpFor(100ms);
    QCOMPARE(fx.spies->requested.count(), 1);

    // Granted, with no op posted yet and no end.
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(qml_test::PumpUntil([&] { return fx.calls.granted.size() == 1; }, 2s));
    QCOMPARE(second(), quint64{0});

    QVERIFY(PostOp(fx.gate(), id));
    fx.gate().end(id);
    QVERIFY(SerialProbe(fx.fe->callRunner()));
    QCOMPARE(LogOrder(fx.wallet, {Method::BeginElevation, Method::Op, Method::EndElevation}),
             (std::vector<Method>{Method::BeginElevation, Method::Op, Method::EndElevation}));
    QVERIFY(second_calls.granted.empty());
    QVERIFY(second_calls.refused.empty());
}

void QmlWalletOpGateTests::wrongPassphraseKeepsRequest()
{
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
    QVERIFY(id != 0);

    QVERIFY(fx.gate().answerUnlock(id, QStringLiteral("wrong")));
    QVERIFY(qml_test::PumpUntil([&] { return fx.spies->failed.count() == 1; }, 2s));
    QCOMPARE(IdOf(fx.spies->failed, 0), id);
    QCOMPARE(fx.spies->failed.at(0).at(1).value<WalletOpGate::Failure>(), WalletOpGate::WrongPassphrase);
    QCOMPARE(fx.spies->failed.at(0).at(2).toString(), WrongText());
    QCOMPARE(fx.wallet.opCalls(), 0);
    QCOMPARE(fx.spies->finished.count(), 0);

    // The request still waits for an answer.
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(qml_test::PumpUntil([&] { return fx.wallet.opCalls() == 1; }, 2s));
    QCOMPARE(fx.spies->accepted.count(), 1);
    QCOMPARE(IdOf(fx.spies->accepted, 0), id);
    QCOMPARE(fx.wallet.beginCalls(), 2);
}

void QmlWalletOpGateTests::wrongPassphraseWithZeroByte()
{
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);

    const QString with_zero = QStringLiteral("ab") + QString(QChar(0)) + QStringLiteral("cd");
    QVERIFY(fx.gate().answerUnlock(id, with_zero));
    QVERIFY(qml_test::PumpUntil([&] { return fx.spies->failed.count() == 1; }, 2s));
    QCOMPARE(fx.spies->failed.at(0).at(1).value<WalletOpGate::Failure>(), WalletOpGate::WrongPassphraseNul);
    QCOMPARE(fx.spies->failed.at(0).at(2).toString(), WrongNulText());
    const std::vector<qt_test::ScriptedWallet::Call> begins = CallsOf(fx.wallet, Method::BeginElevation);
    QCOMPARE(begins.size(), size_t{1});
    QCOMPARE(begins[0].passphrase, std::string("ab\0cd", 5));
}

// A wallet that was unlocked for staking locks itself while the prompt is open.
void QmlWalletOpGateTests::stakingUnlockRunsOutDuringThePrompt()
{
    // A wrong passphrase is then told both things.
    {
        GateFixture fx(Wallet::StakingOnly);
        const quint64 id = fx.ask(RecordGrant(fx.calls));
        QVERIFY(id != 0);
        fx.wallet.setLockState(true, true, false);
        QVERIFY(fx.gate().answerUnlock(id, QStringLiteral("wrong")));
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->failed.count() == 1; }, 2s));
        QCOMPARE(fx.spies->failed.at(0).at(1).value<WalletOpGate::Failure>(), WalletOpGate::ExpiredDuringPrompt);
        QCOMPARE(fx.spies->failed.at(0).at(2).toString(), ExpiredText());
    }

    // The right one is accepted.
    {
        GateFixture fx(Wallet::StakingOnly);
        const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
        QVERIFY(id != 0);
        fx.wallet.setLockState(true, true, false);
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(qml_test::PumpUntil([&] { return fx.wallet.opCalls() == 1; }, 2s));
        fx.gate().end(id);
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(fx.spies->failed.count(), 0);
        QVERIFY(fx.wallet.lockState().locked);
    }

    // A wallet that was locked from the start did not lock itself.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.ask(RecordGrant(fx.calls));
        QVERIFY(id != 0);
        QVERIFY(fx.gate().answerUnlock(id, QStringLiteral("wrong")));
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->failed.count() == 1; }, 2s));
        QCOMPARE(fx.spies->failed.at(0).at(1).value<WalletOpGate::Failure>(), WalletOpGate::WrongPassphrase);
    }
}

void QmlWalletOpGateTests::pooledLaneDoesNotBlockGate()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::pooledLaneDoesNotBlockGate");
    qml_test::Latch pool_latch;
    GateFixture fx(Wallet::Locked);
    qml_test::ScopeExit unlatch([&pool_latch] {
        pool_latch.open = true;
        QThreadPool::globalInstance()->waitForDone();
    });

    // Every pooled thread held.
    const int threads = QThreadPool::globalInstance()->maxThreadCount();
    for (int i = 0; i < threads; ++i) {
        QVERIFY(fx.fe->callRunner().postPooled([&pool_latch] { pool_latch.wait(); }, {}));
    }

    QVERIFY2(fx.ask(RecordGrant(fx.calls)) != 0, "the gate's read waited for the pooled lane");
}

// The passphrase check holds up no other call of the module: the serial lane
// goes on while the wallet makes it wait.
void QmlWalletOpGateTests::runningAnswerLeavesTheSerialLaneFree()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::runningAnswerLeavesTheSerialLaneFree");
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);

    fx.wallet.m_begin_latch = &fx.latch;
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));
    QVERIFY2(SerialProbe(fx.fe->callRunner()), "a serial call waited for the passphrase check");
    QVERIFY(!fx.latch.open);
    QCOMPARE(fx.spies->accepted.count(), 0);

    fx.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return fx.calls.granted.size() == 1; }, 2s));
}

// Without a modal worker nothing can check the passphrase: the answer reports as
// one that failed, and the request goes on waiting.
void QmlWalletOpGateTests::answerWithoutAWorkerFails()
{
    QVERIFY(GuiIpcWorker::Current(GuiIpcWorker::Role::Modal) == nullptr);
    GateFixture fx(Wallet::Locked, /*with_worker=*/false);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);

    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QCOMPARE(fx.spies->failed.count(), 0);
    QVERIFY2(qml_test::PumpUntil([&] { return fx.spies->failed.count() == 1; }, 2s), "no failure was reported");
    QCOMPARE(fx.spies->failed.at(0).at(2).toString(), WrongText());
    QCOMPARE(fx.wallet.beginCalls(), 0);
    qml_test::PumpFor(50ms);
    QCOMPARE(fx.spies->failed.count(), 1);

    // Declared inside the case, so it goes before the wallet; the answer has
    // been delivered by then.
    {
        GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(qml_test::PumpUntil([&] { return fx.calls.granted.size() == 1; }, 2s));
    }
    QCOMPARE(fx.wallet.beginCalls(), 1);
}

void QmlWalletOpGateTests::staleIdRefused()
{
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);
    QVERIFY(fx.gate().cancelUnlock(id));
    QCOMPARE(fx.spies->finished.count(), 1);

    // The finished request answers nothing.
    QVERIFY(!fx.gate().answerUnlock(id, Pass()));
    QVERIFY(!fx.gate().cancelUnlock(id));
    QVERIFY(!fx.gate().reauthorize(id, QStringLiteral("again")));
    QVERIFY(ModalProbeNoEvents());
    QCOMPARE(fx.wallet.beginCalls(), 0);

    // Nor does it answer for the next request.
    const quint64 id2 = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id2 != 0);
    QVERIFY(id2 != id);
    QVERIFY(!fx.gate().answerUnlock(id, Pass()));
    QVERIFY(ModalProbeNoEvents());
    QCOMPARE(fx.wallet.beginCalls(), 0);
    QVERIFY(fx.calls.granted.empty());
}

// A granted request is still open at quit.
void QmlWalletOpGateTests::heldLeaseReleasedAtDetach()
{
    // Not ended: detach ends the capability.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        QVERIFY(PostOp(fx.gate(), id));
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(fx.wallet.endCalls(), 0);

        fx.fe->detachModels();
        QCOMPARE(fx.wallet.endCalls(), 1);
        QVERIFY(!fx.wallet.capability().has_value());
        QVERIFY(!fx.gate().busy());
        QCOMPARE(fx.spies->finished.count(), 0);
        QVERIFY(fx.calls.refused.empty());
    }

    // Ended already: detach ends nothing more.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        fx.gate().end(id);
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(fx.wallet.endCalls(), 1);

        fx.fe->detachModels();
        QCOMPARE(fx.wallet.endCalls(), 1);
    }
}

// The quit does not wait for a passphrase check that does not see the cancel, as
// one served by another process does not. What it then gets is ended by the
// check itself.
void QmlWalletOpGateTests::detachDoesNotWaitForTheAnswer()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::detachDoesNotWaitForTheAnswer");
    const std::thread::id gui = std::this_thread::get_id();
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
    QVERIFY(id != 0);

    fx.wallet.m_ignore_cancel = true;
    fx.wallet.m_begin_latch = &fx.latch;
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));

    // Lets a detach that waits come back, so that it fails the check below.
    std::atomic<bool> detached{false};
    std::thread opener([&] {
        WaitNoEvents([&detached] { return detached.load(); }, 5s);
        fx.latch.open = true;
    });
    fx.fe->detachModels();
    const bool returned_while_blocked = !fx.latch.open;
    // The check looks for a cancel only while it is blocked.
    const bool cancelled = WaitNoEvents([&] { return fx.wallet.m_saw_cancel.load(); }, 2s);
    detached = true;
    opener.join();

    QVERIFY2(returned_while_blocked, "detach waited for the passphrase check");
    QVERIFY(ModalProbeNoEvents());
    QVERIFY(cancelled);
    const std::vector<qt_test::ScriptedWallet::Call> ends = CallsOf(fx.wallet, Method::EndElevation);
    QCOMPARE(ends.size(), size_t{1});
    QVERIFY(ends[0].thread != gui);
    QVERIFY(!fx.wallet.capability().has_value());
    QVERIFY(fx.wallet.lockState().locked);

    qml_test::PumpFor(50ms);
    QCOMPARE(fx.spies->accepted.count(), 0);
    QCOMPARE(fx.spies->failed.count(), 0);
    QCOMPARE(fx.spies->finished.count(), 0);
    QVERIFY(fx.calls.granted.empty());
    QVERIFY(fx.calls.refused.empty());
}

// A check that sees the cancel stops waiting, as in the single-process build.
void QmlWalletOpGateTests::detachCancelsTheRunningAnswer()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::detachCancelsTheRunningAnswer");
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);
    fx.wallet.m_begin_latch = &fx.latch;
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));

    fx.fe->detachModels();
    QVERIFY2(ModalProbeNoEvents(), "the cancelled check went on waiting");
    QVERIFY(!fx.latch.open);
    QVERIFY(fx.wallet.m_saw_cancel);
    QCOMPARE(fx.wallet.endCalls(), 0);
}

// The answer was accepted, and its outcome is still in the event queue.
void QmlWalletOpGateTests::undeliveredAnswerIsEndedAtDetach()
{
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
    QVERIFY(id != 0);
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(ModalProbeNoEvents());
    QVERIFY(fx.wallet.capability().has_value());
    QCOMPARE(fx.wallet.endCalls(), 0);

    fx.fe->detachModels();
    QCOMPARE(fx.wallet.endCalls(), 1);
    qml_test::PumpFor(50ms);
    QCOMPARE(fx.wallet.endCalls(), 1);
    QVERIFY(!fx.wallet.capability().has_value());
    QCOMPARE(fx.spies->accepted.count(), 0);
    QCOMPARE(fx.spies->finished.count(), 0);
    QVERIFY(fx.calls.granted.empty());
}

// The check throws after detach: its text is logged, and nobody is told.
void QmlWalletOpGateTests::answerThrowsAfterDetach()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::answerThrowsAfterDetach");
    LogCapture log;
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);
    fx.wallet.m_ignore_cancel = true;
    fx.wallet.m_begin_latch = &fx.latch;
    fx.wallet.setThrow(Method::BeginElevation, ThrowKind::Runtime, DISCONNECT);
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    const std::shared_ptr<const std::atomic<int>> posts = fx.gate().answerPosts();
    QVERIFY(posts != nullptr);
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));

    fx.fe->detachModels();
    fx.latch.open = true;
    QVERIFY(ModalProbeNoEvents());
    qml_test::PumpFor(50ms);
    QCOMPARE(log.count(DISCONNECT), 1);
    QCOMPARE(posts->load(), 0);
    QCOMPARE(fx.disconnects.load(), 0);
    QVERIFY(qml_test::g_failed.empty());
    QVERIFY(qml_test::g_rethrown.empty());
}

// A gate that goes without a detach is not posted to.
void QmlWalletOpGateTests::destroyedGateIsNotPostedTo()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::destroyedGateIsNotPostedTo");
    GateFixture fx(Wallet::Locked);
    WalletPromptLatch latch;
    auto gate = std::make_unique<WalletOpGate>(77, latch);
    gate->attach(fx.wallet_ptr, fx.fe->callRunner());
    QSignalSpy requested(gate.get(), &WalletOpGate::unlockRequested);
    const quint64 id = gate->begin(CapabilityKind::Send, RecordGrant(fx.calls), RecordRefusal(fx.calls));
    QVERIFY(id != 0);
    QVERIFY(qml_test::PumpUntil([&] { return requested.count() == 1; }, 2s));

    fx.wallet.m_ignore_cancel = true;
    fx.wallet.m_begin_latch = &fx.latch;
    QVERIFY(gate->answerUnlock(id, Pass()));
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));
    const std::shared_ptr<const std::atomic<int>> posts = gate->answerPosts();
    QVERIFY(posts != nullptr);

    gate.reset();
    fx.latch.open = true;
    QVERIFY(ModalProbeNoEvents());
    QCOMPARE(posts->load(), 0);
    QCOMPARE(fx.wallet.endCalls(), 1);
}

// After detach only a running check may own the wallet for the module. In the split
// build a proxy left behind keeps the connection's event loop, and the quit hangs.
void QmlWalletOpGateTests::detachDropsTheWallet()
{
    enum class At { AnswerBlocked, AnswerUndelivered, Granted };

    for (const At at : {At::AnswerBlocked, At::AnswerUndelivered, At::Granted}) {
        qml_test::Watchdog watchdog("QmlWalletOpGateTests::detachDropsTheWallet");
        qt_test::FakeLatch begin_latch;
        std::atomic<int> disconnects{0};
        GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&] {
            begin_latch.open = true;
            fe.detachModels();
        });
        WalletOpGate& gate = fe.provider().walletOps();
        Spies spies(gate);
        Callbacks calls;

        auto owner = std::make_shared<qt_test::ScriptedWallet>();
        // Used only while something owns the wallet.
        qt_test::ScriptedWallet& wallet = *owner;
        const std::weak_ptr<qt_test::ScriptedWallet> alive = owner;
        wallet.setPassphrase(PASSPHRASE);
        wallet.setLockState(true, true, false);
        gate.attach(std::move(owner), fe.callRunner());
        QVERIFY(!alive.expired());

        const quint64 id = gate.begin(CapabilityKind::Send, RecordGrant(calls), RecordRefusal(calls));
        QVERIFY(id != 0);
        QVERIFY(qml_test::PumpUntil([&] { return spies.requested.count() == 1; }, 2s));
        if (at == At::AnswerBlocked) {
            wallet.m_ignore_cancel = true;
            wallet.m_begin_latch = &begin_latch;
        }
        QVERIFY(gate.answerUnlock(id, Pass()));
        if (at == At::AnswerBlocked) {
            QVERIFY(WaitNoEvents([&] { return wallet.beginCalls() == 1; }, 2s));
        } else {
            QVERIFY(ModalProbeNoEvents());
        }
        if (at == At::Granted) {
            QVERIFY(qml_test::PumpUntil([&] { return calls.granted.size() == 1; }, 2s));
        }

        // No events are processed from here on.
        fe.detachModels();
        if (at == At::AnswerBlocked) {
            QVERIFY(!alive.expired());
            begin_latch.open = true;
            QVERIFY(ModalProbeNoEvents());
        }
        QVERIFY2(alive.expired(),
                 qPrintable(QStringLiteral("something still owns the wallet (state %1)").arg(static_cast<int>(at))));
    }
}

void QmlWalletOpGateTests::releaseRunsAfterLastOp()
{
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.grant();
    QVERIFY(id != 0);

    // The first op takes a while, so both ops are still queued or running
    // when end() is called.
    QVERIFY(fx.gate().post(
        id,
        [](interfaces::Wallet& w) {
            std::this_thread::sleep_for(100ms);
            static_cast<qt_test::ScriptedWallet&>(w).recordOp();
        },
        {}));
    QVERIFY(PostOp(fx.gate(), id));
    fx.gate().end(id);
    QVERIFY(SerialProbe(fx.fe->callRunner()));
    QCOMPARE(LogOrder(fx.wallet, {Method::Op, Method::EndElevation}),
             (std::vector<Method>{Method::Op, Method::Op, Method::EndElevation}));
}

void QmlWalletOpGateTests::droppedReleaseIsMadeUp()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::droppedReleaseIsMadeUp");
    GateFixture fx(Wallet::Locked);
    std::atomic<bool> op_started{false};
    const quint64 id = fx.grant();
    QVERIFY(id != 0);

    // The op holds the serial lane, so end()'s release is queued behind it;
    // the moved generation then drops the release.
    QVERIFY(fx.gate().post(
        id,
        [&fx, &op_started](interfaces::Wallet& w) {
            op_started = true;
            fx.latch.wait();
            static_cast<qt_test::ScriptedWallet&>(w).recordOp();
        },
        {}));
    QVERIFY(WaitNoEvents([&] { return op_started.load(); }, 2s));
    fx.gate().end(id);
    QCOMPARE(fx.spies->finished.count(), 1);
    fx.fe->callRunner().bumpGeneration();
    fx.latch.open = true;
    QVERIFY(SerialProbe(fx.fe->callRunner()));
    QCOMPARE(fx.wallet.opCalls(), 1);
    QCOMPARE(fx.wallet.endCalls(), 0);

    // The next request makes the release up before its own read, so the read
    // finds the wallet locked again.
    QVERIFY(fx.ask(RecordGrant(fx.calls)) != 0);
    QCOMPARE(LogOrder(fx.wallet, {Method::GetLockState, Method::EndElevation}),
             (std::vector<Method>{Method::GetLockState, Method::EndElevation, Method::GetLockState}));

    fx.fe->detachModels();
    QCOMPARE(fx.wallet.endCalls(), 1);
}

// Cancelled while the check runs. The wallet sees the cancel and stops waiting;
// a capability it begins anyway is ended before anything can use it.
void QmlWalletOpGateTests::cancelDuringRunningAnswer()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::cancelDuringRunningAnswer");
    const std::thread::id gui = std::this_thread::get_id();

    // The wallet honours the cancel.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
        QVERIFY(id != 0);
        fx.wallet.m_begin_latch = &fx.latch;
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));
        QVERIFY(fx.gate().cancelUnlock(id));
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->finished.count() == 1; }, 2s));
        QVERIFY(!fx.latch.open);
        QVERIFY(fx.wallet.m_saw_cancel);
        QCOMPARE(fx.wallet.endCalls(), 0);
    }

    // The check goes on, and accepts.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
        QVERIFY(id != 0);
        fx.wallet.m_ignore_cancel = true;
        fx.wallet.m_begin_latch = &fx.latch;
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));
        QVERIFY(fx.gate().cancelUnlock(id));
        const std::future<void> behind = fx.worker->Post([] {});
        fx.latch.open = true;

        // The check read the cancel and ended the capability itself: that has
        // happened by the time the job behind it ends, before any event is
        // processed.
        QVERIFY(behind.wait_for(10s) == std::future_status::ready);
        QCOMPARE(fx.wallet.endCalls(), 1);

        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->finished.count() == 1; }, 2s));
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(fx.wallet.beginCalls(), 1);
        QCOMPARE(fx.wallet.endCalls(), 1);
        QVERIFY(CallsOf(fx.wallet, Method::EndElevation)[0].thread != gui);
        QCOMPARE(fx.wallet.opCalls(), 0);
        QCOMPARE(fx.spies->accepted.count(), 0);
        QCOMPARE(IdOf(fx.spies->finished, 0), id);
        QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Cancelled);
        QCOMPARE(fx.calls.refused.size(), size_t{1});
        QVERIFY(!fx.gate().busy());
    }

    // Cancelled before the check began: the wallet is not called at all.
    {
        GateFixture fx(Wallet::Locked);
        const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
        QVERIFY(id != 0);
        // Holds the worker, so that the check waits behind it. A case that
        // leaves early breaks the promise, which frees the worker too.
        std::promise<void> release;
        const std::future<void> held =
            fx.worker->Post([wait = release.get_future().share()] { wait.wait(); });
        QVERIFY(held.valid());
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(fx.gate().cancelUnlock(id));
        release.set_value();
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->finished.count() == 1; }, 2s));
        QCOMPARE(IdOf(fx.spies->finished, 0), id);
        QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Cancelled);
        QCOMPARE(fx.wallet.beginCalls(), 0);
        QCOMPARE(fx.wallet.endCalls(), 0);
        QCOMPARE(fx.spies->accepted.count(), 0);
        QCOMPARE(fx.calls.refused.size(), size_t{1});
        QVERIFY(!fx.gate().busy());
    }
}

void QmlWalletOpGateTests::cancelDuringFailingAnswer()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::cancelDuringFailingAnswer");
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
    QVERIFY(id != 0);

    fx.wallet.m_ignore_cancel = true;
    fx.wallet.m_begin_latch = &fx.latch;
    QVERIFY(fx.gate().answerUnlock(id, QStringLiteral("wrong")));
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));
    QVERIFY(fx.gate().cancelUnlock(id));
    fx.latch.open = true;

    QVERIFY2(qml_test::PumpUntil([&] { return fx.spies->finished.count() == 1; }, 2s),
             "a cancel during a failing answer did not end the request");
    QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Cancelled);
    QCOMPARE(fx.spies->failed.count(), 0);
    QVERIFY(!fx.gate().busy());
    QVERIFY(fx.ask(RecordGrant(fx.calls)) != 0);
    QCOMPARE(fx.wallet.endCalls(), 0);
}

// Cancelled after the check has returned, having read no cancel; its outcome
// waits in the event queue.
void QmlWalletOpGateTests::cancelAfterTheAnswerReturned()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::cancelAfterTheAnswerReturned");
    const std::thread::id gui = std::this_thread::get_id();
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.ask(RecordGrantAndOp(fx.gate(), fx.calls));
    QVERIFY(id != 0);
    QVERIFY(fx.gate().answerUnlock(id, Pass()));
    QVERIFY(ModalProbeNoEvents());
    QCOMPARE(fx.wallet.beginCalls(), 1);
    QCOMPARE(fx.wallet.endCalls(), 0);
    QVERIFY(fx.gate().cancelUnlock(id));

    qml_test::PumpUntil([&] { return fx.spies->finished.count() == 1 && fx.wallet.endCalls() == 1; }, 2s);
    QCOMPARE(fx.spies->accepted.count(), 0);
    QCOMPARE(fx.wallet.opCalls(), 0);
    QCOMPARE(fx.spies->finished.count(), 1);
    QCOMPARE(IdOf(fx.spies->finished, 0), id);
    QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Cancelled);
    QVERIFY(!fx.gate().busy());
    const std::vector<qt_test::ScriptedWallet::Call> ends = CallsOf(fx.wallet, Method::EndElevation);
    QCOMPARE(ends.size(), size_t{1});
    QVERIFY2(ends[0].thread != gui, "the cancelled answer's capability was ended on the GUI thread");
}

void QmlWalletOpGateTests::promptLatchShared()
{
    GateFixture fx(Wallet::Locked);
    WalletPromptLatch& latch = fx.fe->provider().walletPromptLatch();

    // Another passphrase prompt holds the latch: the gate asks nothing.
    QVERIFY(latch.tryAcquire(Owner::Security));
    QCOMPARE(fx.gate().begin(CapabilityKind::Send, RecordGrant(fx.calls), RecordRefusal(fx.calls)), quint64{0});
    qml_test::PumpFor(100ms);
    QCOMPARE(fx.spies->requested.count(), 0);
    QCOMPARE(fx.wallet.lockStateCalls(), 0);
    QVERIFY(!fx.gate().busy());
    latch.release(Owner::Security);

    // A gate request holds it against the other prompts until it finishes.
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);
    QVERIFY(!latch.tryAcquire(Owner::Security));
    QVERIFY(fx.gate().cancelUnlock(id));
    QCOMPARE(fx.spies->finished.count(), 1);
    QVERIFY(latch.tryAcquire(Owner::Security));
    latch.release(Owner::Security);

    // Another owner's release does not free the gate's hold.
    QVERIFY(fx.gate().begin(CapabilityKind::Send, RecordGrant(fx.calls), RecordRefusal(fx.calls)) != 0);
    latch.release(Owner::Security);
    QVERIFY(latch.busy());
    QVERIFY(latch.heldBy(Owner::WalletOps));
    QVERIFY(fx.gate().busy());
}

void QmlWalletOpGateTests::throwingOpReleasesBeforeFatal()
{
    QVERIFY2(qml_test::g_failed.empty(), "an earlier test left a failure");
    qml_test::ScopeExit clear_failed([] { qml_test::g_failed.clear(); });
    const std::thread::id gui = std::this_thread::get_id();
    GateFixture fx(Wallet::Locked);
    const quint64 id = fx.grant();
    QVERIFY(id != 0);

    QVERIFY(fx.gate().post(id, [](interfaces::Wallet&) { throw std::runtime_error("boom"); }, {}));
    QVERIFY(qml_test::PumpUntil([] { return qml_test::g_failed.size() == 1; }, 2s));
    QCOMPARE(fx.wallet.endCalls(), 1);
    QVERIFY(CallsOf(fx.wallet, Method::EndElevation)[0].thread != gui);
    QCOMPARE(QString::fromStdString(qml_test::g_failed.front().first), QStringLiteral("boom"));
    QCOMPARE(fx.disconnects.load(), 0);
}

// Ending the capability fails, with the disconnect's own text or with something
// that is no std::exception. Nothing escapes, and nothing else changes.
void QmlWalletOpGateTests::throwingReleaseIsSwallowed()
{
    QVERIFY2(qml_test::g_failed.empty(), "an earlier test left a failure");
    qml_test::ScopeExit clear_failed([] { qml_test::g_failed.clear(); });

    for (const ThrowKind kind : {ThrowKind::Runtime, ThrowKind::NonStd}) {
        // At detach, on the GUI thread.
        {
            GateFixture fx(Wallet::Locked);
            QVERIFY(fx.grant() != 0);
            fx.wallet.setThrow(Method::EndElevation, kind, DISCONNECT);
            bool escaped = false;
            try {
                fx.fe->detachModels();
            } catch (...) {
                escaped = true;
            }
            QVERIFY2(!escaped, "detach threw");
            QCOMPARE(fx.wallet.endCalls(), 1);
            QVERIFY(!fx.gate().busy());
        }

        // On the modal worker, after a cancel.
        {
            GateFixture fx(Wallet::Locked);
            const quint64 id = fx.ask(RecordGrant(fx.calls));
            QVERIFY(id != 0);
            fx.wallet.setThrow(Method::EndElevation, kind, DISCONNECT);
            fx.wallet.m_ignore_cancel = true;
            fx.wallet.m_begin_latch = &fx.latch;
            QVERIFY(fx.gate().answerUnlock(id, Pass()));
            QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == 1; }, 2s));
            QVERIFY(fx.gate().cancelUnlock(id));
            fx.latch.open = true;
            QVERIFY(qml_test::PumpUntil(
                [&] { return fx.spies->finished.count() == 1 || !qml_test::g_failed.empty() || fx.disconnects > 0; },
                2s));
            QVERIFY(SerialProbe(fx.fe->callRunner()));
            QCOMPARE(fx.spies->finished.count(), 1);
            QCOMPARE(fx.spies->finished.at(0).at(1).value<WalletOpGate::Result>(), WalletOpGate::Cancelled);
            QCOMPARE(fx.disconnects.load(), 0);
            QVERIFY(qml_test::g_failed.empty());
        }

        // Before an operation's own exception, which the policy still gets.
        {
            GateFixture fx(Wallet::Locked);
            const quint64 id = fx.grant();
            QVERIFY(id != 0);
            fx.wallet.setThrow(Method::EndElevation, kind, DISCONNECT);
            QVERIFY(fx.gate().post(id, [](interfaces::Wallet&) { throw std::runtime_error("boom"); }, {}));
            QVERIFY(qml_test::PumpUntil([&] { return !qml_test::g_failed.empty() || fx.disconnects > 0; }, 2s));
            QCOMPARE(fx.disconnects.load(), 0);
            QCOMPARE(QString::fromStdString(qml_test::g_failed.front().first), QStringLiteral("boom"));
            qml_test::g_failed.clear();
        }
    }
}

// The wallet no longer authorises a granted operation, which asks again.
void QmlWalletOpGateTests::reauthorizeAsksAgain()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::reauthorizeAsksAgain");
    const QString again = QStringLiteral("again");

    // The old capability is ended before the passphrase is asked for: the end
    // names no capability, so a late one would end the next.
    {
        GateFixture fx(Wallet::StakingOnly);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        fx.wallet.expireCapability();
        fx.wallet.m_end_latch = &fx.latch;
        QVERIFY(fx.gate().reauthorize(id, again));
        QVERIFY(WaitNoEvents([&] { return fx.wallet.endCalls() == 1; }, 2s));
        qml_test::PumpFor(100ms);
        QCOMPARE(fx.spies->requested.count(), 1);
        // Not open for anything meanwhile.
        QVERIFY(!fx.gate().answerUnlock(id, Pass()));
        QVERIFY(!fx.gate().cancelUnlock(id));
        QVERIFY(!PostOp(fx.gate(), id));
        QVERIFY(!fx.gate().reauthorize(id, again));
        QVERIFY(fx.gate().busy());

        fx.latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->requested.count() == 2; }, 2s));
        QCOMPARE(IdOf(fx.spies->requested, 1), id);
        QCOMPARE(fx.spies->requested.at(1).at(1).toString(), UnlockTitle());
        QCOMPARE(fx.spies->requested.at(1).at(2).toString(), again);
        QVERIFY(fx.gate().answerUnlock(id, Pass()));
        QVERIFY(qml_test::PumpUntil([&] { return fx.calls.granted.size() == 2; }, 2s));
        QCOMPARE(fx.calls.granted, (std::vector<quint64>{id, id}));
        QVERIFY(PostOp(fx.gate(), id));
        fx.gate().end(id);
        QVERIFY(SerialProbe(fx.fe->callRunner()));
        QCOMPARE(LogOrder(fx.wallet, {Method::BeginElevation, Method::Op, Method::EndElevation}),
                 (std::vector<Method>{Method::BeginElevation, Method::EndElevation, Method::BeginElevation, Method::Op,
                                      Method::EndElevation}));
    }

    // The second prompt goes by its own read: this wallet was locked when it
    // opened, and did not lock itself during it.
    {
        GateFixture fx(Wallet::StakingOnly);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        fx.wallet.LockNow();
        QVERIFY(fx.gate().reauthorize(id, again));
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->requested.count() == 2; }, 2s));
        QVERIFY(fx.gate().answerUnlock(id, QStringLiteral("wrong")));
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->failed.count() == 1; }, 2s));
        QCOMPARE(fx.spies->failed.at(0).at(2).toString(), WrongText());
        // Cancelled at the second prompt.
        QVERIFY(fx.gate().cancelUnlock(id));
        QCOMPARE(fx.calls.refused.size(), size_t{1});
        QVERIFY(!fx.gate().busy());
    }

    // Unlocked fully by now: granted again with no prompt.
    {
        GateFixture fx(Wallet::StakingOnly);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        fx.wallet.setLockState(true, false, false);
        QVERIFY(fx.gate().reauthorize(id, again));
        QVERIFY(qml_test::PumpUntil([&] { return fx.calls.granted.size() == 2; }, 2s));
        QCOMPARE(fx.spies->requested.count(), 1);
        QCOMPARE(fx.wallet.beginCalls(), 1);
        QCOMPARE(fx.wallet.endCalls(), 1);
    }

    // A closed runner: refused, and detach ends the capability.
    {
        GateFixture fx(Wallet::StakingOnly);
        const quint64 id = fx.grant();
        QVERIFY(id != 0);
        fx.fe->callRunner().close();
        QVERIFY(!fx.gate().reauthorize(id, again));
        QCOMPARE(fx.wallet.endCalls(), 0);
        fx.fe->detachModels();
        QCOMPARE(fx.wallet.endCalls(), 1);
        QCOMPARE(fx.spies->requested.count(), 1);
    }
}

// The SecureString the wallet receives was reserved before the passphrase went
// in, and holds its UTF-8 bytes.
void QmlWalletOpGateTests::unlockPassphraseInSecureMemory()
{
    const QString passphrase = QString::fromUtf8("pässwörd");
    const std::string utf8 = passphrase.toUtf8().toStdString();
    QCOMPARE(utf8.size(), size_t{10});

    GateFixture fx(Wallet::Locked);
    fx.wallet.setPassphrase(utf8);
    const quint64 id = fx.ask(RecordGrant(fx.calls));
    QVERIFY(id != 0);
    QVERIFY(fx.gate().answerUnlock(id, passphrase));
    qml_test::PumpUntil([&] { return fx.spies->accepted.count() + fx.spies->failed.count() == 1; }, 2s);
    const std::vector<qt_test::ScriptedWallet::Call> begins = CallsOf(fx.wallet, Method::BeginElevation);
    QCOMPARE(begins.size(), size_t{1});
    QVERIFY2(begins[0].capacity >= 1024,
             qPrintable(QStringLiteral("capacity %1").arg(static_cast<qulonglong>(begins[0].capacity))));
    QCOMPARE(begins[0].passphrase, utf8);
    QCOMPARE(fx.spies->accepted.count(), 1);
}

void QmlWalletOpGateTests::walletCallsOffGuiThread()
{
    qml_test::Watchdog watchdog("QmlWalletOpGateTests::walletCallsOffGuiThread");
    const std::thread::id gui = std::this_thread::get_id();
    GateFixture fx(Wallet::Locked);
    WalletOpGate& gate = fx.gate();
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager side_stakes;
    OptionsModel options(node, side_stakes);
    qt_test::FakeWalletTxSource tx_source;
    std::shared_ptr<interfaces::WalletCoinSource> coin_source = interfaces::MakeSyntheticCoinSource(0, 1);
    WalletModel model(fx.wallet, tx_source, *coin_source, &options);
    SendAdapter& adapter = fx.fe->provider().sendAdapter();
    adapter.attach(model, nullptr, fx.fe->callRunner());
    // Before the model goes.
    qml_test::ScopeExit detach([&fx] {
        fx.latch.open = true;
        fx.fe->detachModels();
    });
    QSignalSpy confirm(&adapter, &SendAdapter::sendConfirmationRequested);
    QSignalSpy sent(&adapter, &SendAdapter::finished);
    QSignalSpy fee(&adapter, &SendAdapter::feeConfirmationRequested);

    // An operation on a locked wallet, then on one unlocked for staking.
    int ops = 0;
    for (const bool locked : {true, false}) {
        fx.wallet.setLockState(true, locked, !locked);
        const quint64 id = fx.ask(RecordGrantAndOp(gate, fx.calls));
        QVERIFY(id != 0);
        // A wrong passphrase, then the right one.
        const int failed = fx.spies->failed.count();
        QVERIFY(gate.answerUnlock(id, QStringLiteral("wrong")));
        QVERIFY(qml_test::PumpUntil([&] { return fx.spies->failed.count() == failed + 1; }, 2s));
        QVERIFY(gate.answerUnlock(id, Pass()));
        ++ops;
        QVERIFY(qml_test::PumpUntil([&] { return fx.wallet.opCalls() == ops; }, 2s));
        gate.end(id);
        QVERIFY(SerialProbe(fx.fe->callRunner()));
    }

    // Cancelled while the answer runs, which accepts all the same.
    fx.wallet.m_ignore_cancel = true;
    quint64 id = fx.ask(RecordGrantAndOp(gate, fx.calls));
    QVERIFY(id != 0);
    const int begins = fx.wallet.beginCalls();
    int ends = fx.wallet.endCalls();
    int finished = fx.spies->finished.count();
    fx.wallet.m_begin_latch = &fx.latch;
    QVERIFY(gate.answerUnlock(id, Pass()));
    QVERIFY(WaitNoEvents([&] { return fx.wallet.beginCalls() == begins + 1; }, 2s));
    QVERIFY(gate.cancelUnlock(id));
    fx.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return fx.spies->finished.count() == finished + 1; }, 2s));
    QCOMPARE(fx.wallet.endCalls(), ends + 1);

    // Cancelled after the answer returned.
    id = fx.ask(RecordGrantAndOp(gate, fx.calls));
    QVERIFY(id != 0);
    ends = fx.wallet.endCalls();
    finished = fx.spies->finished.count();
    QVERIFY(gate.answerUnlock(id, Pass()));
    QVERIFY(ModalProbeNoEvents());
    QVERIFY(gate.cancelUnlock(id));
    QVERIFY(qml_test::PumpUntil(
        [&] { return fx.spies->finished.count() == finished + 1 && fx.wallet.endCalls() == ends + 1; }, 2s));

    // A send with a fee question, during which the capability runs out.
    fx.wallet.scriptSend({SendResult(interfaces::SendCoinsStatus::FeeConfirmationRequired, 123456789),
                          SendResult(interfaces::SendCoinsStatus::OK)});
    QVERIFY(adapter.updateRecipient(0, QVariantMap{{QStringLiteral("recipient"), Address(1)},
                                                   {QStringLiteral("amount"), QStringLiteral("1")}}));
    const int asked = fx.spies->requested.count();
    const quint64 send_id = adapter.send();
    QVERIFY(send_id != 0);
    QVERIFY(qml_test::PumpUntil([&] { return confirm.count() == 1; }, 2s));
    QVERIFY(adapter.confirmSend(send_id, true));
    QVERIFY(qml_test::PumpUntil([&] { return fx.spies->requested.count() == asked + 1; }, 2s));
    QVERIFY(gate.answerUnlock(IdOf(fx.spies->requested, asked), Pass()));
    QVERIFY(qml_test::PumpUntil([&] { return fee.count() == 1; }, 2s));
    fx.wallet.expireCapability();
    QVERIFY(adapter.confirmFee(send_id, true));
    QVERIFY(qml_test::PumpUntil([&] { return fx.spies->requested.count() == asked + 2; }, 2s));
    QVERIFY(gate.answerUnlock(IdOf(fx.spies->requested, asked + 1), Pass()));
    QVERIFY(qml_test::PumpUntil([&] { return sent.count() == 1; }, 2s));
    QVERIFY(SerialProbe(fx.fe->callRunner()));

    // Read before the detach, which ends a held capability on the GUI thread.
    const std::vector<qt_test::ScriptedWallet::Call> log = fx.wallet.log();
    QCOMPARE(fx.wallet.sendCalls(), 3);
    QCOMPARE(fx.wallet.feeRateCalls(), 1);
    QCOMPARE(fx.wallet.endCalls(), 6);
    for (const qt_test::ScriptedWallet::Call& call : log) {
        QVERIFY2(call.thread != gui,
                 qPrintable(QStringLiteral("a %1 call ran on the GUI thread").arg(MethodName(call.method))));
    }
}
