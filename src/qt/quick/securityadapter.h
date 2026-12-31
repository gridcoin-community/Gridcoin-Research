// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SECURITYADAPTER_H
#define BITCOIN_QT_QUICK_SECURITYADAPTER_H

#include <support/allocators/secure.h>

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QtGlobal>

#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>

class GuiFrontEnd;
class QKeyEvent;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class ShellAdapter;
class WalletPromptLatch;

namespace interfaces {
class Wallet;
} // namespace interfaces

//! The QML singleton `Security`: the wallet's passphrase prompts (encrypt,
//! change the passphrase, unlock for staking) and the lock. It is owned by
//! QmlProvider, which hands QML this instance through create().
//!
//! Each prompt is a request, then signals, then answers. A request takes the
//! prompt latch WalletOps shares, so one wallet operation or passphrase
//! prompt runs at a time across the module, and reads the wallet's lock state
//! once on the call runner's serial lane.
//!
//! The change and the unlock do not run on the serial lane: a refused
//! passphrase is held back for up to thirty seconds, and every status read of
//! the module would wait behind it. They run on the modal GuiIpcWorker, as
//! AskPassphraseDialog's do, and may still run when detach() returns. The
//! encryption the user confirms runs on the GUI thread inside confirmEncrypt,
//! as Widgets encrypts (doc/qml-module-api.md section 6). Every other wallet
//! call runs on the serial lane, but for the autounlock status, which a
//! change's job reads after the change. QML hands a passphrase over as an
//! answer's argument; the adapter keeps it only in a SecureString, reserved to
//! the largest passphrase before it is filled.
//!
//! Some endings must be read before the application goes. The adapter knows
//! whether one of them holds a quit (holdCoreStop(), holdUserQuit()); the front
//! end remembers the quit and makes it when the adapter says the hold ended.
class SecurityAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Security)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool inFlight READ inFlight NOTIFY inFlightChanged)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY cancellingChanged)
    Q_PROPERTY(bool quitHeld READ quitHeld NOTIFY quitHeldChanged)
    Q_PROPERTY(bool encrypting READ encrypting NOTIFY encryptingChanged)
    Q_PROPERTY(QStringList oldBackups READ oldBackups NOTIFY oldBackupsChanged)
    Q_PROPERTY(bool capsLockOn READ capsLockOn NOTIFY capsLockOnChanged)

public:
    //! What a passphrase request is for.
    enum Op { Encrypt, ChangePassphrase, UnlockStaking };
    Q_ENUM(Op)
    //! How a request or a lock ended.
    enum Result {
        NotReady,      //!< Unattached, or the runner refused the call.
        Busy,          //!< The prompt latch is held.
        NotApplicable, //!< The wallet's state does not allow it.
        Cancelled,     //!< Cancelled, or the confirmation was declined.
        Encrypted,     //!< Encrypted; the application must quit.
        Changed,       //!< The passphrase was changed.
        NotChanged,    //!< The change was refused, and a quit waits for its result.
        Unknown,       //!< The encryption or the change threw: it may have happened.
        Unlocked,      //!< Unlocked, for staking only or fully.
        Locked,        //!< lock() locked the wallet.
        Failed         //!< The call failed, or a lock-state read or a lock threw.
    };
    Q_ENUM(Result)
    //! Why an answer failed; the request waits for another answer.
    enum Failure { Empty, Mismatch, WrongPassphrase, WrongPassphraseNul };
    Q_ENUM(Failure)

    //! GUI thread: a notice was closed, or could not be shown, and a quit
    //! that was remembered is now made or dropped. `may_quit` true means that
    //! nothing else holds it; false that it must not be made, because an
    //! encryption's error on its way to the runner's policy ends the process.
    using HoldEnded = std::function<void(bool may_quit)>;

    //! `marker` identifies the provider that owns this instance. `frontend`
    //! is asked to quit. `shell` tells a split (-multiprocess) build, and is told
    //! of an ending whose notice ends the program when it is closed. Both must
    //! outlive this object.
    SecurityAdapter(int marker, GuiFrontEnd& frontend, ShellAdapter& shell);
    //! A change or an unlock still running no longer reports to this object.
    ~SecurityAdapter() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static SecurityAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! The runner and the latch must outlive the matching detach(). The wallet
    //! is shared: a job still running after the detach keeps it.
    //! `is_disconnect` recognises a lost connection to the core by the text of
    //! a call's exception.
    void attach(std::shared_ptr<interfaces::Wallet> wallet, QmlCallRunner& runner, WalletPromptLatch& latch,
                std::function<bool(const std::string&)> is_disconnect);
    //! Marks the adapter unattached and drops the open request, the notices'
    //! holds and the wallet without a signal, releasing the latch if the
    //! adapter holds it. A change or an unlock still running is cancelled,
    //! logged by its name and not waited for. Called after the runner was
    //! drained, so no serial call runs. Safe on an adapter that was never or
    //! only partly attached.
    void detach();

    //! Whether a quit the core's going asks for must wait: always false in the
    //! single-process build. In the split build true from the return of an
    //! encryption that succeeded or threw until its notice is closed, while a
    //! change runs, and while a change's ending notice is open. A change that
    //! was refused and whose window is still open is finished here as
    //! NotChanged, whose notice then holds; so finished() can be emitted, and
    //! the hold can end, before this returns. The caller remembers the quit
    //! first.
    bool holdCoreStop();
    //! Whether a quit the user asks for inside the application must wait, in
    //! both builds: while a change runs, which it cancels, and between an
    //! encryption's return and its notice.
    bool holdUserQuit();
    //! Sets the function described at HoldEnded; an empty one is allowed. It is
    //! not called when closing the notice quits in any case.
    void setHoldEnded(HoldEnded hold_ended);

    //! A test hook: how long after a single-process encryption the adapter
    //! asks the front end to quit when its notice was not closed.
    void setEncryptQuitTimeout(std::chrono::milliseconds timeout);

    //! Requests. Each returns a fresh id; finished(id, ...) ends it, unless its
    //! lock-state read loses the connection or an unlock's call throws: that
    //! goes to the runner's policy, and the request stays open until detach().
    Q_INVOKABLE quint64 requestEncrypt();
    Q_INVOKABLE quint64 requestChangePassphrase();
    Q_INVOKABLE quint64 requestStakingUnlock();

    //! Answers the open Encrypt request's passphrase prompt. False, and
    //! nothing done, unless `id` is that request and is prompted.
    Q_INVOKABLE bool answerEncrypt(quint64 id, const QString& passphrase, const QString& repeat);
    //! Answers the encryption's confirmation. Yes runs the encryption here, on
    //! the GUI thread, before it returns. After a success the request finishes
    //! later, once the list of old backups was read; in every other case, and
    //! when the runner was closed during the call, it has finished when this
    //! returns.
    Q_INVOKABLE bool confirmEncrypt(quint64 id, bool yes);
    Q_INVOKABLE bool answerChangePassphrase(quint64 id, const QString& old_passphrase,
                                            const QString& new_passphrase, const QString& repeat);
    Q_INVOKABLE bool answerUnlock(quint64 id, const QString& passphrase, bool stakingOnly);
    //! Cancels the open request. While its change or unlock runs, the call is
    //! asked to stop and the request finishes when the call has returned, but
    //! for an unlock that throws; in the split build the core does not see the
    //! cancel. False, and nothing done, once the encryption was confirmed, and
    //! once an unlock's call has failed with an error.
    Q_INVOKABLE bool cancel(quint64 id);
    //! The notice of request `id` was closed, or could not be shown. Ends the
    //! notice's hold and does what its closing owes; an id with no such notice
    //! is ignored.
    Q_INVOKABLE void acknowledge(quint64 id);
    //! The held page's "Close now": quits at once, whatever holds a quit.
    Q_INVOKABLE void quitNow();

    //! Locks the wallet. It takes no latch. finished(id, ...) follows, unless
    //! the connection to the core is lost: that goes to the runner's policy.
    Q_INVOKABLE quint64 lock();

    int marker() const { return m_marker; }
    //! A passphrase request is open (and so holds the latch).
    bool busy() const { return m_open_id.has_value(); }
    //! The open request's change or unlock is posted and has not delivered. Once
    //! an unlock has thrown, it stays true until detach().
    bool inFlight() const { return m_open_id && m_phase == Phase::InFlight; }
    //! That call was cancelled by cancel(). True until the request finishes, or
    //! until detach() when an unlock has thrown.
    bool cancelling() const { return m_cancelling; }
    //! The user asked to quit while the open request's change runs.
    bool quitHeld() const { return m_quit_held; }
    //! The wallet was encrypted, and the request has not finished yet.
    bool encrypting() const { return m_encrypting; }
    //! The automatic backups made before the encryption, by path.
    QStringList oldBackups() const { return m_old_backups; }
    bool capsLockOn() const { return m_caps_lock_on; }

signals:
    void busyChanged();
    void inFlightChanged();
    void cancellingChanged();
    void quitHeldChanged();
    void encryptingChanged();
    void oldBackupsChanged();
    void capsLockOnChanged();
    void passphraseRequested(quint64 id, SecurityAdapter::Op op);
    void passphraseFailed(quint64 id, SecurityAdapter::Failure reason);
    void encryptConfirmationRequested(quint64 id);
    void finished(quint64 id, SecurityAdapter::Result result, const QString& message);

private:
    class CapsLockFilter;
    struct ReadOut;
    struct LockOut;
    struct BackupsOut;
    struct Answer;

    //! The open request's phase.
    enum class Phase { Reading, Prompted, Confirming, InFlight, Encrypting };

    //! What closing an ending's notice does.
    enum class Closing {
        QuitIfRemembered, //!< Tells the front end that the hold ended.
        Quit,             //!< Quits, whether or not a quit is remembered.
        Report            //!< Hands the encryption's error to the runner's policy.
    };
    //! An ending whose notice has not been closed.
    struct Ending {
        Closing closing;
        std::exception_ptr error; //!< Closing::Report only.
    };

    bool attached() const { return m_wallet && m_runner && m_latch; }
    quint64 beginRequest(Op op);
    //! Emits finished(id, result) from the event loop, not from the caller.
    void refuseQueued(quint64 id, Result result);
    //! True when `id` is the open request, its op is `op` and its phase
    //! `phase`; otherwise logs why the answer named `answer` was refused.
    bool answerable(quint64 id, Op op, Phase phase, const char* answer) const;
    void deliverRead(quint64 id, const ReadOut& out);
    //! Posts the open request's one wallet call to the modal worker. `call`
    //! returns whether the wallet accepted it. `nul`: the passphrase the
    //! wallet checks holds a zero byte. False, with the request finished, once
    //! the runner is closed.
    bool startCall(quint64 id, bool nul, std::function<bool(interfaces::Wallet&, Answer&)> call);
    void deliverAnswer(quint64 id);
    void deliverBackups(quint64 id, const BackupsOut& out);
    //! Ends the open request `id`; does nothing for any other id. With an
    //! `ending`, the result's notice holds from here until acknowledge(id).
    void finish(quint64 id, Result result, const QString& message = QString(),
                std::optional<Ending> ending = std::nullopt);
    //! Finishes the open change as NotChanged, for the quit that waits.
    void finishNotChanged(quint64 id);
    //! The open request is a change whose call is running.
    bool changeRunning() const;
    //! Something holds a quit: an ending's open notice, a running change, or
    //! an encryption whose notice has not opened. Which quits it holds depends
    //! on the build and on who asks.
    bool holding() const;
    void quitOnce();
    //! Clears the flags of a request that ended, without a signal.
    void clearRequest();
    //! Tells a running call to stop, and that nobody wants its outcome.
    void disownAnswer();
    void onKey(const QKeyEvent& event);
    void setCapsLockOn(bool on);
    void installCapsLockFilter();
    void removeCapsLockFilter();

    int m_marker;
    GuiFrontEnd& m_frontend;
    ShellAdapter& m_shell;
    std::shared_ptr<interfaces::Wallet> m_wallet;
    QmlCallRunner* m_runner{nullptr};
    WalletPromptLatch* m_latch{nullptr};
    std::function<bool(const std::string&)> m_is_disconnect;
    HoldEnded m_hold_ended;
    quint64 m_next_id{0};

    std::optional<quint64> m_open_id;
    Op m_open_op{Encrypt};
    Phase m_phase{Phase::Reading};
    //! What the running change or unlock shares with this object; null when
    //! none runs.
    std::shared_ptr<Answer> m_answer;
    //! The wallet refused the open change's last answer.
    bool m_refused{false};
    bool m_cancelling{false};
    bool m_quit_held{false};
    bool m_encrypting{false};
    //! The confirmed passphrase, held only while the confirmation is open.
    std::optional<SecureString> m_pending;

    //! A hold was asked for and granted, so the front end remembers a quit.
    bool m_quit_remembered{false};
    //! The endings whose notices are open, by request.
    std::map<quint64, Ending> m_notices;

    //! After an encryption that succeeded or threw: the three requests are
    //! refused until the quit.
    bool m_refuse_after_encryption{false};
    bool m_quit_sent{false};
    QTimer m_encrypt_quit_timer;
    QStringList m_old_backups;

    bool m_caps_lock_on{false};
    std::unique_ptr<CapsLockFilter> m_caps_filter;
    bool m_caps_filter_installed{false};
};

static_assert(!std::is_default_constructible_v<SecurityAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_SECURITYADAPTER_H
