// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/securityadapter.h>

#include <interfaces/wallet.h>
#include <qt/guiconstants.h>
#include <qt/guifrontend.h>
#include <qt/guiipcworker.h>
#include <qt/guilog.h>
#include <qt/quick/modalanswer.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletpromptlatch.h>
#include <support/cleanse.h>

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QCursor>
#include <QEvent>
#include <QGuiApplication>
#include <QJSEngine>
#include <QKeyEvent>
#include <QMetaObject>

#include <exception>
#include <utility>
#include <vector>

namespace {

//! The default time between a single-process encryption and the quit the
//! adapter asks for when the encryption's notice was not closed.
constexpr std::chrono::milliseconds ENCRYPT_QUIT_TIMEOUT{120000};

//! As AskPassphraseDialog converts its fields: the reserve comes before the
//! assign, because a short passphrase would otherwise sit in the string's
//! inline buffer, which the secure allocator never cleanses. The UTF-8 copy
//! is cleansed once it has been copied.
SecureString ToSecureString(const QString& text)
{
    SecureString out;
    out.reserve(MAX_PASSPHRASE_SIZE);
    QByteArray bytes = text.toUtf8();
    out.assign(bytes.constData(), bytes.size());
    memory_cleanse(bytes.data(), bytes.size());
    return out;
}

//! AskPassphraseDialog's warning about the backups taken before encryption,
//! bold as there.
QString BackupWarning()
{
    return "<b>" + QCoreApplication::translate("AskPassphraseDialog", "IMPORTANT: Any earlier backups of your wallet file are not just useless once you use the new encrypted wallet; they are a security risk. They still contain your UNENCRYPTED private keys, so anyone who obtains one can take your coins even after the live wallet is encrypted. This includes the automatic backups Gridcoin writes to the wallet backups directory (\"walletbackups\" by default, or the directory set by -backupdir). After making a fresh backup of the new encrypted wallet, securely delete every backup taken before encryption, including those in that directory.") + "</b>";
}

//! AskPassphraseDialog's success text for the build, without its list of old
//! backups, which the notice shows from oldBackups. The core of a split build
//! stops by itself, to finish the encryption.
QString EncryptedText(bool multiprocess)
{
    const QString text = multiprocess
        ? QCoreApplication::translate("AskPassphraseDialog", "Your wallet is now encrypted and locked. The Gridcoin core stops to finish the encryption when you close this message, or after a minute if it is left open. The system service starts it again by itself; a core you run yourself, from your own service or task, stays stopped until you start it again. Then reopen the wallet.")
        : QCoreApplication::translate("AskPassphraseDialog", "Gridcoin will close now to finish the encryption process. Remember that encrypting your wallet cannot fully protect your coins from being stolen by malware infecting your computer.");
    return text + "<br><br>" + BackupWarning();
}

//! The encryption threw. The wallet may already be encrypted: the core can
//! throw after its database commit. The core of a split build arms its own
//! stop only after a success, so here it keeps running, and restarting the GUI
//! does not restart it.
QString EncryptThrewText(bool multiprocess)
{
    if (multiprocess) {
        return QCoreApplication::translate("Security", "Wallet encryption failed with an error. Your wallet may already be encrypted with the passphrase you entered, and it may still be unlocked in the Gridcoin core. Stop and restart the core (gridcoinresearchd) before using the wallet; restarting this window does not restart the core.");
    }
    return QCoreApplication::translate("Security", "Wallet encryption failed with an error. Your wallet may already be encrypted with the passphrase you entered; restart Gridcoin before using it.");
}

//! AskPassphraseDialog's text after a change, and its note when the autounlock
//! helper still serves the old passphrase from `location`. Plain text: the
//! location comes from the core.
QString ChangedText(const std::optional<std::string>& location)
{
    QString text = QCoreApplication::translate("AskPassphraseDialog", "Wallet passphrase was successfully changed.");
    if (location) {
        text += "\n\n" + QCoreApplication::translate("AskPassphraseDialog", "Autounlock for staking still has the old passphrase, in %1. Encrypt the new passphrase into it before the core next starts, or the wallet stays locked.").arg(QString::fromStdString(*location));
    }
    return text;
}

QString NotChangedText()
{
    return QCoreApplication::translate("Security", "The wallet passphrase was not changed. The passphrase the wallet had before still opens it.");
}

//! The change threw, so the wallet may have either passphrase. Which to try
//! first follows from what is likelier: a change the core had begun when the
//! connection was lost completes there.
QString ChangeUnknownText(bool connection_lost)
{
    if (connection_lost) {
        return QCoreApplication::translate("Security", "The connection to the Gridcoin core was lost while the passphrase was being changed. Try the new passphrase first, then the old one.");
    }
    return QCoreApplication::translate("Security", "The passphrase change ended with an error, and the passphrase may or may not have been changed. Try the old passphrase first, then the new one.");
}

//! The application's wait cursor for as long as the object lives, as Widgets'
//! BusyCursor.
class WaitCursor
{
public:
    WaitCursor() { QGuiApplication::setOverrideCursor(QCursor(Qt::WaitCursor)); }
    ~WaitCursor() { QGuiApplication::restoreOverrideCursor(); }
    WaitCursor(const WaitCursor&) = delete;
    WaitCursor& operator=(const WaitCursor&) = delete;
};

const char* OpName(SecurityAdapter::Op op)
{
    switch (op) {
    case SecurityAdapter::Encrypt:
        return "encrypt";
    case SecurityAdapter::ChangePassphrase:
        return "change";
    case SecurityAdapter::UnlockStaking:
        return "unlock";
    }
    return "unknown";
}

} // namespace

//! The Caps Lock inference's application event filter. It only observes:
//! every event goes on to its receiver.
class SecurityAdapter::CapsLockFilter : public QObject
{
public:
    explicit CapsLockFilter(SecurityAdapter& adapter) : m_adapter(adapter) {}

    bool eventFilter(QObject* receiver, QEvent* event) override
    {
        // Qt Quick sends each key on from the window to the focus item and
        // its parents, so only the press the window receives is counted.
        if (event->type() == QEvent::KeyPress && receiver && receiver->isWindowType()) {
            m_adapter.onKey(*static_cast<QKeyEvent*>(event));
        }
        return false;
    }

private:
    SecurityAdapter& m_adapter;
};

//! What the state read reads. A plain value.
struct SecurityAdapter::ReadOut {
    bool crypted{false};
    bool locked{false};
    bool threw{false};
};

//! What the lock returned. A plain value.
struct SecurityAdapter::LockOut {
    bool ok{false};
};

//! The old backups the core lists. A plain value.
struct SecurityAdapter::BackupsOut {
    std::vector<std::string> paths;
};

//! What a running change or unlock shares with the adapter. The job writes the
//! outcome before it delivers, and the delivery reads it. It holds no wallet
//! and no passphrase: the job does.
struct SecurityAdapter::Answer : ModalAnswer<SecurityAdapter> {
    using ModalAnswer<SecurityAdapter>::ModalAnswer;

    //! The passphrase the wallet checks holds a zero byte.
    bool nul{false};
    bool accepted{false};
    //! The text of the exception in `error`, empty for a non-standard one.
    std::string what;
    //! Where the autounlock helper keeps the old passphrase, after a change.
    std::optional<std::string> helper_location;
};

SecurityAdapter::SecurityAdapter(int marker, GuiFrontEnd& frontend, ShellAdapter& shell)
    : QObject(nullptr), m_marker(marker), m_frontend(frontend), m_shell(shell),
      m_caps_filter(std::make_unique<CapsLockFilter>(*this))
{
    m_encrypt_quit_timer.setSingleShot(true);
    m_encrypt_quit_timer.setInterval(ENCRYPT_QUIT_TIMEOUT);
    connect(&m_encrypt_quit_timer, &QTimer::timeout, this, &SecurityAdapter::quitOnce);
}

SecurityAdapter::~SecurityAdapter()
{
    disownAnswer();
    removeCapsLockFilter();
}

SecurityAdapter* SecurityAdapter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("SecurityAdapter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->security(), QJSEngine::CppOwnership);
    return &provider->security();
}

void SecurityAdapter::attach(std::shared_ptr<interfaces::Wallet> wallet, QmlCallRunner& runner,
                             WalletPromptLatch& latch, std::function<bool(const std::string&)> is_disconnect)
{
    m_wallet = std::move(wallet);
    m_runner = &runner;
    m_latch = &latch;
    m_is_disconnect = std::move(is_disconnect);
}

void SecurityAdapter::disownAnswer()
{
    if (!m_answer) return;
    // The flag first, so that the call stops waiting as soon as it can.
    m_answer->cancel = true;
    m_answer->Disown();
    m_answer.reset();
}

void SecurityAdapter::clearRequest()
{
    m_open_id.reset();
    m_phase = Phase::Reading;
    m_answer.reset();
    m_refused = false;
    m_cancelling = false;
    m_quit_held = false;
    m_encrypting = false;
    m_pending.reset();
    removeCapsLockFilter();
}

void SecurityAdapter::detach()
{
    if (m_answer) {
        // The one trace of a change the user will not be told about. Logged
        // here and not where the quit is asked for, because a session end does
        // not pass through there.
        GUILogPrintf("Security: the %s call was left running at shutdown; its result was not delivered",
                     OpName(m_open_op));
    }
    // Not waited for: in the split build a call that waits for its turn, for
    // the delay after a wrong passphrase or for the wallet's lock does not see
    // the flag. It ends when the connection is dropped, which comes later.
    disownAnswer();
    m_encrypt_quit_timer.stop();
    clearRequest();
    m_notices.clear();
    m_quit_remembered = false;
    m_caps_lock_on = false;
    if (m_latch) m_latch->release(WalletPromptLatch::Owner::Security);
    // Nothing is emitted: signals sent after the event loop has returned would
    // reach live QML handlers.
    m_runner = nullptr;
    m_latch = nullptr;
    m_is_disconnect = nullptr;
    // From here only a call still running keeps the wallet.
    m_wallet.reset();
}

bool SecurityAdapter::changeRunning() const
{
    return m_open_id && m_open_op == ChangePassphrase && m_phase == Phase::InFlight;
}

bool SecurityAdapter::holding() const
{
    return !m_notices.empty() || changeRunning() || (m_open_id && m_phase == Phase::Encrypting);
}

bool SecurityAdapter::holdCoreStop()
{
    // In one process the core's stop is the application's, and nothing may
    // delay it.
    if (!m_shell.ipcActive()) return false;

    if (m_open_id && m_open_op == ChangePassphrase && m_phase == Phase::Prompted && m_refused) {
        // The core gives a waiting change up just before the connection drops,
        // so the refusal usually comes before the stop. No other answer can be
        // given now: the window makes way for a notice that says what the
        // passphrase is.
        m_quit_remembered = true;
        finishNotChanged(*m_open_id);
        // True also when the notice could not be shown: the hold has ended
        // then, and the front end has made the quit.
        return true;
    }

    if (!holding()) return false;
    m_quit_remembered = true;
    return true;
}

bool SecurityAdapter::holdUserQuit()
{
    if (changeRunning()) {
        m_quit_remembered = true;
        m_answer->cancel = true;
        if (!m_quit_held) {
            m_quit_held = true;
            emit quitHeldChanged();
        }
        return true;
    }
    if (m_open_id && m_phase == Phase::Encrypting) {
        // The notice that is about to open names the old backups.
        m_quit_remembered = true;
        return true;
    }
    return false;
}

void SecurityAdapter::setHoldEnded(HoldEnded hold_ended)
{
    m_hold_ended = std::move(hold_ended);
}

void SecurityAdapter::setEncryptQuitTimeout(std::chrono::milliseconds timeout)
{
    m_encrypt_quit_timer.setInterval(timeout);
}

quint64 SecurityAdapter::requestEncrypt()
{
    return beginRequest(Encrypt);
}

quint64 SecurityAdapter::requestChangePassphrase()
{
    return beginRequest(ChangePassphrase);
}

quint64 SecurityAdapter::requestStakingUnlock()
{
    return beginRequest(UnlockStaking);
}

quint64 SecurityAdapter::beginRequest(Op op)
{
    const quint64 id = ++m_next_id;
    // The refusals, in this order; none takes or releases the latch.
    if (!attached()) {
        refuseQueued(id, NotReady);
        return id;
    }
    if (m_latch->busy()) {
        refuseQueued(id, Busy);
        return id;
    }
    if (m_refuse_after_encryption) {
        refuseQueued(id, NotApplicable);
        return id;
    }
    if (!m_latch->tryAcquire(WalletPromptLatch::Owner::Security)) {
        refuseQueued(id, Busy);
        return id;
    }

    interfaces::Wallet& wallet = *m_wallet;
    const std::function<bool(const std::string&)> is_disconnect = m_is_disconnect;
    auto out = std::make_shared<ReadOut>();
    if (!m_runner->postSerial(
            [&wallet, out, is_disconnect] {
                try {
                    const interfaces::WalletLockState state = wallet.getLockState();
                    out->crypted = state.crypted;
                    out->locked = state.locked;
                } catch (const std::exception& e) {
                    if (is_disconnect && is_disconnect(e.what())) throw;
                    GUILogPrintf("Security: lock-state read threw: %s", e.what());
                    out->threw = true;
                }
            },
            [this, id, out] { deliverRead(id, *out); })) {
        // The runner was closed at quit: the request never opened.
        GUILogPrintf("Security: %s request refused, the call runner is closed", OpName(op));
        m_latch->release(WalletPromptLatch::Owner::Security);
        refuseQueued(id, NotReady);
        return id;
    }
    m_open_id = id;
    m_open_op = op;
    m_phase = Phase::Reading;
    emit busyChanged();
    return id;
}

void SecurityAdapter::refuseQueued(quint64 id, Result result)
{
    QMetaObject::invokeMethod(
        this, [this, id, result] { emit finished(id, result, QString()); }, Qt::QueuedConnection);
}

bool SecurityAdapter::answerable(quint64 id, Op op, Phase phase, const char* answer) const
{
    if (!attached()) {
        GUILogPrintf("Security: %s refused, not attached", answer);
        return false;
    }
    if (!m_open_id || *m_open_id != id) {
        GUILogPrintf("Security: %s refused, request %d is not open", answer, id);
        return false;
    }
    if (m_open_op != op || m_phase != phase) {
        GUILogPrintf("Security: %s refused, request %d does not wait for it", answer, id);
        return false;
    }
    return true;
}

void SecurityAdapter::deliverRead(quint64 id, const ReadOut& out)
{
    if (!m_open_id || *m_open_id != id || m_phase != Phase::Reading) {
        GUILogPrintf("Security: lock-state read for request %d dropped", id);
        return;
    }
    if (out.threw) {
        finish(id, Failed);
        return;
    }
    // As Widgets offers them: encryption while unencrypted, a change once
    // encrypted, an unlock while locked.
    bool applies = false;
    switch (m_open_op) {
    case Encrypt:
        applies = !out.crypted;
        break;
    case ChangePassphrase:
        applies = out.crypted;
        break;
    case UnlockStaking:
        applies = out.locked;
        break;
    }
    if (!applies) {
        finish(id, NotApplicable);
        return;
    }
    m_phase = Phase::Prompted;
    // Each prompt starts with Caps Lock off, as each Widgets dialog does.
    setCapsLockOn(false);
    installCapsLockFilter();
    emit passphraseRequested(id, m_open_op);
}

bool SecurityAdapter::answerEncrypt(quint64 id, const QString& passphrase, const QString& repeat)
{
    if (!answerable(id, Encrypt, Phase::Prompted, "encrypt answer")) return false;
    if (passphrase.isEmpty() || repeat.isEmpty()) {
        emit passphraseFailed(id, Empty);
        return true;
    }
    // Compared as the two arguments, so the repeat is never converted; the
    // mismatch is reported before any confirmation, as Widgets does.
    if (passphrase != repeat) {
        emit passphraseFailed(id, Mismatch);
        return true;
    }
    m_pending.emplace(ToSecureString(passphrase));
    m_phase = Phase::Confirming;
    emit encryptConfirmationRequested(id);
    return true;
}

bool SecurityAdapter::confirmEncrypt(quint64 id, bool yes)
{
    if (!answerable(id, Encrypt, Phase::Confirming, "encrypt confirmation")) return false;
    if (!m_pending) {
        GUILogPrintf("Security: encrypt confirmation refused, no passphrase is held");
        return false;
    }
    if (!yes) {
        m_pending.reset();
        finish(id, Cancelled);
        return true;
    }
    if (m_runner->closed()) {
        // A QML handler run between the runner's close and the detach.
        GUILogPrintf("Security: encrypt confirmation refused, the call runner is closed");
        finish(id, NotReady);
        return false;
    }

    SecureString passphrase(std::move(*m_pending));
    m_pending.reset();
    // Nothing that might run inside the call can finish the request under it.
    m_phase = Phase::Encrypting;
    GUILogPrintf("Security: encrypt call started");
    bool encrypted = false;
    std::exception_ptr thrown;
    std::string what;
    {
        WaitCursor wait;
        try {
            encrypted = m_wallet->encryptWallet(passphrase); // QML-GUI-THREAD-CALL: the wallet encryption runs here, on the GUI thread, as Widgets does; see doc/qml-module-api.md § 6.
        } catch (const std::exception& e) {
            thrown = std::current_exception();
            what = e.what();
            GUILogPrintf("Security: encrypt call threw: %s; the wallet may be encrypted", what);
        } catch (...) {
            thrown = std::current_exception();
            GUILogPrintf("Security: encrypt call threw a non-standard exception");
        }
    }

    if (thrown) {
        // The error goes to the runner's policy once the notice is closed: the
        // policy ends the process, and the text would go with it.
        m_refuse_after_encryption = true;
        finish(id, Unknown, EncryptThrewText(m_shell.ipcActive()), Ending{Closing::Report, thrown});
        return true;
    }
    if (!encrypted) {
        GUILogPrintf("Security: encrypt call returned false; the wallet was not encrypted");
        finish(id, Failed, QCoreApplication::translate("AskPassphraseDialog", "Wallet encryption failed due to an internal error. Your wallet was not encrypted."));
        return true;
    }

    GUILogPrintf("Security: the wallet was encrypted. Any earlier backup of the wallet file still holds the "
                 "unencrypted private keys, including the automatic backups in the wallet backups directory; "
                 "securely delete every backup taken before encryption once a new one is made.");
    m_refuse_after_encryption = true;
    if (!m_shell.ipcActive()) m_encrypt_quit_timer.start();

    // The list is read on the serial lane: the encryption stays the only
    // wallet call on the GUI thread. Every exception ends in the job, a lost
    // connection's too: the runner drops the delivery of a call that throws,
    // and then the notice would never open.
    interfaces::Wallet& wallet = *m_wallet;
    auto out = std::make_shared<BackupsOut>();
    if (!m_runner->postSerial(
            [&wallet, out] {
                try {
                    out->paths = wallet.getPreEncryptionBackups();
                } catch (const std::exception& e) {
                    GUILogPrintf("Security: reading the backups made before the encryption failed: %s", e.what());
                } catch (...) {
                    GUILogPrintf("Security: reading the backups made before the encryption failed");
                }
            },
            [this, id, out] { deliverBackups(id, *out); })) {
        GUILogPrintf("Security: the backups made before the encryption were not read, the call runner is closed");
        deliverBackups(id, *out);
        return true;
    }
    m_encrypting = true;
    emit encryptingChanged();
    return true;
}

void SecurityAdapter::deliverBackups(quint64 id, const BackupsOut& out)
{
    if (!m_open_id || *m_open_id != id || m_phase != Phase::Encrypting) {
        GUILogPrintf("Security: list of old backups for request %d dropped", id);
        return;
    }
    // Set before the finish step, so a finished handler sees it.
    QStringList paths;
    for (const std::string& path : out.paths) paths << QString::fromStdString(path);
    if (m_old_backups != paths) {
        m_old_backups = paths;
        emit oldBackupsChanged();
    }
    finish(id, Encrypted, EncryptedText(m_shell.ipcActive()), Ending{Closing::Quit, nullptr});
}

bool SecurityAdapter::answerChangePassphrase(quint64 id, const QString& old_passphrase,
                                             const QString& new_passphrase, const QString& repeat)
{
    if (!answerable(id, ChangePassphrase, Phase::Prompted, "change answer")) return false;
    if (old_passphrase.isEmpty() || new_passphrase.isEmpty()) {
        emit passphraseFailed(id, Empty);
        return true;
    }
    if (new_passphrase != repeat) {
        emit passphraseFailed(id, Mismatch);
        return true;
    }

    auto old_secure = std::make_shared<SecureString>(ToSecureString(old_passphrase));
    auto new_secure = std::make_shared<SecureString>(ToSecureString(new_passphrase));
    const bool nul = old_secure->find('\0') != std::string::npos;
    return startCall(id, nul, [old_secure, new_secure](interfaces::Wallet& wallet, Answer& answer) {
        if (!wallet.changeWalletPassphrase(*old_secure, *new_secure)) return false;
        // The passphrase is changed, whatever this read does: a failure only
        // drops the note.
        try {
            const AutoUnlockStoreStatus status = wallet.getAutoUnlockStatus();
            if (status.configured && status.scope == "helper") answer.helper_location = status.location;
        } catch (const std::exception& e) {
            GUILogPrintf("Security: reading the autounlock status failed: %s", e.what());
        } catch (...) {
            GUILogPrintf("Security: reading the autounlock status failed");
        }
        return true;
    });
}

bool SecurityAdapter::answerUnlock(quint64 id, const QString& passphrase, bool stakingOnly)
{
    if (!answerable(id, UnlockStaking, Phase::Prompted, "unlock answer")) return false;
    if (passphrase.isEmpty()) {
        emit passphraseFailed(id, Empty);
        return true;
    }

    auto secure = std::make_shared<SecureString>(ToSecureString(passphrase));
    const bool nul = secure->find('\0') != std::string::npos;
    // A standing change of the wallet's state, which the user locks again; a
    // capability would end after five minutes or with the connection.
    return startCall(id, nul, [secure, stakingOnly](interfaces::Wallet& wallet, Answer&) {
        return wallet.unlockWallet(*secure, stakingOnly); // QML-STANDING-UNLOCK: the user's own unlock, as Widgets' Unlock button makes it.
    });
}

bool SecurityAdapter::startCall(quint64 id, bool nul, std::function<bool(interfaces::Wallet&, Answer&)> call)
{
    if (m_runner->closed()) {
        // A QML handler run between the runner's close and the detach: nobody
        // would be told how the call ended.
        GUILogPrintf("Security: %s answer refused, the call runner is closed", OpName(m_open_op));
        finish(id, NotReady);
        return false;
    }

    const auto answer = std::make_shared<Answer>(*this);
    answer->nul = nul;

    // The job shares the wallet, and reaches this object only through the
    // answer, so it can outlive the detach and the object itself. The call's
    // closure holds the passphrases, which are cleansed when the job is
    // destroyed.
    auto job = [wallet = m_wallet, answer, call = std::move(call), id, name = OpName(m_open_op)] {
        // Nothing may escape a job. In the split build the call crosses IPC,
        // and a disconnect during it raises.
        try {
            if (!answer->cancel) {
                const PassphraseAttemptCancel cancel(answer->cancel);
                GUILogPrintf("Security: %s call started", name);
                answer->accepted = call(*wallet, *answer);
                GUILogPrintf("Security: %s call returned %s", name, answer->accepted ? "true" : "false");
            }
        } catch (const std::exception& e) {
            // Logged here, because at quit nobody is left to be told.
            GUILogPrintf("Security: %s call threw: %s", name, e.what());
            answer->error = std::current_exception();
            answer->what = e.what();
        } catch (...) {
            GUILogPrintf("Security: %s call threw a non-standard exception", name);
            answer->error = std::current_exception();
        }
        answer->Deliver([id](SecurityAdapter& adapter) { adapter.deliverAnswer(id); });
    };

    GuiIpcWorker* const worker = GuiIpcWorker::Current(GuiIpcWorker::Role::Modal);
    if (!worker || !worker->Post(std::move(job)).valid()) {
        // Reported as an answer that was refused, with nothing tried, as
        // AskPassphraseDialog does.
        GUILogPrintf("Security: no thread is running to make the %s call", OpName(m_open_op));
        answer->Deliver([id](SecurityAdapter& adapter) { adapter.deliverAnswer(id); });
    }
    m_answer = answer;
    m_refused = false;
    m_phase = Phase::InFlight;
    emit inFlightChanged();
    return true;
}

void SecurityAdapter::deliverAnswer(quint64 id)
{
    if (!m_open_id || *m_open_id != id || m_phase != Phase::InFlight || !m_answer) {
        GUILogPrintf("Security: result for request %d dropped", id);
        return;
    }
    // Taken out: from here no call runs. The phase stays, so a change's hold
    // does, until its ending has one of its own.
    const std::shared_ptr<Answer> answer = std::exchange(m_answer, nullptr);

    if (answer->error) {
        if (m_open_op == ChangePassphrase) {
            // Never handed to the policy, which ends the process for anything
            // but a lost connection: the user must first be told that either
            // passphrase may open the wallet.
            const bool lost = m_is_disconnect && !answer->what.empty() && m_is_disconnect(answer->what);
            finish(id, Unknown, ChangeUnknownText(lost),
                   Ending{lost ? Closing::Quit : Closing::QuitIfRemembered, nullptr});
            return;
        }
        // Thrown again on the serial lane, so that the runner's one policy
        // classifies it: a lost connection quits, and anything else is fatal.
        // Either way the request stays as it is until detach. A refused post
        // means the module is already going, and the log has the text.
        (void)m_runner->postSerial([error = answer->error] { std::rethrow_exception(error); }, {});
        return;
    }

    if (answer->accepted) {
        // Also after a cancel that came too late to stop the call.
        if (m_open_op == ChangePassphrase) {
            finish(id, Changed, ChangedText(answer->helper_location), Ending{Closing::QuitIfRemembered, nullptr});
        } else {
            finish(id, Unlocked);
        }
        return;
    }

    // Before the cancel's row: a quit the user asked for sets that flag too,
    // and the user must still be told which passphrase is valid.
    if (m_open_op == ChangePassphrase && m_quit_remembered) {
        finishNotChanged(id);
        return;
    }

    if (answer->cancel) {
        finish(id, Cancelled);
        return;
    }

    // A wrong passphrase: the request waits for another answer.
    m_phase = Phase::Prompted;
    m_refused = m_open_op == ChangePassphrase;
    emit inFlightChanged();
    emit passphraseFailed(id, answer->nul ? WrongPassphraseNul : WrongPassphrase);
}

bool SecurityAdapter::cancel(quint64 id)
{
    if (!attached()) {
        GUILogPrintf("Security: cancel refused, not attached");
        return false;
    }
    if (!m_open_id || *m_open_id != id) {
        GUILogPrintf("Security: cancel refused, request %d is not open", id);
        return false;
    }
    if (m_phase == Phase::Encrypting) {
        GUILogPrintf("Security: cancel refused, the encryption of request %d was confirmed", id);
        return false;
    }
    if (m_phase == Phase::InFlight) {
        if (!m_answer) {
            GUILogPrintf("Security: cancel refused, the call of request %d has failed", id);
            return false;
        }
        // The answer's delivery finishes the request.
        m_answer->cancel = true;
        if (!m_cancelling) {
            m_cancelling = true;
            emit cancellingChanged();
        }
        return true;
    }
    finish(id, Cancelled);
    return true;
}

void SecurityAdapter::finish(quint64 id, Result result, const QString& message, std::optional<Ending> ending)
{
    if (!m_open_id || *m_open_id != id) return;
    // First, before the request's own hold ends and before anything is
    // emitted: a quit asked for in between would find no hold.
    const bool notice_quits = ending && ending->closing != Closing::QuitIfRemembered;
    if (ending) m_notices.emplace(id, *std::move(ending));
    const bool was_in_flight = inFlight();
    const bool was_cancelling = m_cancelling;
    const bool was_quit_held = m_quit_held;
    const bool was_encrypting = m_encrypting;
    clearRequest();
    // Closing the notice ends the program, so an exit is not asked about.
    if (notice_quits) m_shell.setQuitPending(true);
    if (m_latch) m_latch->release(WalletPromptLatch::Owner::Security);
    emit busyChanged();
    if (was_in_flight) emit inFlightChanged();
    if (was_cancelling) emit cancellingChanged();
    if (was_quit_held) emit quitHeldChanged();
    if (was_encrypting) emit encryptingChanged();
    emit finished(id, result, message);
}

void SecurityAdapter::finishNotChanged(quint64 id)
{
    finish(id, NotChanged, NotChangedText(), Ending{Closing::QuitIfRemembered, nullptr});
}

void SecurityAdapter::acknowledge(quint64 id)
{
    const auto it = m_notices.find(id);
    if (it == m_notices.end()) return;
    const Ending ending = it->second;
    m_notices.erase(it);

    switch (ending.closing) {
    case Closing::QuitIfRemembered:
        if (!holding() && m_hold_ended) m_hold_ended(/*may_quit=*/true);
        return;
    case Closing::Quit:
        quitOnce();
        return;
    case Closing::Report:
        // A remembered quit is not made: the event loop could end before the
        // policy has the error, and drop it. The policy ends the process.
        if (m_hold_ended) m_hold_ended(/*may_quit=*/false);
        if (!m_runner || !m_runner->postSerial([error = ending.error] { std::rethrow_exception(error); }, {})) {
            m_frontend.requestQuit();
        }
        return;
    }
}

void SecurityAdapter::quitNow()
{
    m_frontend.requestQuit();
}

void SecurityAdapter::quitOnce()
{
    if (m_quit_sent) return;
    m_quit_sent = true;
    m_encrypt_quit_timer.stop();
    m_frontend.requestQuit();
}

quint64 SecurityAdapter::lock()
{
    const quint64 id = ++m_next_id;
    if (!attached()) {
        refuseQueued(id, NotReady);
        return id;
    }
    interfaces::Wallet& wallet = *m_wallet;
    const std::function<bool(const std::string&)> is_disconnect = m_is_disconnect;
    auto out = std::make_shared<LockOut>();
    if (!m_runner->postSerial(
            [&wallet, out, is_disconnect] {
                try {
                    out->ok = wallet.lockWallet();
                } catch (const std::exception& e) {
                    if (is_disconnect && is_disconnect(e.what())) throw;
                    GUILogPrintf("Security: lock call threw: %s", e.what());
                }
            },
            [this, id, out] { emit finished(id, out->ok ? Locked : Failed, QString()); })) {
        GUILogPrintf("Security: lock refused, the call runner is closed");
        refuseQueued(id, NotReady);
    }
    return id;
}

void SecurityAdapter::onKey(const QKeyEvent& event)
{
    // AskPassphraseDialog's rule, for key presses only: Caps Lock toggles; a
    // letter that is lower case with Shift, or upper case without it, sets
    // the flag; any other letter clears it.
    if (event.key() == Qt::Key_CapsLock) {
        setCapsLockOn(!m_caps_lock_on);
        return;
    }
    const QString text = event.text();
    if (text.isEmpty()) return;
    const QChar c = text.at(0);
    const bool shift = (event.modifiers() & Qt::ShiftModifier) != 0;
    if ((shift && c.isLower()) || (!shift && c.isUpper())) {
        setCapsLockOn(true);
    } else if (c.isLetter()) {
        setCapsLockOn(false);
    }
}

void SecurityAdapter::setCapsLockOn(bool on)
{
    if (m_caps_lock_on == on) return;
    m_caps_lock_on = on;
    emit capsLockOnChanged();
}

void SecurityAdapter::installCapsLockFilter()
{
    if (m_caps_filter_installed) return;
    if (QCoreApplication* app = QCoreApplication::instance()) {
        app->installEventFilter(m_caps_filter.get());
        m_caps_filter_installed = true;
    }
}

void SecurityAdapter::removeCapsLockFilter()
{
    if (!m_caps_filter_installed) return;
    if (QCoreApplication* app = QCoreApplication::instance()) app->removeEventFilter(m_caps_filter.get());
    m_caps_filter_installed = false;
}
