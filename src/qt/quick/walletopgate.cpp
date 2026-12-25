// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/walletopgate.h>

#include <interfaces/wallet.h>
#include <qt/guiconstants.h>
#include <qt/guiipcworker.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <support/allocators/secure.h>
#include <support/cleanse.h>
#include <sync.h>
#include <util.h> /* for LogPrintf */

#include <QByteArray>
#include <QCoreApplication>
#include <QJSEngine>
#include <QMetaObject>

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

namespace {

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

//! AskPassphraseDialog's failure texts, with their context.
QString FailureText(WalletOpGate::Failure reason)
{
    switch (reason) {
    case WalletOpGate::WrongPassphrase:
        return QCoreApplication::translate("AskPassphraseDialog",
                                           "The passphrase entered for the wallet decryption was incorrect.");
    case WalletOpGate::WrongPassphraseNul:
        return QCoreApplication::translate("AskPassphraseDialog",
                                           "The passphrase entered for the wallet decryption is incorrect. "
                                           "It contains a null character (ie - a zero byte). "
                                           "If the passphrase was set with a version of this software prior to 5.4.6, "
                                           "please try again with only the characters up to — but not including — "
                                           "the first null character. If this is successful, please set a new "
                                           "passphrase to avoid this issue in the future.");
    case WalletOpGate::ExpiredDuringPrompt:
        return QCoreApplication::translate("AskPassphraseDialog",
                                           "The passphrase was not accepted. The wallet also locked itself "
                                           "while you were entering it, because the unlock you had asked "
                                           "for ran out, so it is no longer unlocked for staking.");
    }
    return QString();
}

} // namespace

//! What an operation owes the wallet once its passphrase was accepted: the end
//! of the capability it began. The release runs at most once, on whichever
//! thread gets there first. It refers to the wallet and does not own it, so
//! whoever releases it must hold the wallet.
struct WalletOpGate::Lease {
    explicit Lease(interfaces::Wallet& wallet_in) : wallet(wallet_in) {}

    interfaces::Wallet& wallet;
    //! The wallet accepted the passphrase and holds a capability for it.
    std::atomic<bool> begun{false};
    std::atomic<bool> released{false};

    //! There is a capability, and it has not been ended yet.
    bool held() const { return begun && !released; }

    //! Never throws. A capability that could not be ended is left to the
    //! connection it was begun on, or to its deadline.
    void release()
    {
        if (!begun || released.exchange(true)) return;
        try {
            wallet.endElevation();
        } catch (const std::exception& e) {
            LogPrintf("WARN: WalletOpGate: could not end the capability; it ends with the connection or at its "
                      "deadline: %s", e.what());
        } catch (...) {
            LogPrintf("WARN: WalletOpGate: could not end the capability; it ends with the connection or at its "
                      "deadline");
        }
    }
};

//! What the lock-state read reads. A plain value.
struct WalletOpGate::ReadResult {
    interfaces::WalletLockState lock_state;
};

//! What a running passphrase check shares with the gate. It holds no wallet:
//! the check's job does, and is destroyed as soon as it ends.
struct WalletOpGate::Answer {
    explicit Answer(WalletOpGate& gate_in) : gate(&gate_in) {}

    //! Set by the GUI thread, read by the check while it waits.
    std::atomic<bool> cancel{false};

    // Written by the job before it posts, read by the delivery.
    bool accepted{false};
    Failure failure{WrongPassphrase};
    std::exception_ptr error;

    std::atomic<int> posts{0};

    //! Whom to post to, null once the gate does not want the outcome. The mutex
    //! is held while the outcome is posted, so the gate cannot go meanwhile. No
    //! wallet call is made under it.
    Mutex mutex;
    WalletOpGate* gate GUARDED_BY(mutex);

    //! Any thread: has the outcome delivered to the gate for the request `id`,
    //! queued. False if the gate does not want it.
    bool Deliver(quint64 id) LOCKS_EXCLUDED(mutex)
    {
        LOCK(mutex);
        if (!gate) return false;
        ++posts;
        QMetaObject::invokeMethod(gate, [target = gate, id] { target->deliverAnswer(id); }, Qt::QueuedConnection);
        return true;
    }
};

WalletOpGate::WalletOpGate(int marker, WalletPromptLatch& latch)
    : QObject(nullptr), m_marker(marker), m_latch(latch)
{
}

WalletOpGate::~WalletOpGate()
{
    disownAnswer();
}

WalletOpGate* WalletOpGate::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("WalletOpGate::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->walletOps(), QJSEngine::CppOwnership);
    return &provider->walletOps();
}

bool WalletOpGate::busy() const
{
    return m_latch.heldBy(WalletPromptLatch::Owner::WalletOps);
}

std::shared_ptr<const std::atomic<int>> WalletOpGate::answerPosts() const
{
    if (!m_request || !m_request->answer) return nullptr;
    return {m_request->answer, &m_request->answer->posts};
}

void WalletOpGate::attach(std::shared_ptr<interfaces::Wallet> wallet, QmlCallRunner& runner)
{
    m_wallet = std::move(wallet);
    m_runner = &runner;
}

void WalletOpGate::disownAnswer()
{
    if (!m_request || !m_request->answer) return;
    // The flag first, so that the check stops waiting as soon as it can.
    m_request->answer->cancel = true;
    LOCK(m_request->answer->mutex);
    m_request->answer->gate = nullptr;
}

void WalletOpGate::detach()
{
    // Not waited for: in the split build a check that waits for its turn, for
    // the delay after a wrong passphrase or for the wallet's lock does not see
    // the flag. It ends when the connection is dropped, which comes later.
    disownAnswer();
    // The runner was drained, so no serial call runs, and a check still running
    // releases its own lease when it finds the gate gone. These are the gate's
    // only wallet calls on the GUI thread.
    for (const std::shared_ptr<Lease>& lease : m_leases) lease->release();
    m_leases.clear();
    m_request.reset();
    m_runner = nullptr;
    // From here only a check still running keeps the wallet.
    m_wallet.reset();
    if (busy()) {
        m_latch.release(WalletPromptLatch::Owner::WalletOps);
        emit busyChanged();
    }
}

quint64 WalletOpGate::begin(CapabilityKind kind, Granted on_granted, Refused on_refused)
{
    if (!attached()) return 0;
    if (!m_latch.tryAcquire(WalletPromptLatch::Owner::WalletOps)) return 0;
    emit busyChanged();

    // A release a moved generation dropped is made up here, before this
    // request's read, so the read sees the wallet as the last operation left
    // it, and the release cannot end this request's capability.
    pruneLeases();
    for (const std::shared_ptr<Lease>& lease : m_leases) {
        // A refused post means a closed runner: the read below is refused
        // too, and detach makes the release up.
        if (lease->held() && !postRelease(lease)) break;
    }

    const quint64 id = m_next_id + 1;
    interfaces::Wallet& wallet = *m_wallet;
    auto result = std::make_shared<ReadResult>();
    Request request;
    request.id = id;
    request.state = State::Reading;
    request.kind = kind;
    request.on_granted = std::move(on_granted);
    request.on_refused = std::move(on_refused);
    m_request = std::move(request);
    if (!m_runner->postSerial([&wallet, result] { result->lock_state = wallet.getLockState(); },
                              [this, id, result] { deliverRead(id, *result, UnlockText()); })) {
        m_request.reset();
        m_latch.release(WalletPromptLatch::Owner::WalletOps);
        emit busyChanged();
        return 0;
    }
    m_next_id = id;
    return id;
}

bool WalletOpGate::reauthorize(quint64 id, const QString& text)
{
    if (!attached()) return false;
    if (!m_request || m_request->id != id || m_request->state != State::Granted) return false;

    interfaces::Wallet& wallet = *m_wallet;
    const std::shared_ptr<Lease> lease = m_request->lease;
    auto result = std::make_shared<ReadResult>();
    m_request->state = State::Reading;
    // One call, in this order: endElevation() names no capability and ends
    // whichever one the connection holds, so it must have returned before the
    // next passphrase is asked for. The old lease stays kept until then.
    if (!m_runner->postSerial(
            [&wallet, lease, result] {
                lease->release();
                result->lock_state = wallet.getLockState();
            },
            [this, id, result, text] { deliverRead(id, *result, text); })) {
        // A closed runner: detach makes the release up.
        m_request->state = State::Granted;
        return false;
    }
    return true;
}

void WalletOpGate::deliverRead(quint64 id, const ReadResult& result, const QString& text)
{
    if (!m_request || m_request->id != id || m_request->state != State::Reading) return;
    const interfaces::WalletLockState& state = result.lock_state;
    const bool staking_only = state.crypted && !state.locked && state.unlocked_for_staking_only;
    m_request->lease = std::make_shared<Lease>(*m_wallet);
    m_request->opened_staking_only = staking_only;

    if (!state.crypted || (!state.locked && !staking_only)) {
        // No passphrase is needed: the lease never holds a capability.
        m_request->state = State::Granted;
        const Granted granted = m_request->on_granted;
        granted(id);
        return;
    }

    m_leases.push_back(m_request->lease);
    m_request->state = State::Waiting;
    emit unlockRequested(id, UnlockTitle(), text);
}

bool WalletOpGate::answerUnlock(quint64 id, const QString& passphrase)
{
    if (!attached()) return false;
    if (!m_request || m_request->id != id || m_request->state != State::Waiting) return false;

    // As AskPassphraseDialog converts it: the reserve comes before the
    // assign, because a short passphrase would otherwise sit in the string's
    // inline buffer, which the secure allocator never cleanses.
    auto pass = std::make_shared<SecureString>();
    pass->reserve(MAX_PASSPHRASE_SIZE);
    QByteArray bytes = passphrase.toUtf8();
    pass->assign(bytes.constData(), bytes.size());
    memory_cleanse(bytes.data(), bytes.size());

    auto answer = std::make_shared<Answer>(*this);
    m_request->answer = answer;
    m_request->state = State::Answering;

    // The job shares the wallet, and reaches this gate only through the
    // answer, so it can outlive the gate's detach and the gate itself.
    auto job = [wallet = m_wallet, lease = m_request->lease, answer, pass, kind = m_request->kind,
                opened_staking_only = m_request->opened_staking_only, id] {
        // Nothing may escape a job. In the split build the call crosses IPC,
        // and a disconnect during it raises.
        try {
            if (!answer->cancel) {
                const PassphraseAttemptCancel cancel(answer->cancel);

                if (wallet->beginElevation(*pass, kind)) {
                    lease->begun = true;
                    answer->accepted = true;
                    // Cancelled while the check ran: nothing may use it.
                    if (answer->cancel) lease->release();
                } else if (!answer->cancel) {
                    const interfaces::WalletLockState state = wallet->getLockState();
                    if (opened_staking_only && state.locked) {
                        answer->failure = ExpiredDuringPrompt;
                    } else if (pass->find('\0') != std::string::npos) {
                        answer->failure = WrongPassphraseNul;
                    }
                }
            }
        } catch (const std::exception& e) {
            // Logged here, because at quit nobody is left to be told.
            LogPrintf("WARN: WalletOpGate: the passphrase check failed: %s", e.what());
            answer->error = std::current_exception();
        } catch (...) {
            LogPrintf("WARN: WalletOpGate: the passphrase check failed");
            answer->error = std::current_exception();
        }

        // Detached meanwhile: a capability the check still got is ended here.
        if (!answer->Deliver(id)) lease->release();
    };

    GuiIpcWorker* const worker = GuiIpcWorker::Current(GuiIpcWorker::Role::Modal);
    if (!worker || !worker->Post(std::move(job)).valid()) {
        // Reported as an answer that failed, with nothing tried, as
        // AskPassphraseDialog does.
        LogPrintf("ERROR: WalletOpGate: no thread is running to check the passphrase");
        answer->Deliver(id);
    }
    return true;
}

void WalletOpGate::deliverAnswer(quint64 id)
{
    if (!m_request || m_request->id != id || m_request->state != State::Answering) return;
    const std::shared_ptr<Answer> answer = m_request->answer;

    if (answer->error) {
        // Thrown again on the serial lane, so that the runner's one policy
        // classifies it: a lost connection quits, and anything else is fatal.
        // Either way the request stays as it is until detach. A refused post
        // means the module is already going, and the log has the text.
        (void)m_runner->postSerial([error = answer->error] { std::rethrow_exception(error); }, {});
        return;
    }

    m_request->answer.reset();

    if (answer->cancel) {
        // The cancel can come after the check read the flag. The capability is
        // then ended on the serial lane, never here. The post comes before the
        // latch is free, so it comes before the next request's read. A refused
        // post is dropped: the lease is kept, so detach makes it up.
        const std::shared_ptr<Lease> lease = m_request->lease;
        if (lease->held()) (void)postRelease(lease);
        const Refused refused = m_request->on_refused;
        closeRequest();
        emit finished(id, Cancelled);
        refused(id, Cancelled);
        return;
    }

    if (answer->accepted) {
        m_request->state = State::Granted;
        const Granted granted = m_request->on_granted;
        emit unlockAccepted(id);
        granted(id);
        return;
    }

    m_request->state = State::Waiting;
    emit unlockFailed(id, answer->failure, FailureText(answer->failure));
}

bool WalletOpGate::cancelUnlock(quint64 id)
{
    if (!attached()) return false;
    if (!m_request || m_request->id != id) return false;

    if (m_request->state == State::Waiting) {
        const Refused refused = m_request->on_refused;
        closeRequest();
        emit finished(id, Cancelled);
        refused(id, Cancelled);
        return true;
    }
    if (m_request->state == State::Answering) {
        // The answer's delivery finishes the request.
        m_request->answer->cancel = true;
        return true;
    }
    return false;
}

bool WalletOpGate::post(quint64 id, std::function<void(interfaces::Wallet&)> fn, std::function<void()> deliver)
{
    if (!attached()) return false;
    if (!m_request || m_request->id != id || m_request->state != State::Granted) return false;

    interfaces::Wallet& wallet = *m_wallet;
    const std::shared_ptr<Lease> lease = m_request->lease;
    return m_runner->postSerial(
        [&wallet, lease, fn = std::move(fn)] {
            try {
                fn(wallet);
            } catch (...) {
                // End the capability before the runner classifies the
                // exception: a disconnect drops the delivery, and any other
                // exception is rethrown on the GUI thread.
                lease->release();
                throw;
            }
        },
        std::move(deliver));
}

void WalletOpGate::end(quint64 id)
{
    if (!attached()) return;
    if (!m_request || m_request->id != id || m_request->state != State::Granted) return;

    // Queued after every call already posted for the request, so the capability
    // ends after the operation's last call. A refused post is dropped: the
    // lease is kept, so detach makes it up.
    const std::shared_ptr<Lease> lease = m_request->lease;
    if (lease->held()) (void)postRelease(lease);
    closeRequest();
    emit finished(id, Completed);
}

bool WalletOpGate::postRelease(const std::shared_ptr<Lease>& lease)
{
    return m_runner->postSerial([lease] { lease->release(); }, {});
}

void WalletOpGate::closeRequest()
{
    m_request.reset();
    pruneLeases();
    m_latch.release(WalletPromptLatch::Owner::WalletOps);
    emit busyChanged();
}

void WalletOpGate::pruneLeases()
{
    const Lease* open = m_request ? m_request->lease.get() : nullptr;
    m_leases.erase(std::remove_if(m_leases.begin(), m_leases.end(),
                                  [open](const std::shared_ptr<Lease>& lease) {
                                      return !lease->held() && lease.get() != open;
                                  }),
                   m_leases.end());
}
