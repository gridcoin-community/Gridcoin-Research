// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "securitytests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "securityfakes.h"
#include "windowtestutil.h"

#include <interfaces/wallet.h>
#include <qt/guiipcinfo.h>
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/peertablemodel.h>
#include <qt/quick/networkadapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlengine.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/securityadapter.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/interfacefakes.h>
#include <qt/test/modelfakes.h>
#include <qt/walletmodel.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QCursor>
#include <QEvent>
#include <QFile>
#include <QGuiApplication>
#include <QList>
#include <QMetaObject>
#include <QMetaProperty>
#include <QMetaType>
#include <QPointer>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRectF>
#include <QRegularExpression>
#include <QScreen>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <QTranslator>
#include <QUrl>
#include <QVariant>
#include <QWindow>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using qml_test::ActivationStays;
using qml_test::Child;
using qml_test::Click;
using qml_test::CloseSignals;
using qml_test::Enabled;
using qml_test::EvaluateIn;
using qml_test::LogCapture;
using qml_test::MainWindow;
using qml_test::MarkingTranslator;
using qml_test::NoQuitOnLastWindow;
using qml_test::Preamble;
using qml_test::Press;
using qml_test::PumpThrough;
using qml_test::ReapPool;
using qml_test::TakeFailures;
using qml_test::Text;
using qml_test::Visible;
using Method = qt_test::ScriptedWallet::Method;
using Owner = WalletPromptLatch::Owner;
using Result = SecurityAdapter::Result;
using Failure = SecurityAdapter::Failure;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};
//! The security windows' host, loaded on its own.
const QUrl HOST_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/SecurityHost.qml")};

//! How long a test waits for something it expects. Only a failure waits this
//! long, so a loaded machine has the time. It must stay under 30 s: a read held
//! by qt_test::FakeLatch lets go after that time, a change or an unlock that
//! SecurityFakeWallet holds after 60 s, and the watchdog ends a test after
//! 120 s.
constexpr auto WAIT_BOUND{5s};
//! The same for Qt's own waits, which take milliseconds.
constexpr int WAIT_BOUND_MS{std::chrono::duration_cast<std::chrono::duration<int, std::milli>>(WAIT_BOUND).count()};

//! The shared helpers with this file's bound.
bool LoopReturns(const std::function<void()>& act)
{
    return qml_test::LoopReturns(act, WAIT_BOUND);
}

bool ComesBackBelow(QQuickWindow* main, QWindow* top, const std::function<void()>& show)
{
    return qml_test::ComesBackBelow(main, top, show, WAIT_BOUND);
}

//! What libmultiprocess throws from a call whose connection was lost.
const std::string DISCONNECT = "IPC client method call interrupted by disconnect.";

//! A non-ASCII passphrase: ten UTF-8 bytes, inside every small-string buffer.
QString NonAscii()
{
    return QString::fromUtf8("p\xc3\xa4ssw\xc3\xb6rd");
}

std::string Utf8(const QString& text)
{
    return text.toUtf8().toStdString();
}

QString BusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

//! A front end whose provider is installed, its real call runner, the modal
//! worker and the scripted wallet Security is attached to. attach() makes the
//! calls QmlFrontEnd::setIpcConnectionInfo and attachModels make, with the
//! front end's disconnect classifier. The worker is made after the wallet and
//! before the front end, as main() makes it. The destructor lets a held call go
//! and detaches, as GuiMain does after its loop.
template <typename FrontEnd>
struct BenchOf {
    explicit BenchOf(bool with_worker = true) : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        if (with_worker) worker.emplace(GuiIpcWorker::Role::Modal);
        QmlProvider::install(&fe.provider());
    }
    ~BenchOf()
    {
        fake.releaseAll();
        fe.detachModels();
    }
    BenchOf(const BenchOf&) = delete;
    BenchOf& operator=(const BenchOf&) = delete;

    //! `split`: as in a -multiprocess build with a connection to the core.
    void attach(bool split = false)
    {
        if (split) {
            GuiIpcInfo info;
            info.active = true;
            fe.setIpcConnectionInfo(info);
        }
        security().attach(wallet_ptr, fe.callRunner(), fe.provider().walletPromptLatch(),
                          qml_test::CountingCallbacks(disconnects).is_disconnect);
    }

    //! An encrypted, locked wallet whose passphrase is "old".
    void encrypted()
    {
        fake.setPassphrase("old");
        fake.setLockState(true, true, false);
    }

    SecurityAdapter& security() { return fe.provider().security(); }
    ShellAdapter& shell() { return fe.provider().shell(); }
    WalletPromptLatch& latch() { return fe.provider().walletPromptLatch(); }

    std::shared_ptr<qml_test::SecurityFakeWallet> wallet_ptr{std::make_shared<qml_test::SecurityFakeWallet>()};
    qml_test::SecurityFakeWallet& fake{*wallet_ptr};
    std::atomic<int> disconnects{0};
    std::optional<GuiIpcWorker> worker;
    FrontEnd fe;
};

//! A bench whose front end counts the quits, and one whose front end also quits
//! the event loop.
using Bench = BenchOf<qml_test::CountingQuitFrontEnd>;
using QuitBench = BenchOf<qml_test::ForwardingQuitFrontEnd>;

//! SecurityHost.qml, loaded over an installed provider. Declared after the
//! front end, so its windows go first.
struct Host {
    explicit Host(QmlFrontEnd& fe) : object(SetupQmlEngine(engine, fe.provider(), HOST_URL)) {}
    QQmlEngine engine;
    std::unique_ptr<QObject> object;
};

//! Spies on the signals of Security that most tests read.
struct Spies {
    explicit Spies(SecurityAdapter& security)
        : requested(&security, &SecurityAdapter::passphraseRequested),
          failed(&security, &SecurityAdapter::passphraseFailed),
          confirm(&security, &SecurityAdapter::encryptConfirmationRequested),
          finished(&security, &SecurityAdapter::finished),
          in_flight(&security, &SecurityAdapter::inFlightChanged),
          caps(&security, &SecurityAdapter::capsLockOnChanged)
    {
    }
    QSignalSpy requested;
    QSignalSpy failed;
    QSignalSpy confirm;
    QSignalSpy finished;
    QSignalSpy in_flight;
    QSignalSpy caps;
};

quint64 IdAt(const QSignalSpy& spy, int index)
{
    return spy.at(index).at(0).toULongLong();
}

SecurityAdapter::Op OpAt(const QSignalSpy& requested, int index)
{
    return requested.at(index).at(1).value<SecurityAdapter::Op>();
}

Failure FailureAt(const QSignalSpy& failed, int index)
{
    return failed.at(index).at(1).value<Failure>();
}

Result ResultAt(const QSignalSpy& finished, int index)
{
    return finished.at(index).at(1).value<Result>();
}

QString MessageAt(const QSignalSpy& finished, int index)
{
    return finished.at(index).at(2).toString();
}

//! The emissions of `spy` whose first argument is `id`.
int CountFor(const QSignalSpy& spy, quint64 id)
{
    int n = 0;
    for (int i = 0; i < spy.count(); ++i) {
        if (IdAt(spy, i) == id) ++n;
    }
    return n;
}

//! The finished emissions for `id` with `result`.
int CountResult(const QSignalSpy& finished, quint64 id, Result result)
{
    int n = 0;
    for (int i = 0; i < finished.count(); ++i) {
        if (IdAt(finished, i) == id && ResultAt(finished, i) == result) ++n;
    }
    return n;
}

//! Pumps until a finished for `id` has arrived; true when one has.
bool WaitFinished(const QSignalSpy& finished, quint64 id)
{
    return qml_test::PumpUntil([&] { return CountFor(finished, id) > 0; }, WAIT_BOUND);
}

//! The result of the last finished for `id`, or NotReady when there is none.
Result LastResult(const QSignalSpy& finished, quint64 id)
{
    for (int i = finished.count() - 1; i >= 0; --i) {
        if (IdAt(finished, i) == id) return ResultAt(finished, i);
    }
    return SecurityAdapter::NotReady;
}

//! Pumps until passphraseRequested has been emitted `n` times in all.
bool WaitPrompt(const QSignalSpy& requested, int n)
{
    return qml_test::PumpUntil([&] { return requested.count() == n; }, WAIT_BOUND);
}

//! Requests an encryption and answers it up to a Yes to the confirmation,
//! waiting for the prompt as an answer must. Returns the request's id, or 0
//! when a step failed.
quint64 ConfirmEncryption(SecurityAdapter& security, Spies& spies)
{
    const int prompts = spies.requested.count();
    const quint64 id = security.requestEncrypt();
    if (!WaitPrompt(spies.requested, prompts + 1) || IdAt(spies.requested, prompts) != id) return 0;
    if (!security.answerEncrypt(id, QStringLiteral("p"), QStringLiteral("p"))) return 0;
    if (!security.confirmEncrypt(id, true)) return 0;
    return id;
}

//! Runs an encryption until it has finished, which after a success is later
//! than the confirmation's return.
quint64 Encrypt(SecurityAdapter& security, Spies& spies)
{
    const quint64 id = ConfirmEncryption(security, spies);
    return id != 0 && WaitFinished(spies.finished, id) ? id : 0;
}

//! Opens a change's or a staking unlock's prompt and answers it with
//! `passphrase` (the change's new one is "new"), then waits until the call is
//! in the wallet. Returns the request's id, or 0 when a step failed.
template <typename B>
quint64 StartCall(B& b, Spies& spies, SecurityAdapter::Op op, const QString& passphrase = QStringLiteral("old"))
{
    const bool change = op == SecurityAdapter::ChangePassphrase;
    const int prompts = spies.requested.count();
    b.fake.call_entered = false;
    SecurityAdapter& security = b.security();
    const quint64 id = change ? security.requestChangePassphrase() : security.requestStakingUnlock();
    if (!WaitPrompt(spies.requested, prompts + 1) || IdAt(spies.requested, prompts) != id) return 0;
    const QString next = QStringLiteral("new");
    if (!(change ? security.answerChangePassphrase(id, passphrase, next, next)
                 : security.answerUnlock(id, passphrase, true))) {
        return 0;
    }
    if (!qml_test::PumpUntil([&] { return b.fake.call_entered.load(); }, WAIT_BOUND)) return 0;
    return id;
}

//! How a change's call ends, in the fake and for the user.
struct ChangeEnding {
    const char* name;
    //! The passphrase the change is answered with; the wallet's is "old".
    const char* given;
    //! What the call throws, or empty.
    std::string throws;
    Result result;
    //! The notice's text and caption.
    const char* text;
    const char* caption;
};

const std::vector<ChangeEnding>& ChangeEndings()
{
    static const std::vector<ChangeEnding> endings{
        {"changed", "old", "", SecurityAdapter::Changed,
         "Wallet passphrase was successfully changed.", "Wallet encrypted"},
        {"not changed", "wrong", "", SecurityAdapter::NotChanged,
         "The wallet passphrase was not changed. The passphrase the wallet had before still opens it.",
         "Passphrase change failed"},
        {"connection lost", "old", DISCONNECT, SecurityAdapter::Unknown,
         "The connection to the Gridcoin core was lost while the passphrase was being changed. Try the new passphrase first, then the old one.",
         "Passphrase change failed"},
        {"other error", "old", "disk", SecurityAdapter::Unknown,
         "The passphrase change ended with an error, and the passphrase may or may not have been changed. Try the old passphrase first, then the new one.",
         "Passphrase change failed"},
    };
    return endings;
}

//! Scripts `ending` in the fake; the caller answers with its `given`.
void Script(qml_test::SecurityFakeWallet& fake, const ChangeEnding& ending)
{
    if (ending.throws.empty()) {
        fake.setChangeThrow(std::nullopt);
    } else {
        fake.setChangeThrow(ending.throws);
    }
}

//! The latest UnlockWallet call the fake logged.
std::optional<qt_test::ScriptedWallet::Call> LastUnlock(const qt_test::ScriptedWallet& wallet)
{
    std::optional<qt_test::ScriptedWallet::Call> last;
    for (const qt_test::ScriptedWallet::Call& call : wallet.log()) {
        if (call.method == Method::UnlockWallet) last = call;
    }
    return last;
}

//! Waits until every call posted on the serial lane so far has run, and its
//! delivery or its error has been handled.
bool WaitSerialLane(QmlFrontEnd& fe)
{
    const auto done = std::make_shared<bool>(false);
    return fe.callRunner().postSerial([] {}, [done] { *done = true; }) &&
           qml_test::PumpUntil([&] { return *done; }, WAIT_BOUND);
}

//! Processes events until a timer of `span`, started now, has fired. PumpFor
//! goes by the clock: when the event loop stands still meanwhile, it can end
//! before a shorter timer that is overdue has fired.
bool PumpPast(std::chrono::milliseconds span)
{
    const auto fired = std::make_shared<bool>(false);
    QTimer::singleShot(span, Qt::PreciseTimer, qApp, [fired] { *fired = true; });
    return qml_test::PumpUntil([&] { return *fired; }, WAIT_BOUND);
}

//! The newest passphrase window under `root`, or null when there is none: a
//! released window stays a child until its deferred delete runs, so a lookup
//! after a request waits until the window it finds is shown.
QQuickWindow* PassphraseWindow(QObject* root)
{
    if (!root) return nullptr;
    const QList<QQuickWindow*> windows = root->findChildren<QQuickWindow*>(QStringLiteral("passphraseWindow"));
    return windows.isEmpty() ? nullptr : windows.last();
}

//! Pumps until the newest passphrase window is shown; null when none is.
QQuickWindow* WaitWindow(QObject* root)
{
    QQuickWindow* window = nullptr;
    const auto shown = [&] {
        window = PassphraseWindow(root);
        return window && window->isVisible();
    };
    return qml_test::PumpUntil(shown, WAIT_BOUND) ? window : nullptr;
}

//! The visible notice windows, each its own top-level window.
std::vector<QWindow*> Notices()
{
    std::vector<QWindow*> notices;
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        if (window->isVisible() && window->objectName() == QLatin1String("securityNoticeWindow")) {
            notices.push_back(window);
        }
    }
    return notices;
}

//! Pumps until exactly one notice is shown; null when it is not.
QWindow* WaitNotice()
{
    return qml_test::PumpUntil([] { return Notices().size() == 1; }, WAIT_BOUND) ? Notices().front() : nullptr;
}

//! What a notice says: its styled text and its plain text.
QString NoticeText(QWindow* notice)
{
    return Text(Child(notice, "noticeText")) + Text(Child(notice, "noticePlainText"));
}

//! The one visible notice whose text contains `part`, or null.
QWindow* NoticeWith(const QString& part)
{
    QWindow* found = nullptr;
    for (QWindow* window : Notices()) {
        if (!NoticeText(window).contains(part)) continue;
        if (found) return nullptr;
        found = window;
    }
    return found;
}

//! Closes a notice with its OK button and waits until it has gone.
bool Dismiss(QWindow* notice)
{
    const QPointer<QWindow> window(notice);
    if (!Click(Child(notice, "noticeOkButton"))) return false;
    return qml_test::PumpUntil([&] { return !window || !window->isVisible(); }, WAIT_BOUND);
}

//! The harness wallet, as the SecurityFakeWallet the test gave it.
qml_test::SecurityFakeWallet& FakeOf(qml_test::ModelHarness& harness)
{
    return static_cast<qml_test::SecurityFakeWallet&>(harness.wallet());
}

//! The core message on screen, or null.
QWindow* CoreMessage()
{
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        if (window->isVisible() && window->objectName() == QLatin1String("coreMessageWindow")) return window;
    }
    return nullptr;
}

//! A translator for OptionsDialog's OK and Cancel only, with the mnemonic
//! forms other locales use: a "(&X)" group, once after a space.
class MnemonicTranslator : public QTranslator
{
public:
    QString translate(const char* context, const char* source_text, const char* disambiguation = nullptr,
                      int n = -1) const override
    {
        Q_UNUSED(disambiguation);
        Q_UNUSED(n);
        if (QByteArray(context) != "OptionsDialog") return QString();
        if (QByteArray(source_text) == "&OK") return QString::fromUtf8("\xe7\xa1\xae\xe5\xae\x9a(&O)");
        if (QByteArray(source_text) == "&Cancel") return QString::fromUtf8("\xe3\x82\xad\xe3\x83\xa3\xe3\x83\xb3\xe3\x82\xbb\xe3\x83\xab (&C)");
        return QString();
    }

    bool isEmpty() const override { return false; }
};

//! Shows `window` and waits until it is exposed.
bool ShowProbe(QQuickWindow& window)
{
    window.resize(200, 200);
    window.show();
    return QTest::qWaitForWindowExposed(&window, WAIT_BOUND_MS);
}

//! Adds the texts shown under `item`, in the order their file declares them.
void AddShownTexts(const QQuickItem* item, QStringList& texts)
{
    if (!item->isVisible()) return;
    if (item->inherits("QQuickText")) {
        const QString text = item->property("text").toString();
        if (!text.isEmpty()) texts << text;
    }
    for (const QQuickItem* child : item->childItems()) AddShownTexts(child, texts);
}

//! Every text a window shows, those of its buttons and boxes included.
QStringList ShownTexts(const QWindow* window)
{
    QStringList texts;
    if (const auto* quick = qobject_cast<const QQuickWindow*>(window)) AddShownTexts(quick->contentItem(), texts);
    return texts;
}

//! A text of AskPassphraseDialog's, or OptionsDialog's Cancel and OK, as
//! MarkingTranslator marks them.
QString Ask(const char* text)
{
    return QStringLiteral("[AskPassphraseDialog] ") + QString::fromUtf8(text);
}
const QString MARKED_CANCEL = QStringLiteral("[OptionsDialog] Cancel");
const QString MARKED_OK = QStringLiteral("[OptionsDialog] OK");

//! Activates `window`, then clicks `key` on it.
bool PressActive(QWindow* window, Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier)
{
    window->requestActivate();
    if (!QTest::qWaitForWindowActive(window, WAIT_BOUND_MS)) return false;
    Press(window, key, modifiers);
    return true;
}

//! One row for the change and one for the unlock.
void AddOpRows()
{
    QTest::addColumn<bool>("change");
    QTest::newRow("change") << true;
    QTest::newRow("unlock") << false;
}

} // namespace

void QmlSecurityTests::cleanup()
{
    QVERIFY2(GuiIpcWorker::Current(GuiIpcWorker::Role::Modal) == nullptr, "a test left a modal worker");
    const auto failures = TakeFailures();
    QVERIFY2(failures.empty(), failures.empty() ? "" : failures.front().first.c_str());
    QVERIFY2(qml_test::g_rethrown.empty(), "a test left an exception in Qt's event delivery");
}

void QmlSecurityTests::encryptRejectsEmptyAndMismatch()
{
    qml_test::Watchdog watchdog("encryptRejectsEmptyAndMismatch");
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    const quint64 id = security.requestEncrypt();
    QVERIFY(id != 0);
    QVERIFY(WaitPrompt(spies.requested, 1));
    QCOMPARE(IdAt(spies.requested, 0), id);
    QCOMPARE(OpAt(spies.requested, 0), SecurityAdapter::Encrypt);

    QVERIFY(security.answerEncrypt(id, QString(), QString()));
    QCOMPARE(spies.failed.count(), 1);
    QCOMPARE(IdAt(spies.failed, 0), id);
    QCOMPARE(FailureAt(spies.failed, 0), SecurityAdapter::Empty);
    QVERIFY(security.answerEncrypt(id, QStringLiteral("a"), QStringLiteral("b")));
    QCOMPARE(spies.failed.count(), 2);
    QCOMPARE(FailureAt(spies.failed, 1), SecurityAdapter::Mismatch);
    // One of the two alone is empty, not a mismatch.
    QVERIFY(security.answerEncrypt(id, QString(), QStringLiteral("b")));
    QVERIFY(security.answerEncrypt(id, QStringLiteral("a"), QString()));
    QCOMPARE(spies.failed.count(), 4);
    QCOMPARE(FailureAt(spies.failed, 2), SecurityAdapter::Empty);
    QCOMPARE(FailureAt(spies.failed, 3), SecurityAdapter::Empty);
    QCOMPARE(spies.confirm.count(), 0);
    QVERIFY(security.busy());

    QVERIFY(!security.confirmEncrypt(id, true));
    QCOMPARE(b.fake.encrypt_calls.load(), 0);
    QVERIFY(security.cancel(id));
}

void QmlSecurityTests::encryptWaitsForConfirmation()
{
    qml_test::Watchdog watchdog("encryptWaitsForConfirmation");
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    const QString pass = NonAscii();
    QCOMPARE(pass.toUtf8().size(), qsizetype(10));

    // A matching pair asks for the confirmation and calls nothing yet.
    const quint64 first = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QVERIFY(security.answerEncrypt(first, pass, pass));
    QCOMPARE(spies.confirm.count(), 1);
    QCOMPARE(IdAt(spies.confirm, 0), first);
    QCOMPARE(b.fake.encrypt_calls.load(), 0);

    // No: the request finishes Cancelled with no call.
    QVERIFY(security.confirmEncrypt(first, false));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(IdAt(spies.finished, 0), first);
    QCOMPARE(ResultAt(spies.finished, 0), SecurityAdapter::Cancelled);
    QCOMPARE(b.fake.encrypt_calls.load(), 0);

    // While the confirmation is asked, a further answer is refused.
    const quint64 second = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 2));
    QVERIFY(security.answerEncrypt(second, pass, pass));
    QCOMPARE(spies.confirm.count(), 2);
    QVERIFY(!security.answerEncrypt(second, QStringLiteral("b"), QStringLiteral("c")));
    QCOMPARE(spies.failed.count(), 0);

    // Yes: one call, with the passphrase's UTF-8 bytes in a reserved buffer.
    QVERIFY(security.confirmEncrypt(second, true));
    QCOMPARE(b.fake.encrypt_calls.load(), 1);
    QCOMPARE(b.fake.encryptBytes(), Utf8(pass));
    QVERIFY(b.fake.last_encrypt_capacity.load() >= 1024);
}

void QmlSecurityTests::encryptQuitsAfterAck()
{
    qml_test::Watchdog watchdog("encryptQuitsAfterAck");
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);

        const quint64 id = Encrypt(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(spies.finished.count(), 1);
        QCOMPARE(IdAt(spies.finished, 0), id);
        QCOMPARE(ResultAt(spies.finished, 0), SecurityAdapter::Encrypted);
        QVERIFY(MessageAt(spies.finished, 0).contains(QLatin1String("walletbackups")));
        QVERIFY(MessageAt(spies.finished, 0).contains(QLatin1String("close now")));
        QCOMPARE(b.fe.quits, 0);

        // The fake is now crypted and locked, so both would apply; after the
        // encryption they are refused.
        QVERIFY(b.fake.lockState().crypted);
        QVERIFY(b.fake.lockState().locked);
        const quint64 change = security.requestChangePassphrase();
        const quint64 unlock = security.requestStakingUnlock();
        QVERIFY(WaitFinished(spies.finished, change));
        QVERIFY(WaitFinished(spies.finished, unlock));
        QCOMPARE(CountResult(spies.finished, change, SecurityAdapter::NotApplicable), 1);
        QCOMPARE(CountResult(spies.finished, unlock, SecurityAdapter::NotApplicable), 1);
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(spies.requested.count(), 1);

        // Another request's id owes nothing.
        security.acknowledge(change);
        QCOMPARE(b.fe.quits, 0);
        security.acknowledge(id);
        QCOMPARE(b.fe.quits, 1);
        security.acknowledge(id);
        QCOMPARE(b.fe.quits, 1);
    }

    // A finished handler sees the refusal and the acknowledgement already set.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        QObject context;
        quint64 change = 0;
        QObject::connect(&security, &SecurityAdapter::finished, &context,
                         [&](quint64 id, SecurityAdapter::Result result, const QString&) {
                             if (result != SecurityAdapter::Encrypted || change != 0) return;
                             change = security.requestChangePassphrase();
                             security.acknowledge(id);
                         });

        QVERIFY(Encrypt(security, spies) != 0);
        QVERIFY(change != 0);
        QVERIFY(WaitFinished(spies.finished, change));
        QCOMPARE(LastResult(spies.finished, change), SecurityAdapter::NotApplicable);
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(spies.requested.count(), 1);
        QCOMPARE(b.fe.quits, 1);
    }
}

void QmlSecurityTests::encryptQuitsOnTimeout()
{
    qml_test::Watchdog watchdog("encryptQuitsOnTimeout");
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    security.setEncryptQuitTimeout(200ms);
    Spies spies(security);

    const quint64 id = Encrypt(security, spies);
    QVERIFY(id != 0);
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
    QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits == 1; }, WAIT_BOUND));
    security.acknowledge(id);
    QCOMPARE(b.fe.quits, 1);
}

void QmlSecurityTests::detachStopsEncryptTimer()
{
    qml_test::Watchdog watchdog("detachStopsEncryptTimer");
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    security.setEncryptQuitTimeout(200ms);
    Spies spies(security);
    QVERIFY(ConfirmEncryption(security, spies) != 0);
    b.fe.detachModels();
    QVERIFY(PumpPast(400ms));
    QCOMPARE(b.fe.quits, 0);
}

void QmlSecurityTests::encryptFailureAndNotApplicable()
{
    qml_test::Watchdog watchdog("encryptFailureAndNotApplicable");
    LogCapture capture;

    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        security.setEncryptQuitTimeout(200ms);
        Spies spies(security);

        // A false result fails the request before confirmEncrypt returns and
        // starts no quit.
        b.fake.encrypt_result = false;
        const quint64 id = ConfirmEncryption(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(spies.finished.count(), 1);
        QCOMPARE(ResultAt(spies.finished, 0), SecurityAdapter::Failed);
        QVERIFY(MessageAt(spies.finished, 0).contains(QLatin1String("was not encrypted")));
        QVERIFY(PumpPast(400ms));
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(b.fe.quits, 0);
        QCOMPARE(capture.count("Security: encrypt call returned false"), 1);
        QCOMPARE(b.fake.old_backups_calls.load(), 0);

        // An encrypted wallet: no prompt.
        b.fake.setLockState(true, true, false);
        const quint64 crypted = security.requestEncrypt();
        QVERIFY(WaitFinished(spies.finished, crypted));
        QCOMPARE(LastResult(spies.finished, crypted), SecurityAdapter::NotApplicable);
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(spies.requested.count(), 1);
    }

    // A throw: the request finishes before confirmEncrypt returns, says that
    // the wallet may be encrypted, and another encryption is then refused.
    // Under -multiprocess the text names the core.
    struct Leg {
        const char* text; //!< Null for a non-standard exception.
        bool split;
        const char* log;
    };
    const Leg legs[] = {
        {"disk", false, "Security: encrypt call threw: disk; the wallet may be encrypted"},
        {nullptr, false, "Security: encrypt call threw a non-standard exception"},
        {"disk", true, "Security: encrypt call threw: disk; the wallet may be encrypted"},
        {DISCONNECT.c_str(), true, "Security: encrypt call threw: IPC client"},
    };
    for (const Leg& leg : legs) {
        capture.clear();
        Bench b;
        b.attach(leg.split);
        SecurityAdapter& security = b.security();
        Spies spies(security);
        if (leg.text) {
            b.fake.encrypt_throw = leg.text;
        } else {
            b.fake.encrypt_throw_non_std = true;
        }
        const quint64 id = ConfirmEncryption(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(spies.finished.count(), 1);
        QCOMPARE(ResultAt(spies.finished, 0), SecurityAdapter::Unknown);
        QCOMPARE(MessageAt(spies.finished, 0), leg.split
            ? QStringLiteral("Wallet encryption failed with an error. Your wallet may already be encrypted with the passphrase you entered, and it may still be unlocked in the Gridcoin core. Stop and restart the core (gridcoinresearchd) before using the wallet; restarting this window does not restart the core.")
            : QStringLiteral("Wallet encryption failed with an error. Your wallet may already be encrypted with the passphrase you entered; restart Gridcoin before using it."));
        QVERIFY(!security.inFlight());
        QVERIFY(!QGuiApplication::overrideCursor());
        QVERIFY(!b.latch().busy());
        QCOMPARE(capture.count(leg.log), 1);
        const quint64 next = security.requestEncrypt();
        QVERIFY(WaitFinished(spies.finished, next));
        // An error sent before the acknowledgement would be in cleanup() by now.
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(LastResult(spies.finished, next), SecurityAdapter::NotApplicable);
    }
}

void QmlSecurityTests::changePassphrase()
{
    qml_test::Watchdog watchdog("changePassphrase");
    Bench b;
    const QString pass = NonAscii();
    const QString next = NonAscii() + QStringLiteral("2");
    b.fake.setLockState(true, true, false);
    b.fake.setPassphrase(Utf8(pass));
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    const quint64 id = security.requestChangePassphrase();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QCOMPARE(OpAt(spies.requested, 0), SecurityAdapter::ChangePassphrase);

    QVERIFY(security.answerChangePassphrase(id, QString(), QStringLiteral("n"), QStringLiteral("n")));
    QVERIFY(security.answerChangePassphrase(id, QStringLiteral("o"), QString(), QString()));
    QCOMPARE(spies.failed.count(), 2);
    QCOMPARE(FailureAt(spies.failed, 0), SecurityAdapter::Empty);
    QCOMPARE(FailureAt(spies.failed, 1), SecurityAdapter::Empty);
    QVERIFY(security.answerChangePassphrase(id, QStringLiteral("o"), QStringLiteral("n"), QStringLiteral("m")));
    QCOMPARE(spies.failed.count(), 3);
    QCOMPARE(FailureAt(spies.failed, 2), SecurityAdapter::Mismatch);
    QCOMPARE(b.fake.change_calls.load(), 0);

    // A wrong old passphrase keeps the request open for another answer.
    QVERIFY(security.answerChangePassphrase(id, QStringLiteral("wrong"), QStringLiteral("n"), QStringLiteral("n")));
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 4; }, WAIT_BOUND));
    QCOMPARE(FailureAt(spies.failed, 3), SecurityAdapter::WrongPassphrase);
    QVERIFY(security.busy());
    QVERIFY(!security.inFlight());
    QCOMPARE(b.fake.change_calls.load(), 1);

    // A wrong one with a zero byte gets the zero-byte text.
    const QString nul = QStringLiteral("wr") + QChar(u'\0') + QStringLiteral("ong");
    QVERIFY(security.answerChangePassphrase(id, nul, QStringLiteral("n"), QStringLiteral("n")));
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 5; }, WAIT_BOUND));
    QCOMPARE(FailureAt(spies.failed, 4), SecurityAdapter::WrongPassphraseNul);

    // The change neither locks nor unlocks the wallet, and the next request is
    // taken.
    QVERIFY(security.answerChangePassphrase(id, pass, next, next));
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Changed);
    QCOMPARE(b.fake.changeOld(), Utf8(pass));
    QCOMPARE(b.fake.changeNew(), Utf8(next));
    QVERIFY(b.fake.changeOldCapacity() >= 1024);
    QVERIFY(b.fake.changeNewCapacity() >= 1024);
    QCOMPARE(b.fake.passphrase(), Utf8(next));
    b.worker->Drain();
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(b.fake.lockCalls(), 0);
    QCOMPARE(b.fake.unlockCalls(), 0);
    security.acknowledge(id);
    QCOMPARE(b.fe.quits, 0);
    const quint64 again = security.requestChangePassphrase();
    QVERIFY(WaitPrompt(spies.requested, 2));
    QVERIFY(security.cancel(again));

    // Offered for every encrypted wallet, unlocked or not, and for no other.
    b.fake.setLockState(true, false, false);
    const quint64 unlocked = security.requestChangePassphrase();
    QVERIFY(WaitPrompt(spies.requested, 3));
    QCOMPARE(IdAt(spies.requested, 2), unlocked);
    QVERIFY(security.cancel(unlocked));
    b.fake.setLockState(false, false, false);
    const quint64 unencrypted = security.requestChangePassphrase();
    QVERIFY(WaitFinished(spies.finished, unencrypted));
    QCOMPARE(LastResult(spies.finished, unencrypted), SecurityAdapter::NotApplicable);
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(spies.requested.count(), 3);
}

void QmlSecurityTests::unlockForStaking()
{
    qml_test::Watchdog watchdog("unlockForStaking");
    NoQuitOnLastWindow no_quit;
    Bench b;
    const QString pass = NonAscii();
    b.fake.setPassphrase(Utf8(pass));
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    // An empty answer, a wrong one, one with a zero byte, then the right one
    // for staking.
    b.fake.setLockState(true, true, false);
    const quint64 r1 = security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QCOMPARE(OpAt(spies.requested, 0), SecurityAdapter::UnlockStaking);
    QVERIFY(security.answerUnlock(r1, QString(), true));
    QCOMPARE(spies.failed.count(), 1);
    QCOMPARE(FailureAt(spies.failed, 0), SecurityAdapter::Empty);
    QCOMPARE(b.fake.unlockCalls(), 0);
    QVERIFY(security.answerUnlock(r1, QStringLiteral("wrong"), true));
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 2; }, WAIT_BOUND));
    QCOMPARE(FailureAt(spies.failed, 1), SecurityAdapter::WrongPassphrase);
    QVERIFY(security.busy());
    QCOMPARE(b.fake.unlockCalls(), 1);
    QVERIFY(security.answerUnlock(r1, QStringLiteral("wr") + QChar(u'\0') + QStringLiteral("ong"), true));
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 3; }, WAIT_BOUND));
    QCOMPARE(IdAt(spies.failed, 2), r1);
    QCOMPARE(FailureAt(spies.failed, 2), SecurityAdapter::WrongPassphraseNul);
    QVERIFY(security.answerUnlock(r1, pass, true));
    QVERIFY(WaitFinished(spies.finished, r1));
    QCOMPARE(LastResult(spies.finished, r1), SecurityAdapter::Unlocked);
    QCOMPARE(b.fake.unlockCalls(), 3);
    const std::optional<qt_test::ScriptedWallet::Call> staking = LastUnlock(b.fake);
    QVERIFY(staking);
    QCOMPARE(staking->passphrase, Utf8(pass));
    QVERIFY(staking->staking_only);
    QVERIFY(staking->capacity >= 1024);
    QVERIFY(staking->thread != std::this_thread::get_id());

    // An unlocked wallet: no prompt.
    b.fake.setLockState(true, false, false);
    const quint64 r2 = security.requestStakingUnlock();
    QVERIFY(WaitFinished(spies.finished, r2));
    QCOMPARE(LastResult(spies.finished, r2), SecurityAdapter::NotApplicable);
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(spies.requested.count(), 1);

    // Through the window: the flag is the box's, which each prompt ticks
    // again; one unlockWallet each, and never a capability or an elevation.
    Host host(b.fe);
    QVERIFY(host.object);
    for (const bool only : {false, true}) {
        b.fake.setLockState(true, true, false);
        const int calls = b.fake.unlockCalls();
        const quint64 id = security.requestStakingUnlock();
        QQuickWindow* window = WaitWindow(host.object.get());
        QVERIFY(window);
        QObject* box = Child(window, "stakingBox");
        QObject* field = Child(window, "oldField");
        QVERIFY(box && field);
        QVERIFY(box->property("checked").toBool());
        box->setProperty("checked", only);
        field->setProperty("text", pass);
        QVERIFY(Click(Child(window, "okButton")));
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Unlocked);
        b.worker->Drain();
        QCOMPARE(b.fake.unlockCalls(), calls + 1);
        const std::optional<qt_test::ScriptedWallet::Call> call = LastUnlock(b.fake);
        QVERIFY(call);
        QCOMPARE(call->staking_only, only);
        QCOMPARE(call->passphrase, Utf8(pass));
    }
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(b.fake.elevateCalls(), 0);
    QCOMPARE(b.fake.beginCalls(), 0);
}

void QmlSecurityTests::lockCallsLockWalletOnce()
{
    qml_test::Watchdog watchdog("lockCallsLockWalletOnce");
    Bench b;
    b.fake.setLockState(true, false, false);
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    const quint64 id = security.lock();
    QVERIFY(WaitFinished(spies.finished, id));
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(b.fake.lockCalls(), 1);
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Locked);

    // An unencrypted wallet is not locked: the call returns false.
    b.fake.setLockState(false, false, false);
    const quint64 refused = security.lock();
    QVERIFY(WaitFinished(spies.finished, refused));
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(b.fake.lockCalls(), 2);
    QCOMPARE(LastResult(spies.finished, refused), SecurityAdapter::Failed);
}

void QmlSecurityTests::staleIdAndBusy()
{
    qml_test::Watchdog watchdog("staleIdAndBusy");
    Bench b;
    b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    QSignalSpy busy(&security, &SecurityAdapter::busyChanged);
    QSignalSpy cancelling(&security, &SecurityAdapter::cancellingChanged);
    QSignalSpy quit_held(&security, &SecurityAdapter::quitHeldChanged);
    QSignalSpy encrypting(&security, &SecurityAdapter::encryptingChanged);
    const quint64 old_id = security.requestStakingUnlock();
    QCOMPARE(busy.count(), 1);
    QVERIFY(WaitPrompt(spies.requested, 1));
    QVERIFY(security.cancel(old_id));
    QCOMPARE(busy.count(), 2);
    // Of the states only `busy` changed, so only it is signalled.
    QCOMPARE(spies.in_flight.count() + cancelling.count() + quit_held.count() + encrypting.count(), 0);
    const quint64 id1 = security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 2));
    QCOMPARE(IdAt(spies.requested, 1), id1);

    // An answer for the earlier request calls nothing.
    QVERIFY(!security.answerUnlock(old_id, QStringLiteral("old"), true));
    b.worker->Drain();
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fake.unlockCalls(), 0);

    // A second request while one is open is Busy, and the open one keeps the
    // latch.
    const quint64 id2 = security.requestStakingUnlock();
    QVERIFY(WaitFinished(spies.finished, id2));
    QCOMPARE(LastResult(spies.finished, id2), SecurityAdapter::Busy);
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(CountFor(spies.requested, id2), 0);
    QCOMPARE(CountFor(spies.requested, id1), 1);
    QVERIFY(b.latch().busy());

    // The lock takes no latch.
    const quint64 id3 = security.lock();
    QVERIFY(WaitFinished(spies.finished, id3));
    QCOMPARE(LastResult(spies.finished, id3), SecurityAdapter::Locked);
    QVERIFY(b.latch().busy());

    QVERIFY(security.cancel(id1));
    QVERIFY(!b.latch().busy());
    // With no request open, the cancel of a finished id is refused.
    QVERIFY(!security.cancel(id1));
}

void QmlSecurityTests::capsLockInference()
{
    qml_test::Watchdog watchdog("capsLockInference");
    NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    // Before any request no filter is installed.
    QQuickWindow probe;
    QVERIFY(ShowProbe(probe));
    Press(&probe, 'A');
    QCOMPARE(security.capsLockOn(), false);
    QCOMPARE(spies.caps.count(), 0);

    Host host(b.fe);
    QVERIFY(host.object);

    const quint64 id = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QCOMPARE(spies.caps.count(), 0);
    QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
    QVERIFY(window);
    QObject* new_field = Child(window, "newField");
    QVERIFY(new_field);
    QVERIFY(QTest::qWaitForWindowActive(window, WAIT_BOUND_MS));
    QVERIFY(QMetaObject::invokeMethod(new_field, "forceActiveFocus"));

    QSignalSpy caps(&security, &SecurityAdapter::capsLockOnChanged);
    Press(window, Qt::Key_CapsLock);
    QCOMPARE(security.capsLockOn(), true);
    QCOMPARE(caps.count(), 1);
    Press(window, Qt::Key_CapsLock);
    QCOMPARE(security.capsLockOn(), false);
    QCOMPARE(caps.count(), 2);
    Press(window, 'A');
    QCOMPARE(security.capsLockOn(), true);
    Press(window, 'a');
    QCOMPARE(security.capsLockOn(), false);
    Press(window, 'a', Qt::ShiftModifier);
    QCOMPARE(security.capsLockOn(), true);
    Press(window, '1');
    QCOMPARE(security.capsLockOn(), true);
    Press(window, 'A', Qt::ShiftModifier);
    QCOMPARE(security.capsLockOn(), false);
    QCOMPARE(new_field->property("text").toString(), QStringLiteral("Aaa1A"));
    // On again, so the next prompt has something to reset.
    Press(window, Qt::Key_CapsLock);
    QCOMPARE(security.capsLockOn(), true);

    // Each prompt starts with Caps Lock off.
    QVERIFY(security.cancel(id));
    const quint64 again = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 2));
    QCOMPARE(security.capsLockOn(), false);
    window = WaitWindow(host.object.get());
    QVERIFY(window);

    // Once the prompt has finished no key is watched.
    QVERIFY(security.cancel(again));
    QVERIFY(qml_test::PumpUntil([&] { return !window || !window->isVisible(); }, WAIT_BOUND));
    const int count = caps.count();
    Press(&probe, 'A');
    QCOMPARE(security.capsLockOn(), false);
    QCOMPARE(caps.count(), count);
}

void QmlSecurityTests::promptLatchShared()
{
    qml_test::Watchdog watchdog("promptLatchShared");
    const auto granted = [](quint64) {};
    const auto refused = [](quint64, WalletOpGate::Result) {};
    {
        Bench b;
        b.encrypted();
        b.attach();
        WalletOpGate& gate = b.fe.provider().walletOps();
        gate.attach(b.wallet_ptr, b.fe.callRunner());
        SecurityAdapter& security = b.security();
        Spies spies(security);
        QSignalSpy gate_requested(&gate, &WalletOpGate::unlockRequested);

        // A gate request holds the latch: Security asks nothing and is not busy.
        const quint64 gate_id = gate.begin(CapabilityKind::Send, granted, refused);
        QVERIFY(gate_id != 0);
        QVERIFY(qml_test::PumpUntil([&] { return gate_requested.count() == 1; }, WAIT_BOUND));
        const quint64 refused_id = security.requestStakingUnlock();
        QVERIFY(WaitFinished(spies.finished, refused_id));
        QCOMPARE(LastResult(spies.finished, refused_id), SecurityAdapter::Busy);
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(spies.requested.count(), 0);
        QVERIFY(!security.busy());
        QVERIFY(gate.cancelUnlock(gate_id));

        // A Security prompt holds it against the gate until it finishes.
        const quint64 id = security.requestStakingUnlock();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QCOMPARE(gate.begin(CapabilityKind::Send, granted, refused), quint64{0});
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(gate_requested.count(), 1);
        QVERIFY(security.cancel(id));
        const quint64 next = gate.begin(CapabilityKind::Send, granted, refused);
        QVERIFY(next != 0);
        QVERIFY(qml_test::PumpUntil([&] { return gate_requested.count() == 2; }, WAIT_BOUND));
        QVERIFY(gate.cancelUnlock(next));
    }

    // With the host loaded, the refusal shows one Busy notice.
    {
        NoQuitOnLastWindow no_quit;
        Bench b;
        b.encrypted();
        b.attach();
        WalletOpGate& gate = b.fe.provider().walletOps();
        gate.attach(b.wallet_ptr, b.fe.callRunner());
        Host host(b.fe);
        QVERIFY(host.object);
        QSignalSpy gate_requested(&gate, &WalletOpGate::unlockRequested);
        const quint64 gate_id = gate.begin(CapabilityKind::Send, granted, refused);
        QVERIFY(gate_id != 0);
        QVERIFY(qml_test::PumpUntil([&] { return gate_requested.count() == 1; }, WAIT_BOUND));

        b.security().requestStakingUnlock();
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QCOMPARE(NoticeText(notice), BusyText());
        QVERIFY(gate.cancelUnlock(gate_id));
    }
}

void QmlSecurityTests::noPassphraseProperty()
{
    const QMetaObject& meta = SecurityAdapter::staticMetaObject;
    for (int i = meta.propertyOffset(); i < meta.propertyCount(); ++i) {
        const QMetaProperty property = meta.property(i);
        const int type = property.metaType().id();
        // The one list is of the old backups' paths.
        const bool list = type == QMetaType::QStringList && QByteArray(property.name()) == "oldBackups";
        QVERIFY2(property.isEnumType() || type == QMetaType::Bool || type == QMetaType::Int || list, property.name());
    }
    for (int i = 0; i < meta.propertyCount(); ++i) {
        const QString name = QString::fromLatin1(meta.property(i).name());
        QVERIFY2(!name.contains(QLatin1String("pass"), Qt::CaseInsensitive), qPrintable(name));
    }
}

void QmlSecurityTests::passphraseWindowClearsFields()
{
    qml_test::Watchdog watchdog("passphraseWindowClearsFields");
    NoQuitOnLastWindow no_quit;

    // (i) and (ii): a close cancels; submit sends and clears; Yes encrypts
    // before it returns.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);

        const quint64 first = security.requestEncrypt();
        QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
        QVERIFY(window);
        QVERIFY(window->close());
        QCOMPARE(CountResult(spies.finished, first, SecurityAdapter::Cancelled), 1);
        QVERIFY(!security.busy());

        const quint64 id = security.requestEncrypt();
        QVERIFY(WaitPrompt(spies.requested, 2));
        window = WaitWindow(host.object.get());
        QVERIFY(window);
        QObject* new_field = Child(window, "newField");
        QObject* repeat_field = Child(window, "repeatField");
        QObject* failure = Child(window, "failureText");
        QObject* confirm_page = Child(window, "confirmPage");
        QObject* yes = Child(window, "confirmYesButton");
        QVERIFY(new_field && repeat_field && failure && confirm_page && yes);
        new_field->setProperty("text", QStringLiteral("x"));
        repeat_field->setProperty("text", QStringLiteral("y"));
        QVERIFY(QMetaObject::invokeMethod(window, "submit"));
        QCOMPARE(Text(new_field), QString());
        QCOMPARE(Text(repeat_field), QString());
        QVERIFY(!Text(failure).isEmpty());
        new_field->setProperty("text", QStringLiteral("x"));
        repeat_field->setProperty("text", QStringLiteral("x"));
        QVERIFY(QMetaObject::invokeMethod(window, "submit"));
        QCOMPARE(Text(new_field), QString());
        QCOMPARE(Text(repeat_field), QString());
        QVERIFY(Visible(confirm_page));

        QVERIFY(Click(yes));
        QCOMPARE(b.fake.encrypt_calls.load(), 1);
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Encrypted), 1);
        QVERIFY(!window || !window->isVisible());
        QCOMPARE(spies.in_flight.count(), 0);
    }

    // (iii) A change in flight: the user's close cancels it, and the window
    // stays until the call has returned.
    {
        Bench b;
        b.encrypted();
        b.fake.hold_change = true;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);

        const quint64 id = security.requestChangePassphrase();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
        QVERIFY(window);
        QObject* old_field = Child(window, "oldField");
        QObject* new_field = Child(window, "newField");
        QObject* repeat_field = Child(window, "repeatField");
        QObject* ok = Child(window, "okButton");
        QVERIFY(old_field && new_field && repeat_field && ok);
        old_field->setProperty("text", QStringLiteral("old"));
        new_field->setProperty("text", QStringLiteral("n"));
        repeat_field->setProperty("text", QStringLiteral("n"));
        QVERIFY(QMetaObject::invokeMethod(window, "submit"));
        QCOMPARE(Text(old_field), QString());
        QVERIFY(security.inFlight());
        QVERIFY(!Enabled(ok));
        // The call must be in the wallet first: one cancelled before it starts
        // is never made.
        QVERIFY(qml_test::PumpUntil([&] { return b.fake.call_entered.load(); }, WAIT_BOUND));
        QVERIFY(!window->close());
        QVERIFY(window->isVisible());
        QVERIFY(security.cancelling());
        QCOMPARE(spies.finished.count(), 0);

        b.fake.releaseAll();
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(spies.finished.count(), 1);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Changed);
        QVERIFY(!window || !window->isVisible());
    }

    // (iv) After a lost connection the unlock never delivers: the user's close
    // is refused, a close once a quit was requested is accepted, and the detach
    // logs no call, since none runs.
    {
        LogCapture capture;
        Bench b;
        b.encrypted();
        b.fake.setThrow(Method::UnlockWallet, qt_test::ScriptedWallet::ThrowKind::Runtime, DISCONNECT);
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);

        const quint64 id = security.requestStakingUnlock();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
        QVERIFY(window);
        QObject* old_field = Child(window, "oldField");
        QVERIFY(old_field);
        old_field->setProperty("text", QStringLiteral("old"));
        QVERIFY(QMetaObject::invokeMethod(window, "submit"));
        QVERIFY(qml_test::PumpUntil([&] { return b.disconnects.load() == 1; }, WAIT_BOUND));
        QVERIFY(security.inFlight());
        QVERIFY(!security.cancel(id));
        QVERIFY(window && window->isVisible());
        QVERIFY(!window->close());

        b.shell().setQuitRequested();
        QVERIFY(window->close());
        QVERIFY(!window || !window->isVisible());

        b.fe.detachModels();
        QCOMPARE(capture.count("left running at shutdown"), 0);
        QVERIFY(!b.latch().busy());
    }
}

void QmlSecurityTests::noticeAcksOnClose()
{
    qml_test::Watchdog watchdog("noticeAcksOnClose");
    NoQuitOnLastWindow no_quit;

    // (a) Closing the encryption's notice without OK acknowledges it.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);

        const quint64 id = Encrypt(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QVERIFY(notice->close());
        QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits == 1; }, WAIT_BOUND));
    }

    // (b) A Busy notice beside the encryption's: each is its own window, a
    // second Busy opens no other, and only the encryption's one quits.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);

        QVERIFY(Encrypt(security, spies) != 0);
        QVERIFY(WaitNotice());
        QVERIFY(b.latch().tryAcquire(Owner::WalletOps));
        qml_test::ScopeExit release([&b] { b.latch().release(Owner::WalletOps); });
        const quint64 busy = security.requestStakingUnlock();
        QVERIFY(WaitFinished(spies.finished, busy));
        QCOMPARE(LastResult(spies.finished, busy), SecurityAdapter::Busy);
        QVERIFY(qml_test::PumpUntil([] { return Notices().size() == 2; }, WAIT_BOUND));
        QWindow* encryption = NoticeWith(QStringLiteral("close now"));
        QWindow* busy_notice = NoticeWith(BusyText());
        QVERIFY(encryption && busy_notice);

        const quint64 again = security.requestStakingUnlock();
        QVERIFY(WaitFinished(spies.finished, again));
        qml_test::PumpFor(100ms);
        QCOMPARE(Notices().size(), std::size_t{2});

        QVERIFY(Dismiss(busy_notice));
        qml_test::PumpFor(200ms);
        QCOMPARE(b.fe.quits, 0);
        QVERIFY(Dismiss(encryption));
        QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits > 0; }, WAIT_BOUND));
        qml_test::PumpFor(200ms);
        QCOMPARE(b.fe.quits, 1);
    }
}

void QmlSecurityTests::lockButtonFollowsState()
{
    qml_test::Watchdog watchdog("lockButtonFollowsState");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    qml_test::SecurityFakeWallet& fake = FakeOf(harness);
    fake.setPassphrase("p");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    qt_test::FakeLatch read_latch;
    fake.m_read_latch = &read_latch;
    qml_test::ScopeExit open_latch([&] {
        read_latch.open = true;
        fake.m_read_latch = nullptr;
    });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SecurityAdapter& security = fe.provider().security();
    QSignalSpy requested(&security, &SecurityAdapter::passphraseRequested);

    QQuickWindow* main = MainWindow(fe);
    QVERIFY(main);
    QObject* lock_button = main->findChild<QObject*>(QStringLiteral("lockButton"));
    QVERIFY(lock_button);
    // The icons below are the light theme's, whichever theme is the default.
    QString error;
    EvaluateIn(lock_button, QStringLiteral("MMPTheme.theme = MMPTheme.lightTheme"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));

    // The offscreen platform makes the window one pixel wide, where nothing can
    // be clicked.
    main->resize(main->minimumSize());
    QVERIFY(qml_test::PumpUntil([&] { return main->contentItem()->width() == main->minimumWidth(); }, WAIT_BOUND));
    QCOMPARE(lock_button->property("focusPolicy").toInt(), static_cast<int>(Qt::TabFocus));

    // (1) While the state read is held: disabled, and it reads "Lock Wallet".
    QVERIFY(!Enabled(lock_button));
    QCOMPARE(lock_button->property("labelText").toString(), QStringLiteral("Lock Wallet"));
    QCOMPARE(lock_button->property("imagePath").toUrl(), QUrl(QStringLiteral("qrc:/icons/tabmenu/ic_menu_lock_white.svg")));

    // (2) Locked: a click asks for the staking unlock, once also for a second
    // click before the prompt has opened; the theme is not touched.
    fake.setLockState(true, true, false);
    read_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] {
        return Enabled(lock_button) &&
               lock_button->property("labelText").toString() == QLatin1String("Unlock Wallet");
    }, WAIT_BOUND));
    const QVariant theme = EvaluateIn(lock_button, QStringLiteral("MMPTheme.theme"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    auto* const button = qobject_cast<QQuickItem*>(lock_button);
    QVERIFY(button);
    QVERIFY(WaitSerialLane(fe));
    read_latch.open = false;
    const auto click = [&] {
        QTest::mouseClick(main, Qt::LeftButton, Qt::NoModifier, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
    };
    click();
    click();
    QVERIFY(security.busy());
    read_latch.open = true;
    QPointer<QQuickWindow> window(WaitWindow(fe.rootObject()));
    QVERIFY(window);
    QObject* staking_box = Child(window, "stakingBox");
    QVERIFY(staking_box);
    QCOMPARE(window->property("op").toInt(), static_cast<int>(SecurityAdapter::UnlockStaking));
    QVERIFY(staking_box->property("checked").toBool());
    QCOMPARE(EvaluateIn(lock_button, QStringLiteral("MMPTheme.theme"), error), theme);
    QVERIFY(WaitSerialLane(fe));
    QCOMPARE(requested.count(), 1);
    QVERIFY(Notices().empty());

    // (3) Alt+7 on a locked wallet asks for the staking unlock.
    QVERIFY(WaitPrompt(requested, 1));
    QVERIFY(security.cancel(IdAt(requested, 0)));
    QVERIFY(qml_test::PumpUntil([&] { return !window || !window->isVisible(); }, WAIT_BOUND));
    main->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(main, WAIT_BOUND_MS));
    Press(main, Qt::Key_7, Qt::AltModifier);
    window = WaitWindow(fe.rootObject());
    QVERIFY(window);
    QCOMPARE(window->property("op").toInt(), static_cast<int>(SecurityAdapter::UnlockStaking));
    QVERIFY(WaitPrompt(requested, 2));
    QVERIFY(security.cancel(IdAt(requested, 1)));
    QVERIFY(qml_test::PumpUntil([&] { return !window || !window->isVisible(); }, WAIT_BOUND));

    // (4) Alt+7 on an unlocked wallet locks it.
    fake.setLockState(true, false, false);
    emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unlocked);
    QVERIFY(qml_test::PumpUntil([&] { return lock_button->property("labelText").toString() == QLatin1String("Lock Wallet"); }, WAIT_BOUND));
    main->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(main, WAIT_BOUND_MS));
    Press(main, Qt::Key_7, Qt::AltModifier);
    QVERIFY(qml_test::PumpUntil([&] { return fake.lockCalls() == 1; }, WAIT_BOUND));

    // (5) A click locks an unlocked wallet also while a request is open.
    fake.setLockState(true, false, false);
    emit harness.wallet_model.encryptionStatusChanged(WalletModel::Unlocked);
    QVERIFY(WaitSerialLane(fe));
    QCOMPARE(lock_button->property("labelText").toString(), QStringLiteral("Lock Wallet"));
    read_latch.open = false;
    security.requestChangePassphrase();
    QVERIFY(security.busy());
    click();
    read_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return fake.lockCalls() == 2; }, WAIT_BOUND));
    QVERIFY(WaitPrompt(requested, 3));
    QVERIFY(security.cancel(IdAt(requested, 2)));
    window = PassphraseWindow(fe.rootObject());
    QVERIFY(qml_test::PumpUntil([&] { return !window || !window->isVisible(); }, WAIT_BOUND));
    QVERIFY(Notices().empty());

    // (6) The icon and the label in each state, in both themes.
    struct State {
        WalletModel::EncryptionStatus status;
        const char* stem;
        const char* label;
    };
    const State states[] = {
        {WalletModel::Locked, "unlock", "Unlock Wallet"},
        {WalletModel::Unencrypted, "lock", "Encrypt Wallet"},
        {WalletModel::Unlocked, "lock", "Lock Wallet"},
        {WalletModel::UnlockedForStakingOnly, "lock", "Lock Wallet"},
    };
    qml_test::ScopeExit light_again([&] { EvaluateIn(lock_button, QStringLiteral("MMPTheme.theme = MMPTheme.lightTheme"), error); });
    for (const State& state : states) {
        emit harness.wallet_model.encryptionStatusChanged(state.status);
        const struct {
            const char* set;
            const char* shade;
        } themes[] = {{"MMPTheme.theme = MMPTheme.lightTheme", "white"}, {"MMPTheme.theme = MMPTheme.darkTheme", "blue"}};
        for (const auto& t : themes) {
            EvaluateIn(lock_button, QString::fromLatin1(t.set), error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            const QString expected = QStringLiteral(":/icons/tabmenu/ic_menu_%1_%2.svg").arg(QLatin1String(state.stem), QLatin1String(t.shade));
            const auto icon = [&] {
                QString path = lock_button->property("imagePath").toUrl().toString();
                if (path.startsWith(QLatin1String("qrc:"))) path = path.mid(3);
                return path;
            };
            QVERIFY2(qml_test::PumpUntil([&] { return icon() == expected; }, WAIT_BOUND), qPrintable(icon() + QStringLiteral(" != ") + expected));
            QVERIFY2(QFile::exists(expected), qPrintable(expected));
            QCOMPARE(lock_button->property("labelText").toString(), QString::fromLatin1(state.label));
        }
    }
}

//! Whatever is open when `show` brings the main window back stays above it, and
//! of several windows the one that blocks the others is active.
static void WindowsStayAbove(const std::function<void(QmlFrontEnd&)>& show)
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    FakeOf(harness).setLockState(false, false, false);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SecurityAdapter& security = fe.provider().security();
    Spies spies(security);
    QPointer<QQuickWindow> main = MainWindow(fe);
    QVERIFY(main);
    const auto below = [&](QWindow* top) { return ComesBackBelow(main, top, [&] { show(fe); }); };

    // (1) The passphrase window.
    const quint64 id = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 1));
    const QPointer<QQuickWindow> prompt(WaitWindow(fe.rootObject()));
    QVERIFY(prompt);
    QVERIFY2(below(prompt), "the main window covers the passphrase window");
    main->showMinimized();
    QVERIFY(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Minimized; }, WAIT_BOUND));
    show(fe);
    QVERIFY2(qml_test::PumpUntil([&] { return main->visibility() == QWindow::Windowed && QGuiApplication::focusWindow() == prompt.data(); }, WAIT_BOUND),
             "the main window was not restored below the passphrase window");
    qml_test::PumpFor(200ms);
    QVERIFY2(main->visibility() == QWindow::Windowed, "the minimized main window was not restored");
    QVERIFY2(QGuiApplication::focusWindow() == prompt.data(), "the restored main window covers the passphrase window");

    // (2) A notice that is not modal opens below it and stays there.
    const quint64 busy = security.requestEncrypt();
    QVERIFY(WaitFinished(spies.finished, busy));
    const QPointer<QWindow> notice(WaitNotice());
    QVERIFY(notice);
    const auto prompt_active = [&] { return QGuiApplication::focusWindow() == prompt.data(); };
    QVERIFY2(qml_test::PumpUntil(prompt_active, WAIT_BOUND), "the passphrase window was not active again after the Busy notice opened");
    qml_test::PumpFor(200ms);
    QVERIFY2(QGuiApplication::focusWindow() == prompt.data(), "the Busy notice covers the passphrase window that blocks it");
    QVERIFY2(below(prompt), "the passphrase window is not above the Busy notice");
    // A second Busy does not activate the open notice.
    quint64 again = 0;
    QVERIFY2(ActivationStays([&] {
        again = security.requestEncrypt();
        WaitFinished(spies.finished, again);
    }), "the raised Busy notice was activated under the passphrase window");
    QVERIFY(WaitFinished(spies.finished, again));

    // (3) A core message that is not modal opens below the passphrase window,
    // which blocks it, and stays there.
    fe.provider().shell().notifyCoreMessage(QStringLiteral("c1"), QStringLiteral("m1"), false);
    QVERIFY(qml_test::PumpUntil([] { return CoreMessage() != nullptr; }, WAIT_BOUND));
    QVERIFY2(qml_test::PumpUntil(prompt_active, WAIT_BOUND), "the passphrase window was not active again after a core message opened");
    qml_test::PumpFor(200ms);
    QVERIFY2(QGuiApplication::focusWindow() == prompt.data(), "a core message covers the passphrase window that blocks it");
    CoreMessage()->showMinimized();
    QVERIFY(qml_test::PumpUntil([] { return CoreMessage()->visibility() == QWindow::Minimized; }, WAIT_BOUND));
    QVERIFY2(below(prompt), "the passphrase window is not above the core message");
    QVERIFY2(qml_test::PumpUntil([] { return CoreMessage() && CoreMessage()->visibility() == QWindow::Windowed; }, WAIT_BOUND),
             "the minimized core message was not restored");
    // With all four windows on screen, none of the three below the passphrase
    // window is activated on the way: X11 can carry out the activation of a
    // window that is being shown after the last raise.
    QVERIFY2(ActivationStays([&] { show(fe); }), "a window below the passphrase window was activated");
    QVERIFY(CoreMessage()->close());
    QVERIFY(qml_test::PumpUntil([] { return CoreMessage() == nullptr; }, WAIT_BOUND));

    // (4) A modal one that came later blocks the passphrase window.
    fe.provider().shell().notifyCoreMessage(QStringLiteral("c2"), QStringLiteral("m2"), true);
    QVERIFY(qml_test::PumpUntil([] { return CoreMessage() != nullptr; }, WAIT_BOUND));
    const QPointer<QWindow> message(CoreMessage());
    QVERIFY2(qml_test::PumpUntil([&] { return message && QGuiApplication::focusWindow() == message.data(); }, WAIT_BOUND),
             "the modal core message was not activated");
    qml_test::PumpFor(200ms);
    QVERIFY2(message && QGuiApplication::focusWindow() == message.data(), "the modal core message did not open on top");
    QVERIFY2(below(message), "the core message that blocks the passphrase window is not above it");
    // Minimized, it still blocks every other window, so it is restored.
    message->showMinimized();
    QVERIFY(qml_test::PumpUntil([&] { return message && message->visibility() == QWindow::Minimized; }, WAIT_BOUND));
    QVERIFY(QMetaObject::invokeMethod(&fe.provider().shell(), "raiseModalWindow"));
    QVERIFY2(qml_test::PumpUntil([&] { return message && message->visibility() == QWindow::Windowed; }, WAIT_BOUND),
             "the minimized modal core message was not restored");
    // One that was maximized before comes back maximized.
    message->setWindowStates(Qt::WindowMaximized | Qt::WindowMinimized);
    QVERIFY(qml_test::PumpUntil([&] { return message && message->visibility() == QWindow::Minimized; }, WAIT_BOUND));
    QVERIFY(QMetaObject::invokeMethod(&fe.provider().shell(), "raiseModalWindow"));
    QVERIFY2(qml_test::PumpUntil([&] { return message && message->visibility() == QWindow::Maximized; }, WAIT_BOUND),
             "the maximized modal core message was not restored maximized");
    QVERIFY(message->close());
    QVERIFY(qml_test::PumpUntil([&] { return !message || !message->isVisible(); }, WAIT_BOUND));
    QVERIFY2(qml_test::PumpUntil([&] { return QGuiApplication::focusWindow() == prompt.data(); }, WAIT_BOUND),
             "the passphrase window did not come back when the message that blocked it was closed");

    // (5) The notice alone.
    QVERIFY(security.cancel(id));
    QVERIFY(qml_test::PumpUntil([&] { return !prompt || !prompt->isVisible(); }, WAIT_BOUND));
    QVERIFY2(below(notice), "the main window covers the Busy notice");
    QVERIFY(Dismiss(notice));

    // (6) The encryption's notice.
    QVERIFY(Encrypt(security, spies) != 0);
    QWindow* const encrypted = WaitNotice();
    QVERIFY(encrypted);
    QVERIFY2(below(encrypted), "the main window covers the encryption's notice");
    QCOMPARE(fe.quits, 0);
}

void QmlSecurityTests::trayClickKeepsWindowsAbove()
{
    qml_test::Watchdog watchdog("trayClickKeepsWindowsAbove");
    WindowsStayAbove([](QmlFrontEnd& fe) {
        QString error;
        EvaluateIn(fe.rootObject(), QStringLiteral("trayIcon.activated(SystemTrayIcon.Trigger)"), error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    });
}

void QmlSecurityTests::uriKeepsWindowsAbove()
{
    qml_test::Watchdog watchdog("uriKeepsWindowsAbove");
    WindowsStayAbove([](QmlFrontEnd& fe) { emit fe.provider().sendAdapter().uriAccepted(); });
}

void QmlSecurityTests::uriAfterAQuitIsIgnored()
{
    qml_test::Watchdog watchdog("uriAfterAQuitIsIgnored");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    const QPointer<QQuickWindow> main = MainWindow(fe);
    QVERIFY(main);

    // Before the quit a URI brings the hidden window back.
    main->hide();
    emit fe.provider().sendAdapter().uriAccepted();
    QVERIFY(qml_test::PumpUntil([&] { return main->isVisible(); }, WAIT_BOUND));

    main->hide();
    fe.provider().shell().setQuitRequested();
    emit fe.provider().sendAdapter().uriAccepted();
    qml_test::PumpFor(200ms);
    QVERIFY2(!main->isVisible(), "a URI brought the main window back after a quit was requested");
}

void QmlSecurityTests::inFlightIgnoresRepeatAnswer()
{
    qml_test::Watchdog watchdog("inFlightIgnoresRepeatAnswer");
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
    QVERIFY(id != 0);
    QVERIFY(!security.answerChangePassphrase(id, QStringLiteral("old"), QStringLiteral("new"), QStringLiteral("new")));

    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    b.worker->Drain();
    qml_test::PumpFor(200ms);
    QCOMPARE(b.fake.change_calls.load(), 1);
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Changed);
    QCOMPARE(spies.failed.count(), 0);
}

void QmlSecurityTests::answerBeforePromptRefused()
{
    qml_test::Watchdog watchdog("answerBeforePromptRefused");

    // (1) While the state read is held, an answer is refused.
    {
        Bench b;
        b.fake.setLockState(true, false, false);
        qt_test::FakeLatch read_latch;
        b.fake.m_read_latch = &read_latch;
        qml_test::ScopeExit open_latch([&] {
            read_latch.open = true;
            b.fake.m_read_latch = nullptr;
        });
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);

        const quint64 id = security.requestStakingUnlock();
        QVERIFY(!security.answerUnlock(id, QStringLiteral("p"), true));
        read_latch.open = true;
        QVERIFY(WaitFinished(spies.finished, id));
        b.worker->Drain();
        qml_test::PumpFor(200ms);
        QCOMPARE(spies.finished.count(), 1);
        QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::NotApplicable), 1);
        QCOMPARE(b.fake.unlockCalls(), 0);
    }

    // (2) Neither the encryption's answer nor its confirmation runs before the
    // prompt; the latch passes to the next request.
    {
        Bench b;
        b.fake.setLockState(true, true, false);
        qt_test::FakeLatch read_latch;
        b.fake.m_read_latch = &read_latch;
        qml_test::ScopeExit open_latch([&] {
            read_latch.open = true;
            b.fake.m_read_latch = nullptr;
        });
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        QObject context;
        quint64 id = 0;
        quint64 next = 0;
        QObject::connect(&security, &SecurityAdapter::finished, &context,
                         [&](quint64 finished_id, SecurityAdapter::Result, const QString&) {
                             if (finished_id == id && next == 0) next = security.requestStakingUnlock();
                         });

        id = security.requestEncrypt();
        QVERIFY(!security.answerEncrypt(id, QStringLiteral("p"), QStringLiteral("p")));
        QVERIFY(!security.confirmEncrypt(id, true));
        read_latch.open = true;
        QVERIFY(WaitFinished(spies.finished, id));
        QVERIFY(next != 0);
        QVERIFY(WaitPrompt(spies.requested, 1));
        QCOMPARE(CountFor(spies.finished, id), 1);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::NotApplicable);
        QCOMPARE(IdAt(spies.requested, 0), next);
        QCOMPARE(OpAt(spies.requested, 0), SecurityAdapter::UnlockStaking);
        QCOMPARE(b.fake.encrypt_calls.load(), 0);
        QVERIFY(b.latch().busy());
        QVERIFY(security.cancel(next));
    }

    // (3) An answer for another operation is refused.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = security.requestEncrypt();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QCOMPARE(OpAt(spies.requested, 0), SecurityAdapter::Encrypt);
        QVERIFY(!security.answerUnlock(id, QStringLiteral("p"), true));
        QVERIFY(!security.answerChangePassphrase(id, QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("b")));
        // Nor is a confirmation taken before the passphrase was given.
        QVERIFY(!security.confirmEncrypt(id, true));
        b.worker->Drain();
        qml_test::PumpFor(100ms);
        QCOMPARE(b.fake.encrypt_calls.load(), 0);
        QCOMPARE(b.fake.unlockCalls(), 0);
        QCOMPARE(b.fake.change_calls.load(), 0);
        QVERIFY(security.cancel(id));
    }
}

void QmlSecurityTests::noWorkerRefusesTheAnswer()
{
    qml_test::Watchdog watchdog("noWorkerRefusesTheAnswer");
    LogCapture capture;
    Bench b(/*with_worker=*/false);
    b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    // As an answer the wallet refused: another one is awaited.
    const quint64 id = security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QVERIFY(security.answerUnlock(id, QStringLiteral("old"), true));
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 1; }, WAIT_BOUND));
    QCOMPARE(FailureAt(spies.failed, 0), SecurityAdapter::WrongPassphrase);
    QVERIFY(!security.inFlight());
    QVERIFY(security.busy());
    QCOMPARE(b.fake.unlockCalls(), 0);
    QCOMPARE(capture.count("Security: no thread is running to make the unlock call"), 1);
    QVERIFY(security.cancel(id));
}

void QmlSecurityTests::unattachedInvokablesAreSafe()
{
    qml_test::Watchdog watchdog("unattachedInvokablesAreSafe");

    // The requests, the answers and the holds on an unattached Security, with
    // `ack` passed to acknowledge: each request finishes NotReady, each answer
    // is refused, and no quit is held or made.
    const auto unattached_calls = [&](Bench& b, Spies& spies, quint64 ack) {
        SecurityAdapter& security = b.security();
        const int finished_before = spies.finished.count();
        const std::vector<quint64> ids{security.requestEncrypt(), security.requestChangePassphrase(),
                                       security.requestStakingUnlock(), security.lock()};
        for (std::size_t i = 0; i < ids.size(); ++i) {
            QVERIFY(ids[i] != 0);
            for (std::size_t j = 0; j < i; ++j) QVERIFY(ids[i] != ids[j]);
        }
        QVERIFY(!security.answerEncrypt(1, QStringLiteral("p"), QStringLiteral("p")));
        QVERIFY(!security.confirmEncrypt(1, true));
        QVERIFY(!security.answerChangePassphrase(1, QStringLiteral("o"), QStringLiteral("n"), QStringLiteral("n")));
        QVERIFY(!security.answerUnlock(1, QStringLiteral("p"), true));
        QVERIFY(!security.cancel(1));
        security.acknowledge(ack);
        QVERIFY(!security.holdCoreStop());
        QVERIFY(!security.holdUserQuit());
        QCOMPARE(b.fe.quits, 0);
        const int finished_after = finished_before + int(ids.size());
        QVERIFY(qml_test::PumpUntil([&] { return spies.finished.count() >= finished_after; }, WAIT_BOUND));
        // No request finishes twice, and a call an answer makes late would be
        // counted by now. That a detach stops the encryption's timer is
        // detachStopsEncryptTimer's.
        b.worker->Drain();
        qml_test::PumpFor(400ms);
        QCOMPARE(spies.finished.count(), finished_after);
        QCOMPARE(spies.failed.count(), 0);
        for (quint64 id : ids) QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::NotReady), 1);
        QCOMPARE(b.fe.quits, 0);
        QVERIFY(!b.latch().busy());
    };

    // (1) Before attach.
    {
        Bench b;
        Spies spies(b.security());
        QVERIFY(!b.security().busy());
        unattached_calls(b, spies, 1);
        if (QTest::currentTestFailed()) return;
        QCOMPARE(spies.requested.count(), 0);
        b.fe.detachModels();
        QVERIFY(!b.security().busy());
    }

    // (2) After detach, with an encryption's acknowledgement still owed.
    {
        Bench b;
        b.attach(/*split=*/true);
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = Encrypt(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
        b.fe.detachModels();
        unattached_calls(b, spies, id);
        if (QTest::currentTestFailed()) return;
        QCOMPARE(spies.requested.count(), 1);
        QCOMPARE(b.fake.lockCalls(), 0);
        QCOMPARE(b.fake.unlockCalls(), 0);
        QCOMPARE(b.fake.change_calls.load(), 0);
    }

    // (3) A runner closed while attached refuses every later post.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        b.fe.callRunner().close();
        const quint64 encrypt = security.requestEncrypt();
        QVERIFY(WaitFinished(spies.finished, encrypt));
        QCOMPARE(LastResult(spies.finished, encrypt), SecurityAdapter::NotReady);
        QVERIFY(!b.latch().busy());
        const quint64 lock = security.lock();
        QVERIFY(WaitFinished(spies.finished, lock));
        QCOMPARE(LastResult(spies.finished, lock), SecurityAdapter::NotReady);
        QCOMPARE(b.fake.lockCalls(), 0);
    }

    // (4) The unlock's answer on a closed runner.
    {
        Bench b;
        b.encrypted();
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = security.requestStakingUnlock();
        QVERIFY(WaitPrompt(spies.requested, 1));
        b.fe.callRunner().close();
        QVERIFY(!security.answerUnlock(id, QStringLiteral("old"), true));
        QVERIFY(WaitFinished(spies.finished, id));
        b.worker->Drain();
        qml_test::PumpFor(100ms);
        QCOMPARE(CountFor(spies.finished, id), 1);
        QCOMPARE(spies.failed.count(), 0);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::NotReady);
        QVERIFY(!security.inFlight());
        QVERIFY(!b.latch().busy());
        QCOMPARE(b.fake.unlockCalls(), 0);
    }

    // (5) The encryption's confirmation on a closed runner.
    {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = security.requestEncrypt();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QVERIFY(security.answerEncrypt(id, QStringLiteral("p"), QStringLiteral("p")));
        b.fe.callRunner().close();
        QVERIFY(!security.confirmEncrypt(id, true));
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::NotReady);
        QCOMPARE(b.fake.encrypt_calls.load(), 0);
    }

    // (6) The change's answer on a closed runner.
    {
        Bench b;
        b.encrypted();
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = security.requestChangePassphrase();
        QVERIFY(WaitPrompt(spies.requested, 1));
        b.fe.callRunner().close();
        QVERIFY(!security.answerChangePassphrase(id, QStringLiteral("old"), QStringLiteral("n"), QStringLiteral("n")));
        QVERIFY(WaitFinished(spies.finished, id));
        b.worker->Drain();
        qml_test::PumpFor(100ms);
        QCOMPARE(CountFor(spies.finished, id), 1);
        QCOMPARE(spies.failed.count(), 0);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::NotReady);
        QVERIFY(!b.latch().busy());
        QCOMPARE(b.fake.change_calls.load(), 0);
    }

    // (7) A runner closed while the encryption runs: the list of old backups
    // is not read, and the request finishes without it.
    {
        LogCapture capture;
        Bench b;
        b.fake.old_backups.push_back("/b/wallet.dat");
        b.fake.during_encrypt = [&b] { b.fe.callRunner().close(); };
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = ConfirmEncryption(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(spies.finished.count(), 1);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
        QVERIFY(!security.encrypting());
        QVERIFY(security.oldBackups().isEmpty());
        QCOMPARE(b.fake.old_backups_calls.load(), 0);
        QCOMPARE(capture.count("Security: the backups made before the encryption were not read"), 1);
        security.acknowledge(id);
        QCOMPARE(b.fe.quits, 1);
    }

    // (8) A runner closed before the notice of an encryption that threw: the
    // error cannot reach the policy, so closing the notice quits.
    {
        Bench b;
        b.fake.encrypt_throw = "disk";
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 id = ConfirmEncryption(security, spies);
        QVERIFY(id != 0);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Unknown);
        b.fe.callRunner().close();
        QCOMPARE(b.fe.quits, 0);
        security.acknowledge(id);
        QCOMPARE(b.fe.quits, 1);
        qml_test::PumpFor(100ms);
        QVERIFY(TakeFailures().empty());
    }

    // (9) A runner closed while an unlock runs that then throws: the log has
    // the error, and nothing is delivered.
    {
        LogCapture capture;
        Bench b;
        b.encrypted();
        b.fake.hold_unlock = true;
        b.fake.setThrow(Method::UnlockWallet, qt_test::ScriptedWallet::ThrowKind::Runtime, "disk");
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        QVERIFY(StartCall(b, spies, SecurityAdapter::UnlockStaking) != 0);
        b.fe.callRunner().close();
        b.fake.releaseAll();
        QVERIFY(qml_test::PumpUntil([&] { return b.fake.call_returned.load(); }, WAIT_BOUND));
        b.worker->Drain();
        qml_test::PumpFor(100ms);
        QCOMPARE(capture.count("Security: unlock call threw: disk"), 1);
        QCOMPARE(spies.finished.count(), 0);
        QCOMPARE(spies.failed.count(), 0);
        QCOMPARE(spies.requested.count(), 1);
        QVERIFY(TakeFailures().empty());
        QCOMPARE(b.fe.quits, 0);
    }
}

void QmlSecurityTests::encryptRunsBeforeConfirmReturns()
{
    qml_test::Watchdog watchdog("encryptRunsBeforeConfirmReturns");
    LogCapture capture;
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    QSignalSpy encrypting(&security, &SecurityAdapter::encryptingChanged);

    const quint64 id = ConfirmEncryption(security, spies);
    QVERIFY(id != 0);
    // No event is processed between the call and these reads. The request
    // itself finishes later, once the list of old backups was read.
    QCOMPARE(b.fake.encrypt_calls.load(), 1);
    QVERIFY(b.fake.encrypt_thread.load() == std::this_thread::get_id());
    QVERIFY(b.fake.encrypt_saw_wait_cursor.load());
    QVERIFY(!QGuiApplication::overrideCursor());
    QVERIFY(!security.inFlight());
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(capture.count("Security: encrypt call started"), 1);
    QVERIFY(security.encrypting());
    QCOMPARE(encrypting.count(), 1);

    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Encrypted), 1);
    QVERIFY(!security.encrypting());
    QCOMPARE(encrypting.count(), 2);
    QCOMPARE(b.fake.encrypt_calls.load(), 1);
    // A second read would follow the first on the serial lane.
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(b.fake.old_backups_calls.load(), 1);
    QVERIFY(b.fake.old_backups_thread.load() != std::this_thread::get_id());
}

void QmlSecurityTests::encryptRefusesCancelDuringCall()
{
    qml_test::Watchdog watchdog("encryptRefusesCancelDuringCall");
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    const quint64 id = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QVERIFY(security.answerEncrypt(id, QStringLiteral("p"), QStringLiteral("p")));
    bool cancelled = true;
    b.fake.during_encrypt = [&] { cancelled = security.cancel(id); };
    QVERIFY(security.confirmEncrypt(id, true));
    b.fake.during_encrypt = nullptr;
    QVERIFY(!cancelled);
    // Nor before the notice opens.
    QVERIFY(!security.cancel(id));
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Encrypted), 1);
    QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Cancelled), 0);
    QCOMPARE(b.fake.encrypt_calls.load(), 1);
}

void QmlSecurityTests::hideMainHidesSecurityWindows()
{
    qml_test::Watchdog watchdog("hideMainHidesSecurityWindows");
    NoQuitOnLastWindow no_quit;
    Bench b;
    b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);

    const quint64 id = security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QCOMPARE(IdAt(spies.requested, 0), id);
    QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
    QVERIFY(window);
    QObject* old_field = Child(window, "oldField");
    QVERIFY(old_field);
    old_field->setProperty("text", QStringLiteral("abc"));

    // A Busy for another id leaves the open prompt and its typed field alone.
    const quint64 busy = security.requestStakingUnlock();
    QVERIFY(WaitFinished(spies.finished, busy));
    QCOMPARE(LastResult(spies.finished, busy), SecurityAdapter::Busy);
    QVERIFY(WaitNotice());
    QVERIFY(window && window->isVisible());
    QCOMPARE(Text(old_field), QStringLiteral("abc"));

    // The hide: every window hidden at once, and the request stays open.
    const int finished = spies.finished.count();
    b.shell().notifyHideMain();
    QVERIFY(!window || !window->isVisible());
    QCOMPARE(Notices().size(), std::size_t{0});
    qml_test::PumpFor(200ms);
    QCOMPARE(spies.finished.count(), finished);
    QVERIFY(security.busy());

    b.fe.detachModels();
    QVERIFY(!b.latch().busy());
}

void QmlSecurityTests::securityLabelsReuseWidgetsContexts()
{
    qml_test::Watchdog watchdog("securityLabelsReuseWidgetsContexts");
    NoQuitOnLastWindow no_quit;
    struct Expected {
        QString cancel;
        QString ok;
        QString busy;
    };

    // The labels and the Busy text of one front end and host, loaded after
    // `translator` (when set) is installed.
    const auto check = [&](QTranslator* translator, const Expected& expected) {
        if (translator) QCoreApplication::installTranslator(translator);
        qml_test::ScopeExit remove([translator] {
            if (translator) QCoreApplication::removeTranslator(translator);
        });
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);

        const quint64 id = security.requestEncrypt();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
        QVERIFY(window);
        QCOMPARE(Text(Child(window, "cancelButton")), expected.cancel);
        QVERIFY(security.answerEncrypt(id, QStringLiteral("x"), QStringLiteral("x")));
        QCOMPARE(Text(Child(window, "confirmCancelButton")), expected.cancel);
        QVERIFY(security.cancel(id));

        QVERIFY(b.latch().tryAcquire(Owner::WalletOps));
        qml_test::ScopeExit release([&b] { b.latch().release(Owner::WalletOps); });
        const quint64 busy = security.requestStakingUnlock();
        QVERIFY(WaitFinished(spies.finished, busy));
        QCOMPARE(LastResult(spies.finished, busy), SecurityAdapter::Busy);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QCOMPARE(Text(Child(notice, "noticeOkButton")), expected.ok);
        QCOMPARE(NoticeText(notice), expected.busy);
    };

    const QString busy = QStringLiteral("Another wallet operation is in progress. Please try again when it has finished.");
    check(nullptr, {QStringLiteral("Cancel"), QStringLiteral("OK"), busy});
    if (QTest::currentTestFailed()) return;

    MarkingTranslator marking({QStringLiteral("OptionsDialog"), QStringLiteral("SendCoinsDialog")});
    check(&marking, {QStringLiteral("[OptionsDialog] Cancel"), QStringLiteral("[OptionsDialog] OK"), QStringLiteral("[SendCoinsDialog] ") + busy});
    if (QTest::currentTestFailed()) return;

    MnemonicTranslator mnemonic;
    check(&mnemonic, {QString::fromUtf8("\xe3\x82\xad\xe3\x83\xa3\xe3\x83\xb3\xe3\x82\xbb\xe3\x83\xab"), QString::fromUtf8("\xe7\xa1\xae\xe5\xae\x9a"), busy});
}

void QmlSecurityTests::passphraseWindowPerRequest()
{
    qml_test::Watchdog watchdog("passphraseWindowPerRequest");
    NoQuitOnLastWindow no_quit;
    Bench b;
    b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    // QmlRootWiringTests::rootBindsNoLegacyNames creates neither a passphrase
    // window nor a notice, so a warning from their files fails this test
    // instead.
    QTest::failOnWarning(QRegularExpression(QStringLiteral("(PassphraseWindow|SecurityNoticeWindow)\\.qml")));

    // destroy() is a deferred delete: process it now, so a check does not
    // depend on when the event loop gets to it.
    const auto destroyed = [](const QPointer<QQuickWindow>& window) {
        return qml_test::PumpUntil([&] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return window.isNull();
        }, WAIT_BOUND);
    };

    // (a) No passphrase window exists before a request.
    QVERIFY(!PassphraseWindow(host.object.get()));

    // (b) A staking unlock's window is destroyed once the unlock finishes.
    const quint64 first = security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 1));
    const QPointer<QQuickWindow> w1(WaitWindow(host.object.get()));
    QVERIFY(w1);
    QVERIFY(security.answerUnlock(first, QStringLiteral("old"), true));
    QVERIFY(WaitFinished(spies.finished, first));
    QCOMPARE(LastResult(spies.finished, first), SecurityAdapter::Unlocked);
    QVERIFY(destroyed(w1));

    // (c) The next request gets a new window, and a close (a cancel) destroys
    // it. The staking-only unlock left the wallet unlocked for staking.
    b.fake.setLockState(true, true, false);
    const quint64 second = security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 2));
    const QPointer<QQuickWindow> w2(WaitWindow(host.object.get()));
    QVERIFY(w2);
    QVERIFY(w2->close());
    QCOMPARE(CountResult(spies.finished, second, SecurityAdapter::Cancelled), 1);
    QVERIFY(destroyed(w2));

    // (d) An encryption's window is destroyed once it has finished, and its
    // notice shows. Last: an encryption refuses every later request.
    b.fake.setLockState(false, false, false);
    const quint64 third = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 3));
    const QPointer<QQuickWindow> w3(WaitWindow(host.object.get()));
    QVERIFY(w3);
    QVERIFY(security.answerEncrypt(third, QStringLiteral("p"), QStringLiteral("p")));
    QVERIFY(security.confirmEncrypt(third, true));
    QVERIFY(WaitFinished(spies.finished, third));
    QCOMPARE(CountResult(spies.finished, third, SecurityAdapter::Encrypted), 1);
    QVERIFY(destroyed(w3));
    QVERIFY(WaitNotice());
}

void QmlSecurityTests::failedNoticeCaptionedByOperation()
{
    qml_test::Watchdog watchdog("failedNoticeCaptionedByOperation");
    NoQuitOnLastWindow no_quit;
    Bench b;
    b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);

    // The request's window is shown; it is hidden and released when the
    // request ends, so the notice's caption comes from the operation the host
    // read before the release. The one notice is checked, then closed, and no
    // passphrase window is left shown.
    const auto none_shown = [&] {
        for (QQuickWindow* w : host.object->findChildren<QQuickWindow*>(QStringLiteral("passphraseWindow"))) {
            if (w->isVisible()) return false;
        }
        return true;
    };
    const auto check = [&](quint64 id, Result result, const QString& caption, const QString& text) {
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(LastResult(spies.finished, id), result);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QCOMPARE(notice->property("caption").toString(), caption);
        QVERIFY2(NoticeText(notice).contains(text), qPrintable(NoticeText(notice)));
        QVERIFY(Dismiss(notice));
        QVERIFY(qml_test::PumpUntil(none_shown, WAIT_BOUND));
    };

    // (a) A passphrase change that throws.
    b.fake.setChangeThrow(std::string("disk"));
    const quint64 change = security.requestChangePassphrase();
    QVERIFY(WaitWindow(host.object.get()));
    QVERIFY(security.answerChangePassphrase(change, QStringLiteral("old"), QStringLiteral("q"), QStringLiteral("q")));
    check(change, SecurityAdapter::Unknown, QStringLiteral("Passphrase change failed"),
          QStringLiteral("may or may not have been changed"));
    if (QTest::currentTestFailed()) return;

    // (b) An encryption that returns false, then one that throws, which is
    // then handed to the runner's policy.
    b.fake.setLockState(false, false, false);
    b.fake.encrypt_result = false;
    const quint64 refused = Encrypt(security, spies);
    QVERIFY(refused != 0);
    check(refused, SecurityAdapter::Failed, QStringLiteral("Wallet encryption failed"),
          QStringLiteral("Wallet encryption failed due to an internal error. Your wallet was not encrypted."));
    if (QTest::currentTestFailed()) return;
    b.fake.encrypt_throw = "disk";
    const quint64 thrown = Encrypt(security, spies);
    QVERIFY(thrown != 0);
    check(thrown, SecurityAdapter::Unknown, QStringLiteral("Wallet encryption failed"),
          QStringLiteral("Wallet encryption failed with an error. Your wallet may already be encrypted with the passphrase you entered; restart Gridcoin before using it."));
    if (QTest::currentTestFailed()) return;
    QVERIFY(qml_test::PumpUntil([] { return qml_test::g_failed.size() == 1; }, WAIT_BOUND));
    QCOMPARE(TakeFailures().front().first, std::string("disk"));
}

void QmlSecurityTests::heldCallLeavesStatusReads_data() { AddOpRows(); }

// A change or an unlock held in the wallet does not stop the serial lane, on
// which every status read of the module runs.
void QmlSecurityTests::heldCallLeavesStatusReads()
{
    qml_test::Watchdog watchdog("heldCallLeavesStatusReads");
    QFETCH(bool, change);
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.fake.hold_unlock = true;
    b.attach();
    Spies spies(b.security());
    const quint64 id = StartCall(b, spies, change ? SecurityAdapter::ChangePassphrase : SecurityAdapter::UnlockStaking);
    QVERIFY(id != 0);

    const auto read = std::make_shared<std::atomic<bool>>(false);
    bool delivered = false;
    QVERIFY(b.fe.callRunner().postSerial([&fake = b.fake, read] { *read = fake.getLockState().crypted; },
                                         [&delivered] { delivered = true; }));
    QVERIFY(qml_test::PumpUntil([&] { return delivered; }, WAIT_BOUND));
    QVERIFY(read->load());
    QVERIFY(!b.fake.call_returned.load());

    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
}

void QmlSecurityTests::quitLeavesHeldCallRunning_data() { AddOpRows(); }

// The detach does not wait for a held call, and logs its name. Nothing is
// delivered when the call ends later, and only the running job keeps the
// wallet until then.
void QmlSecurityTests::quitLeavesHeldCallRunning()
{
    qml_test::Watchdog watchdog("quitLeavesHeldCallRunning");
    QFETCH(bool, change);
    const std::string name = change ? "change" : "unlock";
    LogCapture capture;
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.fake.hold_unlock = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    const quint64 id = StartCall(b, spies, change ? SecurityAdapter::ChangePassphrase : SecurityAdapter::UnlockStaking);
    QVERIFY(id != 0);
    const int in_flight = spies.in_flight.count();

    b.fe.detachModels();
    QVERIFY(!b.fake.call_returned.load());
    QCOMPARE(capture.count("Security: the " + name + " call was left running at shutdown"), 1);
    QVERIFY(!security.busy());
    QVERIFY(!b.latch().busy());
    // The test's own and the job's.
    QCOMPARE(b.wallet_ptr.use_count(), 2L);

    b.fake.releaseAll();
    b.worker->Drain();
    QVERIFY(qml_test::PumpUntil([&] { return b.wallet_ptr.use_count() == 1; }, WAIT_BOUND));
    qml_test::PumpFor(200ms);
    QCOMPARE(b.wallet_ptr.use_count(), 1L);
    QCOMPARE(capture.count("Security: " + name + " call returned true"), 1);
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(spies.failed.count(), 0);
    QCOMPARE(spies.requested.count(), 1);
    QCOMPARE(spies.in_flight.count(), in_flight);
    QCOMPARE(b.fe.quits, 0);

    const quint64 after = security.requestEncrypt();
    QVERIFY(WaitFinished(spies.finished, after));
    QCOMPARE(LastResult(spies.finished, after), SecurityAdapter::NotReady);
}

void QmlSecurityTests::cancelThenSuccess_data() { AddOpRows(); }

// A cancel that came too late: what happened is reported, not the cancel.
void QmlSecurityTests::cancelThenSuccess()
{
    qml_test::Watchdog watchdog("cancelThenSuccess");
    QFETCH(bool, change);
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.fake.hold_unlock = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    const quint64 id = StartCall(b, spies, change ? SecurityAdapter::ChangePassphrase : SecurityAdapter::UnlockStaking);
    QVERIFY(id != 0);
    QSignalSpy cancelling(&security, &SecurityAdapter::cancellingChanged);
    QVERIFY(security.cancel(id));
    QVERIFY(security.cancelling());
    QCOMPARE(cancelling.count(), 1);
    // A second cancel is taken and changes nothing.
    QVERIFY(security.cancel(id));
    QCOMPARE(cancelling.count(), 1);
    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(ResultAt(spies.finished, 0), change ? SecurityAdapter::Changed : SecurityAdapter::Unlocked);
    QVERIFY(!security.cancelling());
    QCOMPARE(cancelling.count(), 2);
}

void QmlSecurityTests::cancelThenRefusal_data() { AddOpRows(); }

// A cancelled call that the wallet then refuses ends the request as Cancelled.
// Until it has returned the window says "Cancelling...", with its other texts as
// they were, and the latch is held.
void QmlSecurityTests::cancelThenRefusal()
{
    qml_test::Watchdog watchdog("cancelThenRefusal");
    NoQuitOnLastWindow no_quit;
    QFETCH(bool, change);
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.fake.hold_unlock = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = StartCall(b, spies, change ? SecurityAdapter::ChangePassphrase : SecurityAdapter::UnlockStaking,
                                 QStringLiteral("wrong"));
    QVERIFY(id != 0);
    const QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
    QVERIFY(window);
    QObject* cancel = Child(window, "cancelButton");
    QObject* status = Child(window, "statusText");
    QVERIFY(cancel && Visible(status));
    QVERIFY(!Text(status).contains(QLatin1String("Cancelling")));
    QStringList texts = ShownTexts(window);
    QCOMPARE(int(texts.count(Text(status))), 1);
    texts.replace(texts.indexOf(Text(status)), QStringLiteral("Cancelling..."));

    QVERIFY(Click(cancel));
    QCOMPARE(Text(status), QStringLiteral("Cancelling..."));
    QCOMPARE(ShownTexts(window), texts);
    QVERIFY(!Enabled(cancel));
    qml_test::PumpFor(100ms);
    QCOMPARE(spies.finished.count(), 0);
    QVERIFY(security.busy());
    QVERIFY(b.latch().busy());
    QVERIFY(window && window->isVisible());

    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(ResultAt(spies.finished, 0), SecurityAdapter::Cancelled);
    QCOMPARE(spies.failed.count(), 0);
    QVERIFY(!b.latch().busy());
    QVERIFY(!window || !window->isVisible());
}

void QmlSecurityTests::cancelReachesTheCall_data()
{
    QTest::addColumn<bool>("change");
    QTest::addColumn<QString>("by");
    QTest::newRow("change, cancel") << true << QStringLiteral("cancel");
    QTest::newRow("unlock, cancel") << false << QStringLiteral("cancel");
    QTest::newRow("change, user quit") << true << QStringLiteral("quit");
    QTest::newRow("change, detach") << true << QStringLiteral("detach");
    QTest::newRow("unlock, detach") << false << QStringLiteral("detach");
}

// The wallet sees each of the three cancels while it holds the call, and gives
// the call up by itself: the test never lets the call go.
void QmlSecurityTests::cancelReachesTheCall()
{
    qml_test::Watchdog watchdog("cancelReachesTheCall");
    QFETCH(bool, change);
    QFETCH(QString, by);
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.fake.hold_unlock = true;
    b.fake.heed_cancel = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    const quint64 id = StartCall(b, spies, change ? SecurityAdapter::ChangePassphrase : SecurityAdapter::UnlockStaking);
    QVERIFY(id != 0);
    qml_test::PumpFor(50ms);
    QVERIFY(!b.fake.call_returned.load());

    if (by == QLatin1String("cancel")) {
        QVERIFY(security.cancel(id));
    } else if (by == QLatin1String("quit")) {
        QVERIFY(!b.fe.requestUserQuit());
    } else {
        b.fe.detachModels();
    }
    QVERIFY(qml_test::PumpUntil([&] { return b.fake.call_returned.load(); }, WAIT_BOUND));
    QCOMPARE(b.fake.passphrase(), std::string("old"));

    if (by == QLatin1String("detach")) {
        // The call has returned; now its job has ended too.
        b.worker->Drain();
        qml_test::PumpFor(100ms);
        QCOMPARE(spies.finished.count(), 0);
        QCOMPARE(spies.failed.count(), 0);
        QCOMPARE(spies.requested.count(), 1);
        return;
    }
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(ResultAt(spies.finished, 0),
             by == QLatin1String("quit") ? SecurityAdapter::NotChanged : SecurityAdapter::Cancelled);
}

void QmlSecurityTests::cancelBeforeTheCallStarts_data() { AddOpRows(); }

// Cancelled while it waits behind another job of the worker, a call is never
// made.
void QmlSecurityTests::cancelBeforeTheCallStarts()
{
    qml_test::Watchdog watchdog("cancelBeforeTheCallStarts");
    QFETCH(bool, change);
    qt_test::FakeLatch busy;
    Bench b;
    qml_test::ScopeExit open_latch([&busy] { busy.open = true; });
    b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    QVERIFY(b.worker->Post([&busy] { busy.wait(); }).valid());

    const quint64 id = change ? security.requestChangePassphrase() : security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 1));
    const QString old = QStringLiteral("old");
    const QString next = QStringLiteral("new");
    QVERIFY(change ? security.answerChangePassphrase(id, old, next, next) : security.answerUnlock(id, old, true));
    QVERIFY(security.inFlight());
    QVERIFY(security.cancel(id));
    busy.open = true;
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(ResultAt(spies.finished, 0), SecurityAdapter::Cancelled);
    b.worker->Drain();
    QCOMPARE(b.fake.change_calls.load(), 0);
    QCOMPARE(b.fake.unlockCalls(), 0);
}

// Escape does what the passphrase window's Cancel does, and nothing while the
// window says that a quit waits.
void QmlSecurityTests::escapeCancels()
{
    qml_test::Watchdog watchdog("escapeCancels");
    NoQuitOnLastWindow no_quit;
    const auto escape = [](QQuickWindow* window) {
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window, WAIT_BOUND_MS));
        Press(window, Qt::Key_Escape);
    };

    // The fields, then the encryption's confirmation.
    for (const bool confirming : {false, true}) {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = security.requestEncrypt();
        QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
        QVERIFY(window);
        if (confirming) {
            QVERIFY(security.answerEncrypt(id, QStringLiteral("p"), QStringLiteral("p")));
            QVERIFY(Visible(Child(window, "confirmPage")));
        }
        escape(window);
        if (QTest::currentTestFailed()) return;
        QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Cancelled), 1);
        QVERIFY(!window || !window->isVisible());
        QCOMPARE(b.fake.encrypt_calls.load(), 0);
    }

    // A running change, without and with a quit that waits for it.
    for (const bool quit : {false, true}) {
        Bench b;
        b.encrypted();
        b.fake.hold_change = true;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(id != 0);
        QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
        QVERIFY(window);
        if (quit) QVERIFY(!b.fe.requestUserQuit());
        escape(window);
        if (QTest::currentTestFailed()) return;
        QCOMPARE(security.cancelling(), !quit);
        QVERIFY(window && window->isVisible());
        QCOMPARE(spies.finished.count(), 0);
        QCOMPARE(b.fe.quits, 0);
    }
}

// Each error reaches the runner's policy as often as it should: an unlock's
// once, an encryption's once and only when its notice is closed, a change's
// never.
void QmlSecurityTests::errorsReachThePolicyOnce()
{
    // One watchdog for each leg: a wait for an error thrown on another thread can
    // last long on a loaded machine, and there are several. The adapter hands an
    // error to the policy by throwing it on the serial lane, so where none, or
    // no second one, may come, the lane is waited for.
    NoQuitOnLastWindow no_quit;
    QThread* const gui = QCoreApplication::instance()->thread();

    // (a) The unlock's, with no notice and no other ending.
    using ThrowKind = qt_test::ScriptedWallet::ThrowKind;
    for (const ThrowKind kind : {ThrowKind::Runtime, ThrowKind::NonStd}) {
        qml_test::Watchdog watchdog("errorsReachThePolicyOnce");
        Bench b;
        b.encrypted();
        b.fake.setThrow(Method::UnlockWallet, kind, "disk");
        b.attach();
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QVERIFY(StartCall(b, spies, SecurityAdapter::UnlockStaking) != 0);
        QVERIFY(qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, WAIT_BOUND));
        QVERIFY(WaitSerialLane(b.fe));
        const auto failures = TakeFailures();
        QCOMPARE(failures.size(), std::size_t{1});
        QCOMPARE(failures[0].first, std::string(kind == ThrowKind::Runtime ? "disk" : "<non-std>"));
        QCOMPARE(failures[0].second, gui);
        QCOMPARE(spies.finished.count(), 0);
        QCOMPARE(spies.failed.count(), 0);
        QCOMPARE(spies.requested.count(), 1);
        QVERIFY(Notices().empty());
        QCOMPARE(b.fe.quits, 0);
    }

    // (b) The encryption's, also when a core stop is remembered meanwhile: the
    // closing then makes no quit, which could end the event loop before the
    // policy has the error.
    for (const bool core_stop : {false, true}) {
        qml_test::Watchdog watchdog("errorsReachThePolicyOnce");
        Bench b;
        b.fake.encrypt_throw = "disk";
        b.attach(/*split=*/core_stop);
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QVERIFY(Encrypt(b.security(), spies) != 0);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        if (core_stop) b.fe.requestQuitForCoreStop();
        QVERIFY(WaitSerialLane(b.fe));
        QVERIFY(qml_test::g_failed.empty());
        QCOMPARE(b.fe.quits, 0);
        QVERIFY(Dismiss(notice));
        QVERIFY(qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, WAIT_BOUND));
        QVERIFY(WaitSerialLane(b.fe));
        const auto failures = TakeFailures();
        QCOMPARE(failures.size(), std::size_t{1});
        QCOMPARE(failures[0].first, std::string("disk"));
        QCOMPARE(failures[0].second, gui);
        QCOMPARE(b.fe.quits, 0);
    }

    // A lost connection during the encryption is told apart by the same
    // policy: once, and not while the notice is open.
    {
        qml_test::Watchdog watchdog("errorsReachThePolicyOnce");
        Bench b;
        b.fake.encrypt_throw = DISCONNECT;
        b.attach(/*split=*/true);
        Spies spies(b.security());
        const quint64 id = Encrypt(b.security(), spies);
        QVERIFY(id != 0);
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(b.disconnects.load(), 0);
        b.security().acknowledge(id);
        QVERIFY(qml_test::PumpUntil([&] { return b.disconnects.load() == 1; }, WAIT_BOUND));
        b.security().acknowledge(id);
        QVERIFY(WaitSerialLane(b.fe));
        QCOMPARE(b.disconnects.load(), 1);
        QCOMPARE(b.fe.quits, 0);
    }

    // (c) The change's, whichever it is. Closing its notice quits after a lost
    // connection only.
    for (const ChangeEnding& ending : ChangeEndings()) {
        if (ending.throws.empty()) continue;
        qml_test::Watchdog watchdog("errorsReachThePolicyOnce");
        Bench b;
        b.encrypted();
        Script(b.fake, ending);
        b.attach();
        Spies spies(b.security());
        const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(id != 0);
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Unknown);
        QCOMPARE(b.fe.quits, 0);
        b.security().acknowledge(id);
        QVERIFY(WaitSerialLane(b.fe));
        QVERIFY(TakeFailures().empty());
        QCOMPARE(b.disconnects.load(), 0);
        QCOMPARE(b.fe.quits, ending.throws == DISCONNECT ? 1 : 0);
    }
    {
        qml_test::Watchdog watchdog("errorsReachThePolicyOnce");
        Bench b;
        b.encrypted();
        b.fake.setChangeThrow(std::string("disk"));
        b.fake.throw_non_std = true;
        b.attach();
        Spies spies(b.security());
        const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(id != 0);
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Unknown);
        QVERIFY(MessageAt(spies.finished, 0).contains(QLatin1String("Try the old passphrase first")));
        b.security().acknowledge(id);
        QVERIFY(WaitSerialLane(b.fe));
        QVERIFY(TakeFailures().empty());
        QCOMPARE(b.fe.quits, 0);
    }
}

void QmlSecurityTests::lockStateAndLockErrors_data()
{
    QTest::addColumn<bool>("lock");
    QTest::addColumn<bool>("lost");
    QTest::newRow("state read, error") << false << false;
    QTest::newRow("state read, connection lost") << false << true;
    QTest::newRow("lock, error") << true << false;
    QTest::newRow("lock, connection lost") << true << true;
}

// A request's lock-state read, or a lock, that throws finishes Failed. After a
// lost connection it finishes nothing: the runner's policy has it, once, and
// the request keeps the latch until detach.
void QmlSecurityTests::lockStateAndLockErrors()
{
    qml_test::Watchdog watchdog("lockStateAndLockErrors");
    QFETCH(bool, lock);
    QFETCH(bool, lost);
    LogCapture capture;
    Bench b;
    b.encrypted();
    b.fake.setThrow(lock ? Method::LockWallet : Method::GetLockState, qt_test::ScriptedWallet::ThrowKind::Runtime,
                    lost ? DISCONNECT : std::string("disk"));
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    const quint64 id = lock ? security.lock() : security.requestStakingUnlock();
    if (lost) {
        QVERIFY(qml_test::PumpUntil([&] { return b.disconnects.load() == 1; }, WAIT_BOUND));
    } else {
        QVERIFY(WaitFinished(spies.finished, id));
    }
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(b.disconnects.load(), lost ? 1 : 0);
    QCOMPARE(spies.finished.count(), lost ? 0 : 1);
    QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Failed), lost ? 0 : 1);
    QCOMPARE(capture.count(lock ? "Security: lock call threw: disk" : "Security: lock-state read threw: disk"), lost ? 0 : 1);
    QCOMPARE(spies.failed.count(), 0);
    QCOMPARE(spies.requested.count(), 0);
    QCOMPARE(security.busy(), lost && !lock);
    QCOMPARE(b.latch().busy(), lost && !lock);
    QVERIFY(TakeFailures().empty());
    QCOMPARE(b.fe.quits, 0);

    b.fe.detachModels();
    QVERIFY(!b.latch().busy());
}

void QmlSecurityTests::encryptionNoticeQuits_data()
{
    QTest::addColumn<bool>("split");
    QTest::addColumn<QString>("text");
    QTest::newRow("single process") << false << QStringLiteral("Gridcoin will close now to finish the encryption process. Remember that encrypting your wallet cannot fully protect your coins from being stolen by malware infecting your computer.");
    QTest::newRow("split") << true << QStringLiteral("Your wallet is now encrypted and locked. The Gridcoin core stops to finish the encryption when you close this message, or after a minute if it is left open. The system service starts it again by itself; a core you run yourself, from your own service or task, stays stopped until you start it again. Then reopen the wallet.");
}

// The encryption's notice says what the build does next, is modal, and its
// closing quits, once.
void QmlSecurityTests::encryptionNoticeQuits()
{
    qml_test::Watchdog watchdog("encryptionNoticeQuits");
    NoQuitOnLastWindow no_quit;
    QFETCH(bool, split);
    QFETCH(QString, text);
    Bench b;
    b.attach(split);
    b.security().setEncryptQuitTimeout(split ? 100ms : 10min);
    Spies spies(b.security());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = Encrypt(b.security(), spies);
    QVERIFY(id != 0);
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QCOMPARE(NoticeText(notice), text + QStringLiteral("<br><br><b>IMPORTANT: Any earlier backups of your wallet file are not just useless once you use the new encrypted wallet; they are a security risk. They still contain your UNENCRYPTED private keys, so anyone who obtains one can take your coins even after the live wallet is encrypted. This includes the automatic backups Gridcoin writes to the wallet backups directory (\"walletbackups\" by default, or the directory set by -backupdir). After making a fresh backup of the new encrypted wallet, securely delete every backup taken before encryption, including those in that directory.</b>"));
    QCOMPARE(notice->property("caption").toString(), QStringLiteral("Wallet encrypted"));
    QCOMPARE(notice->modality(), Qt::ApplicationModal);
    // In the split build no timer of this side ends the wait. In one process the
    // timer is set to ten minutes here, and this wait says nothing about it:
    // encryptQuitsOnTimeout and detachStopsEncryptTimer do.
    QVERIFY(PumpPast(300ms));
    QCOMPARE(b.fe.quits, 0);
    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 1);
}

// Split, and the wallet refused the encryption: nothing holds a quit, closing
// the notice does not quit, and a new request is taken.
void QmlSecurityTests::splitEncryptionRefused()
{
    qml_test::Watchdog watchdog("splitEncryptionRefused");
    NoQuitOnLastWindow no_quit;
    Bench b;
    b.fake.encrypt_result = false;
    b.attach(/*split=*/true);
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = Encrypt(security, spies);
    QVERIFY(id != 0);
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Failed);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QCOMPARE(NoticeText(notice), QStringLiteral("Wallet encryption failed due to an internal error. Your wallet was not encrypted."));
    QCOMPARE(notice->modality(), Qt::NonModal);
    QVERIFY(!security.holdCoreStop());
    QVERIFY(!security.holdUserQuit());
    QVERIFY(Dismiss(notice));
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 0);
    const quint64 next = security.requestEncrypt();
    QVERIFY(WaitPrompt(spies.requested, 2));
    QCOMPARE(IdAt(spies.requested, 1), next);
    QVERIFY(security.cancel(next));
    b.fe.requestQuitForCoreStop();
    QCOMPARE(b.fe.quits, 1);
}

// The notice lists the backups that still hold unencrypted keys: ten by name,
// all of them in its details, each as plain text. A list that cannot be read
// still opens the notice.
void QmlSecurityTests::oldBackupsListed()
{
    qml_test::Watchdog watchdog("oldBackupsListed");
    NoQuitOnLastWindow no_quit;
    {
        Bench b;
        QStringList names{QStringLiteral("/b/<b>wallet</b> 0.dat")};
        for (int i = 1; i < 11; ++i) names << QStringLiteral("/b/wallet %1.dat").arg(i);
        for (const QString& name : std::as_const(names)) b.fake.old_backups.push_back(name.toStdString());
        b.attach();
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QSignalSpy listed(&b.security(), &SecurityAdapter::oldBackupsChanged);
        QVERIFY(Encrypt(b.security(), spies) != 0);
        QCOMPARE(b.security().oldBackups(), names);
        QCOMPARE(listed.count(), 1);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QObject* shown = Child(notice, "backupNames");
        QObject* more = Child(notice, "backupsMore");
        QObject* details = Child(notice, "backupDetails");
        QVERIFY(Visible(Child(notice, "backupList")) && Visible(shown) && Visible(more) && details);
        QCOMPARE(Text(shown), names.mid(0, 10).join(QLatin1Char('\n')));
        QCOMPARE(shown->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
        QCOMPARE(Text(more), QStringLiteral("and 1 more, all listed under Show Details."));
        QObject* button = Child(notice, "detailsButton");
        QVERIFY(Visible(button));
        QCOMPARE(Text(button), QStringLiteral("Show Details"));
        QVERIFY(!Visible(details));
        QVERIFY(Click(button));
        QCOMPARE(Text(button), QStringLiteral("Hide Details"));
        QVERIFY(Visible(details));
        QCOMPARE(Text(details), names.join(QLatin1Char('\n')));
        QCOMPARE(details->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
        QVERIFY(Click(button));
        QCOMPARE(Text(button), QStringLiteral("Show Details"));
        QVERIFY(!Visible(details));
    }
    // Ten are all named, so there are no details to show.
    {
        Bench b;
        QStringList names;
        for (int i = 0; i < 10; ++i) names << QStringLiteral("/b/wallet %1.dat").arg(i);
        for (const QString& name : std::as_const(names)) b.fake.old_backups.push_back(name.toStdString());
        b.attach();
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QVERIFY(Encrypt(b.security(), spies) != 0);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QCOMPARE(ShownTexts(notice),
                 (QStringList{QStringLiteral("Wallet encrypted"), MessageAt(spies.finished, 0),
                              QStringLiteral("These automatic backups were made before the encryption and still hold your unencrypted keys:"),
                              names.join(QLatin1Char('\n')),
                              QStringLiteral("Once you have checked that the new passphrase works and made a fresh backup of the encrypted wallet, delete them by hand, with any backup you made by hand before encryption."),
                              QStringLiteral("OK")}));
    }
    // More than the screen can show: the message scrolls, and both buttons stay
    // inside the window.
    {
        Bench b;
        for (int i = 0; i < 100; ++i) b.fake.old_backups.push_back(QStringLiteral("/b/wallet %1.dat").arg(i).toStdString());
        b.attach();
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QVERIFY(Encrypt(b.security(), spies) != 0);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QVERIFY(Click(Child(notice, "detailsButton")));
        QObject* view = Child(notice, "messageView");
        QVERIFY(view);
        const auto scrolls = [&] { return view->property("contentHeight").toReal() > view->property("height").toReal(); };
        const auto inside = [&](const char* name) {
            const QQuickItem* button = qobject_cast<QQuickItem*>(Child(notice, name));
            return button && QRectF(0, 0, notice->width(), notice->height()).contains(button->mapRectToScene(button->boundingRect()));
        };
        QVERIFY(qml_test::PumpUntil([&] { return scrolls() && inside("detailsButton") && inside("noticeOkButton"); }, WAIT_BOUND));
        qml_test::PumpFor(100ms);
        QVERIFY(notice->height() <= notice->screen()->geometry().height());
        QVERIFY(scrolls());
        for (const char* name : {"detailsButton", "noticeOkButton"}) QVERIFY2(inside(name), name);
    }
    for (const bool non_std : {false, true}) {
        Bench b;
        b.fake.old_backups_throw = true;
        b.fake.throw_non_std = non_std;
        b.attach();
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QSignalSpy listed(&b.security(), &SecurityAdapter::oldBackupsChanged);
        const quint64 id = Encrypt(b.security(), spies);
        QVERIFY(id != 0);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
        QCOMPARE(listed.count(), 0);
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QVERIFY(!Visible(Child(notice, "backupList")));
        QCOMPARE(b.disconnects.load(), 0);
    }
}

void QmlSecurityTests::quitHeldBeforeEncryptionNotice_data()
{
    QTest::addColumn<bool>("split");
    QTest::addColumn<bool>("by_user");
    QTest::newRow("split, core stop") << true << false;
    QTest::newRow("split, user") << true << true;
    QTest::newRow("single process, user") << false << true;
}

// Between the encryption and its notice both quits wait, and the confirmation
// stays as it is: its buttons disabled, its close refused, and with no way to
// quit that would lose the notice.
void QmlSecurityTests::quitHeldBeforeEncryptionNotice()
{
    qml_test::Watchdog watchdog("quitHeldBeforeEncryptionNotice");
    NoQuitOnLastWindow no_quit;
    QFETCH(bool, split);
    QFETCH(bool, by_user);
    Bench b;
    b.fake.hold_old_backups = true;
    b.shell().setTrayAvailableProbe([] { return false; });
    b.attach(split);
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = ConfirmEncryption(security, spies);
    QVERIFY(id != 0);
    QVERIFY(security.encrypting());

    const QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
    QVERIFY(window);
    QVERIFY(Visible(Child(window, "confirmPage")));
    QObject* yes = Child(window, "confirmYesButton");
    QObject* no = Child(window, "confirmCancelButton");
    QVERIFY(yes && no);
    QVERIFY(!Enabled(yes));
    QVERIFY(!Enabled(no));
    QVERIFY(!Visible(Child(window, "quitButton")));
    QVERIFY(!Visible(Child(window, "heldPage")));
    const QStringList texts{QStringLiteral("Confirm wallet encryption"),
                            QStringLiteral("Warning: If you encrypt your wallet and lose your passphrase, you will <b>LOSE ALL OF YOUR COINS</b>!<br><br>Are you sure you wish to encrypt your wallet?"),
                            QStringLiteral("Yes"), QStringLiteral("Cancel")};
    QCOMPARE(ShownTexts(window), texts);
    QVERIFY(!window->close());
    QVERIFY(window->isVisible());

    if (by_user) {
        QVERIFY(!b.shell().requestClose());
    } else {
        b.fe.requestQuitForCoreStop();
    }
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 0);
    QVERIFY(Notices().empty());
    // The same once a quit waits.
    QCOMPARE(ShownTexts(window), texts);
    QVERIFY(!Enabled(yes));
    QVERIFY(!Enabled(no));
    QVERIFY(!window->close());
    QVERIFY(window->isVisible());

    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 0);
    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 1);
}

// The core's stop while the encryption's notice is open: the quit waits for
// the notice, and the poll of the core, which would now throw in a timer's
// slot, is stopped.
void QmlSecurityTests::coreStopStopsThePoll()
{
    qml_test::Watchdog watchdog("coreStopStopsThePoll");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QmlProvider::install(&fe.provider());
    GuiIpcInfo info;
    info.active = true;
    fe.setIpcConnectionInfo(info);
    fe.attachModels(harness.bundle());
    SecurityAdapter& security = fe.provider().security();
    Spies spies(security);
    Host host(fe);
    QVERIFY(host.object);

    // The client model's one timer is its poll; it runs until the stop.
    const QList<QTimer*> timers = harness.client.findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly);
    QCOMPARE(timers.size(), qsizetype(1));
    QTimer* const poll = timers.first();
    QVERIFY(poll->isActive());
    poll->setInterval(50);
    const int before = harness.node.m_traffic_reads.load();
    QVERIFY(qml_test::PumpUntil([&] { return harness.node.m_traffic_reads.load() > before; }, WAIT_BOUND));

    QVERIFY(Encrypt(security, spies) != 0);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QVERIFY(poll->isActive());

    // Only what is thrown from here on counts, not what an earlier test left.
    const std::size_t earlier = qml_test::g_rethrown.size();
    harness.node.m_traffic_throws = true;
    fe.requestQuitForCoreStop();
    const int reads = harness.node.m_traffic_reads.load();
    QVERIFY(PumpPast(300ms));
    const bool rethrown = qml_test::g_rethrown.size() > earlier;
    qml_test::g_rethrown.clear();
    QVERIFY2(!rethrown, "the poll's exception reached Qt's event delivery");
    QCOMPARE(harness.node.m_traffic_reads.load(), reads);
    QCOMPARE(fe.quits, 0);
    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return fe.quits > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(fe.quits, 1);
}

// The same stop ends the debug window's two timers, the peer table's refresh
// and the traffic sampler: neither starts again, and an unban that was on its
// way does not read the ban table.
void QmlSecurityTests::coreStopEndsPolling()
{
    qml_test::Watchdog watchdog("coreStopEndsPolling");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
    std::atomic<int> disconnects{0};
    qml_test::Latch lane;
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe, &lane] {
        lane.open = true;
        fe.detachModels();
    });
    QmlProvider::install(&fe.provider());
    GuiIpcInfo info;
    info.active = true;
    fe.setIpcConnectionInfo(info);
    fe.attachModels(harness.bundle());
    SecurityAdapter& security = fe.provider().security();
    NetworkAdapter& network = fe.provider().network();
    Spies spies(security);
    Host host(fe);
    QVERIFY(host.object);

    QVERIFY(Encrypt(security, spies) != 0);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    network.setWindowVisible(true);
    QTimer* const peers = harness.client.getPeerTableModel()->findChild<QTimer*>();
    QTimer* const sampler = network.findChild<QTimer*>(QStringLiteral("trafficSampler"));
    QVERIFY(peers);
    QVERIFY(sampler);
    QVERIFY(peers->isActive());
    QVERIFY(sampler->isActive());

    harness.node.m_unban_result = true;
    QVERIFY(fe.callRunner().postSerial([&lane] { lane.wait(); }, [] {}));
    QVERIFY(network.unban(QStringLiteral("10.0.0.7/32")));
    const int ban_reads = harness.node.m_get_banned_calls;
    fe.requestQuitForCoreStop();
    QCOMPARE(fe.quits, 0);
    QVERIFY2(!peers->isActive(), "the core's stop left the peer table's refresh running");
    QVERIFY2(!sampler->isActive(), "the core's stop left the traffic sampler running");

    const auto settle = [&fe] {
        auto delivered = std::make_shared<bool>(false);
        return fe.callRunner().postSerial([] {}, [delivered] { *delivered = true; }) &&
               qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
    };
    lane.open = true;
    QVERIFY(settle());
    QCOMPARE(harness.node.peerCalls().size(), size_t(1));
    QCOMPARE(harness.node.m_get_banned_calls.load(), ban_reads);

    const int peer_reads = harness.node.m_get_peers_calls;
    const int samples = harness.node.m_sampler_reads;
    network.setWindowVisible(false);
    network.setWindowVisible(true);
    QVERIFY2(!peers->isActive(), "a window shown after the core's stop started the refresh");
    network.setRangeSteps(12);
    QVERIFY(!sampler->isActive());
    network.clearTraffic();
    QVERIFY(!sampler->isActive());
    QVERIFY(QMetaObject::invokeMethod(sampler, "timeout"));
    QVERIFY(settle());
    QCOMPARE(harness.node.m_sampler_reads.load(), samples);
    QCOMPARE(harness.node.m_get_peers_calls.load(), peer_reads);
    QCOMPARE(fe.quits, 0);
    QVERIFY(Dismiss(notice));
    qml_test::PumpFor(100ms);
    QCOMPARE(fe.quits, 1);
    QVERIFY(qml_test::g_rethrown.empty());
}

// A change that ends with no quit asked for leaves the application as it was:
// closing its notice does not quit, and the poll still runs.
void QmlSecurityTests::changeWithoutQuitKeepsRunning()
{
    qml_test::Watchdog watchdog("changeWithoutQuitKeepsRunning");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    QmlProvider::install(&fe.provider());
    GuiIpcInfo info;
    info.active = true;
    fe.setIpcConnectionInfo(info);
    qml_test::SecurityFakeWallet& fake = FakeOf(harness);
    fake.setPassphrase("old");
    fake.setLockState(true, true, false);
    fe.attachModels(harness.bundle());
    SecurityAdapter& security = fe.provider().security();
    Spies spies(security);
    Host host(fe);
    QVERIFY(host.object);
    const QList<QTimer*> timers = harness.client.findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly);
    QCOMPARE(timers.size(), qsizetype(1));

    const quint64 id = security.requestChangePassphrase();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QVERIFY(security.answerChangePassphrase(id, QStringLiteral("old"), QStringLiteral("new"), QStringLiteral("new")));
    QVERIFY(WaitFinished(spies.finished, id));
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QVERIFY(timers.first()->isActive());
    QVERIFY(Dismiss(notice));
    qml_test::PumpFor(100ms);
    QCOMPARE(fe.quits, 0);
    QVERIFY(timers.first()->isActive());
}

// In one process the core's stop is the application's: never held.
void QmlSecurityTests::singleProcessHoldsNoCoreStop()
{
    qml_test::Watchdog watchdog("singleProcessHoldsNoCoreStop");
    {
        Bench b;
        b.attach();
        Spies spies(b.security());
        QVERIFY(Encrypt(b.security(), spies) != 0);
        b.fe.requestQuitForCoreStop();
        QCOMPARE(b.fe.quits, 1);
    }
    {
        Bench b;
        b.encrypted();
        b.fake.hold_change = true;
        b.attach();
        Spies spies(b.security());
        QVERIFY(StartCall(b, spies, SecurityAdapter::ChangePassphrase) != 0);
        b.fe.requestQuitForCoreStop();
        QCOMPARE(b.fe.quits, 1);
        QVERIFY(!b.fake.call_returned.load());
    }
}

void QmlSecurityTests::coreStopWaitsForChange_data()
{
    QTest::addColumn<int>("ending");
    QTest::addColumn<bool>("during");
    for (std::size_t i = 0; i < ChangeEndings().size(); ++i) {
        const std::string name = ChangeEndings()[i].name;
        QTest::newRow(("stop during the change: " + name).c_str()) << int(i) << true;
        QTest::newRow(("stop after it: " + name).c_str()) << int(i) << false;
    }
}

// Split: the core stops while the change runs, or after it ended. Either way
// one notice says which passphrase opens the wallet, and the quit comes when
// it is closed, once. A second stop while it is open changes nothing.
void QmlSecurityTests::coreStopWaitsForChange()
{
    qml_test::Watchdog watchdog("coreStopWaitsForChange");
    NoQuitOnLastWindow no_quit;
    QFETCH(int, ending);
    QFETCH(bool, during);
    const ChangeEnding& e = ChangeEndings().at(ending);
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    Script(b.fake, e);
    b.attach(/*split=*/true);
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QString::fromLatin1(e.given));
    QVERIFY(id != 0);

    if (during) {
        b.fe.requestQuitForCoreStop();
        // A stop by the core is no cancel and no quit of the user's.
        QVERIFY(!security.cancelling());
        QVERIFY(!security.quitHeld());
        qml_test::PumpFor(50ms);
        QCOMPARE(b.fe.quits, 0);
        b.fake.releaseAll();
    } else {
        b.fake.releaseAll();
        if (e.result == SecurityAdapter::NotChanged) {
            // Refused with no quit in sight: the window waits for another
            // answer, which the stop takes away.
            QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 1; }, WAIT_BOUND));
            QVERIFY(Notices().empty());
        } else {
            QVERIFY(WaitFinished(spies.finished, id));
            QVERIFY(WaitNotice());
        }
        QCOMPARE(b.fe.quits, 0);
        b.fe.requestQuitForCoreStop();
    }

    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(ResultAt(spies.finished, 0), e.result);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QCOMPARE(NoticeText(notice), QString::fromLatin1(e.text));
    QCOMPARE(notice->property("caption").toString(), QString::fromLatin1(e.caption));
    QCOMPARE(notice->modality(), Qt::ApplicationModal);
    QVERIFY(qml_test::PumpUntil([&] { QQuickWindow* w = PassphraseWindow(host.object.get()); return !w || !w->isVisible(); }, WAIT_BOUND));
    b.fe.requestQuitForCoreStop();
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 0);

    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 1);
}

// A stop asked for by a handler of the signals that end the request finds the
// notice's hold already there.
void QmlSecurityTests::changeHoldHasNoGap()
{
    qml_test::Watchdog watchdog("changeHoldHasNoGap");
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.attach(/*split=*/true);
    SecurityAdapter& security = b.security();
    Spies spies(security);
    const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
    QVERIFY(id != 0);
    QObject context;
    int stops = 0;
    const auto stop = [&] {
        ++stops;
        b.fe.requestQuitForCoreStop();
    };
    QObject::connect(&security, &SecurityAdapter::busyChanged, &context, stop);
    QObject::connect(&security, &SecurityAdapter::inFlightChanged, &context, stop);
    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(stops, 2);
    QCOMPARE(b.fe.quits, 0);
    security.acknowledge(id);
    QCOMPARE(b.fe.quits, 1);
}

// An open prompt that was never answered holds nothing.
void QmlSecurityTests::unansweredChangeHoldsNothing()
{
    qml_test::Watchdog watchdog("unansweredChangeHoldsNothing");
    for (const bool by_user : {false, true}) {
        Bench b;
        b.encrypted();
        b.attach(/*split=*/true);
        Spies spies(b.security());
        b.security().requestChangePassphrase();
        QVERIFY(WaitPrompt(spies.requested, 1));
        if (by_user) {
            b.shell().requestQuit();
        } else {
            b.fe.requestQuitForCoreStop();
        }
        QCOMPARE(b.fe.quits, 1);
        QCOMPARE(spies.finished.count(), 0);
    }
    // Nor does a refused unlock, nor a change whose earlier request was refused
    // and cancelled, when the core stops.
    for (const bool unlock : {true, false}) {
        Bench b;
        b.encrypted();
        b.attach(/*split=*/true);
        SecurityAdapter& security = b.security();
        Spies spies(security);
        const quint64 refused = StartCall(b, spies, unlock ? SecurityAdapter::UnlockStaking : SecurityAdapter::ChangePassphrase,
                                          QStringLiteral("wrong"));
        QVERIFY(refused != 0);
        QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 1; }, WAIT_BOUND));
        if (!unlock) {
            QVERIFY(security.cancel(refused));
            security.requestChangePassphrase();
            QVERIFY(WaitPrompt(spies.requested, 2));
        }
        const int finished = spies.finished.count();
        b.fe.requestQuitForCoreStop();
        QCOMPARE(b.fe.quits, 1);
        QCOMPARE(spies.finished.count(), finished);
    }
}

void QmlSecurityTests::signalQuitIsNeverHeld_data()
{
    QTest::addColumn<bool>("encrypt");
    QTest::addColumn<bool>("running");
    QTest::newRow("encryption's notice open") << true << false;
    QTest::newRow("encryption's notice not open yet") << true << true;
    QTest::newRow("change running") << false << true;
    QTest::newRow("change's notice open") << false << false;
}

// requestQuit(), which a termination signal and a session end reach, ends the
// event loop at once, though another quit is held already.
void QmlSecurityTests::signalQuitIsNeverHeld()
{
    qml_test::Watchdog watchdog("signalQuitIsNeverHeld");
    NoQuitOnLastWindow no_quit;
    QFETCH(bool, encrypt);
    QFETCH(bool, running);
    QuitBench b;
    if (!encrypt) b.encrypted();
    b.fake.hold_change = running;
    b.fake.hold_old_backups = running;
    b.attach(/*split=*/true);
    Spies spies(b.security());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = encrypt ? ConfirmEncryption(b.security(), spies)
                               : StartCall(b, spies, SecurityAdapter::ChangePassphrase);
    QVERIFY(id != 0);
    if (!running) {
        QVERIFY(WaitFinished(spies.finished, id));
        QVERIFY(WaitNotice());
    }
    b.fe.requestQuitForCoreStop();
    QCOMPARE(b.fe.quits, 0);
    QVERIFY(!b.shell().quitRequested());

    QVERIFY(LoopReturns([&b] { b.fe.requestQuit(); }));
    QVERIFY(b.shell().quitRequested());
}

void QmlSecurityTests::noticeThatCannotOpen_data()
{
    QTest::addColumn<QString>("kind");
    QTest::addColumn<int>("quits");
    for (const char* kind : {"encrypted, single process", "encrypted, split", "changed", "not changed",
                             "connection lost", "other error", "user quit", "refused window"}) {
        QTest::newRow(kind) << QString::fromLatin1(kind) << 1;
    }
    // Its error goes to the policy instead.
    QTest::newRow("encryption threw") << QStringLiteral("encryption threw") << 0;
}

// The file of the notice is missing. Each notice with a hold is acknowledged at
// once, so the quit it held is made, once.
void QmlSecurityTests::noticeThatCannotOpen()
{
    qml_test::Watchdog watchdog("noticeThatCannotOpen");
    NoQuitOnLastWindow no_quit;
    QFETCH(QString, kind);
    QFETCH(int, quits);
    const bool threw = kind == QLatin1String("encryption threw");
    const bool encrypt = threw || kind.startsWith(QLatin1String("encrypted"));
    const bool refused_window = kind == QLatin1String("refused window");
    const bool user = kind == QLatin1String("user quit");

    Bench b;
    if (!encrypt) b.encrypted();
    if (threw) b.fake.encrypt_throw = "disk";
    b.fake.hold_change = !refused_window;
    b.fake.hold_old_backups = true;
    QString given = QStringLiteral("old");
    for (const ChangeEnding& e : ChangeEndings()) {
        if (kind != QLatin1String(e.name)) continue;
        Script(b.fake, e);
        given = QString::fromLatin1(e.given);
    }
    if (refused_window) given = QStringLiteral("wrong");
    b.attach(/*split=*/!user && kind != QLatin1String("encrypted, single process"));
    Spies spies(b.security());
    Host host(b.fe);
    QVERIFY(host.object);
    QVERIFY(host.object->setProperty("noticeFile", QStringLiteral("NoSuchNotice.qml")));

    const quint64 id = encrypt ? ConfirmEncryption(b.security(), spies)
                               : StartCall(b, spies, SecurityAdapter::ChangePassphrase, given);
    QVERIFY(id != 0);
    if (refused_window) {
        QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 1; }, WAIT_BOUND));
    }
    if (user) {
        QVERIFY(!b.fe.requestUserQuit());
        QCOMPARE(b.fe.quits, 0);
    } else if (!threw && kind != QLatin1String("encrypted, single process")) {
        b.fe.requestQuitForCoreStop();
        // The refused window's notice was asked for, and failed, in that call.
        QCOMPARE(b.fe.quits, refused_window ? 1 : 0);
    }
    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    // The quit, or the error, follows the failed notice; then nothing more.
    QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits >= quits && qml_test::g_failed.empty() == !threw; }, WAIT_BOUND));
    QVERIFY(WaitSerialLane(b.fe));
    QVERIFY(Notices().empty());
    QCOMPARE(b.fe.quits, quits);
    const auto failures = TakeFailures();
    QCOMPARE(failures.size(), std::size_t(threw ? 1 : 0));
    // Nothing is left that holds a quit.
    QVERIFY(!b.security().holdCoreStop());
    QVERIFY(!b.security().holdUserQuit());
}

void QmlSecurityTests::userQuitWaitsForChange_data()
{
    QTest::addColumn<int>("ending");
    QTest::addColumn<bool>("split");
    QTest::addColumn<bool>("button");
    for (std::size_t i = 0; i < ChangeEndings().size(); ++i) {
        for (const bool split : {false, true}) {
            for (const bool button : {false, true}) {
                const std::string name = std::string(ChangeEndings()[i].name) + (split ? ", split" : ", single process") +
                                         (button ? ", button" : ", tray");
                QTest::newRow(name.c_str()) << int(i) << split << button;
            }
        }
    }
}

// The user quits while a change runs, by the window's button or by the tray:
// the window says that it waits, and the quit comes once the notice that names
// the valid passphrase is closed.
void QmlSecurityTests::userQuitWaitsForChange()
{
    qml_test::Watchdog watchdog("userQuitWaitsForChange");
    NoQuitOnLastWindow no_quit;
    QFETCH(int, ending);
    QFETCH(bool, split);
    QFETCH(bool, button);
    const ChangeEnding& e = ChangeEndings().at(ending);
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    Script(b.fake, e);
    b.shell().setTrayAvailableProbe([] { return false; });
    b.attach(split);
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QString::fromLatin1(e.given));
    QVERIFY(id != 0);
    const QPointer<QQuickWindow> window(WaitWindow(host.object.get()));
    QVERIFY(window);
    QVERIFY(!Visible(Child(window, "heldPage")));
    QSignalSpy held(&security, &SecurityAdapter::quitHeldChanged);

    if (button) {
        QObject* quit = Child(window, "quitButton");
        QVERIFY(Visible(quit));
        QVERIFY(Click(quit));
    } else {
        b.shell().requestQuit();
    }
    QVERIFY(security.quitHeld());
    QVERIFY(Visible(Child(window, "heldPage")));
    QVERIFY(!Visible(Child(window, "formPage")));
    QVERIFY(!b.shell().requestClose());
    QVERIFY(!window->close());
    QVERIFY(window && window->isVisible());
    qml_test::PumpFor(50ms);
    QCOMPARE(b.fe.quits, 0);

    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(ResultAt(spies.finished, 0), e.result);
    QVERIFY(!security.quitHeld());
    QCOMPARE(held.count(), 2);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QCOMPARE(NoticeText(notice), QString::fromLatin1(e.text));
    QCOMPARE(notice->property("caption").toString(), QString::fromLatin1(e.caption));
    qml_test::PumpFor(50ms);
    QCOMPARE(b.fe.quits, 0);
    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return b.fe.quits > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(b.fe.quits, 1);
}

// "Close now" on the held page quits while the change still runs, and a quit
// the user asks for while a change's notice is open is not held.
void QmlSecurityTests::userQuitCanLeave()
{
    qml_test::Watchdog watchdog("userQuitCanLeave");
    NoQuitOnLastWindow no_quit;
    for (const bool split : {false, true}) {
        Bench b;
        b.encrypted();
        b.fake.hold_change = true;
        b.attach(split);
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        QVERIFY(StartCall(b, spies, SecurityAdapter::ChangePassphrase) != 0);
        QQuickWindow* window = WaitWindow(host.object.get());
        QVERIFY(window);
        b.shell().requestQuit();
        QObject* close_now = Child(window, "closeNowButton");
        QVERIFY(Visible(close_now));
        QCOMPARE(b.fe.quits, 0);
        QVERIFY(Click(close_now));
        QCOMPARE(b.fe.quits, 1);
        QVERIFY(!b.fake.call_returned.load());
    }
    for (const bool split : {false, true}) {
        Bench b;
        b.encrypted();
        b.attach(split);
        Spies spies(b.security());
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(id != 0);
        QVERIFY(WaitFinished(spies.finished, id));
        QVERIFY(WaitNotice());
        b.shell().requestQuit();
        QCOMPARE(b.fe.quits, 1);
    }
}

// Once a held quit waits, or closing a notice will quit, an exit is not asked
// about, and a question that was open closes.
void QmlSecurityTests::certainQuitIsNotAsked()
{
    qml_test::Watchdog watchdog("certainQuitIsNotAsked");
    NoQuitOnLastWindow no_quit;
    // Turns the question on and asks for an exit; true when it was asked about.
    const auto ask = [](ShellAdapter& shell) {
        shell.setMacCloseRule(false);
        shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
        CloseSignals seen(shell);
        return !shell.requestExit() && seen.take() == QLatin1String("ask");
    };

    // (1) A user's quit, then a stop by the core, held by a running change.
    for (const bool core_stop : {false, true}) {
        Bench b;
        b.encrypted();
        b.fake.hold_change = true;
        b.attach(/*split=*/true);
        Spies spies(b.security());
        QVERIFY(StartCall(b, spies, SecurityAdapter::ChangePassphrase) != 0);
        QVERIFY(ask(b.shell()));
        CloseSignals seen(b.shell());
        if (core_stop) {
            b.fe.requestQuitForCoreStop();
        } else {
            b.shell().requestQuit();
        }
        QCOMPARE(seen.take(), QStringLiteral("closed"));
        QVERIFY(!b.shell().requestExit());
        QVERIFY(PumpThrough(100ms));
        QCOMPARE(seen.take(), QString());
        QVERIFY(b.security().quitHeld());
        QCOMPARE(b.fe.quits, 0);
    }

    // (2) An encryption has finished; closing its notice quits.
    {
        Bench b;
        b.attach();
        Spies spies(b.security());
        QVERIFY(ask(b.shell()));
        CloseSignals seen(b.shell());
        const quint64 id = Encrypt(b.security(), spies);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Encrypted);
        QCOMPARE(seen.take(), QStringLiteral("closed"));
        QVERIFY(b.shell().requestExit());
        QVERIFY(PumpThrough(100ms));
        QCOMPARE(seen.take(), QString());
        QCOMPARE(b.fe.quits, 1);
    }

    // (3) An encryption threw: closing its notice hands the error over instead
    // of quitting, and the next exit is asked about again.
    {
        Bench b;
        b.fake.encrypt_throw = "disk";
        b.attach();
        Spies spies(b.security());
        QVERIFY(ask(b.shell()));
        CloseSignals seen(b.shell());
        const quint64 id = Encrypt(b.security(), spies);
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Unknown);
        QCOMPARE(seen.take(), QStringLiteral("closed"));
        b.security().acknowledge(id);
        QVERIFY(qml_test::PumpUntil([] { return qml_test::g_failed.size() == 1; }, WAIT_BOUND));
        // The error came over the serial lane; a second one would too.
        QVERIFY(WaitSerialLane(b.fe));
        const auto failures = TakeFailures();
        QCOMPARE(failures.size(), std::size_t{1});
        QCOMPARE(failures.front().first, std::string("disk"));
        QCOMPARE(seen.take(), QString());
        QVERIFY(ask(b.shell()));
        QCOMPARE(b.fe.quits, 0);
    }

    // (4) A passphrase change has finished and no quit waits: closing its notice
    // does not quit, so an exit is asked about.
    {
        Bench b;
        b.encrypted();
        b.attach();
        Spies spies(b.security());
        const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(id != 0);
        QVERIFY(WaitFinished(spies.finished, id));
        QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Changed);
        QVERIFY(ask(b.shell()));
        CloseSignals seen(b.shell());
        QCOMPARE(b.fe.quits, 0);
        b.shell().answerExitConfirmation(false);
        b.security().acknowledge(id);
        QVERIFY(PumpThrough(100ms));
        QCOMPARE(b.fe.quits, 0);
        QCOMPARE(seen.take(), QStringLiteral("closed"));
    }
}

// The exit question's title and text are the Widgets front end's, translated
// with its translations.
void QmlSecurityTests::exitQuestionTexts()
{
    NoQuitOnLastWindow no_quit;
    MarkingTranslator marking({QStringLiteral("BitcoinGUI")});
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.construct();
    QVERIFY2(fe.rootObject(), "the root did not load");
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    shell.setWindowOptions(false, false, /*confirm_on_close=*/true);
    QVERIFY(QCoreApplication::installTranslator(&marking));
    qml_test::ScopeExit remove([&marking] { QCoreApplication::removeTranslator(&marking); });

    QVERIFY(!shell.requestExit());
    QObject* const question = fe.rootObject()->property("confirmExitWindow").value<QObject*>();
    QVERIFY(question);
    QCOMPARE(question->property("title").toString(), QStringLiteral("[BitcoinGUI] Close Confirmation"));
    QStringList texts;
    for (const QObject* child : question->findChildren<QObject*>()) texts << child->property("text").toString();
    // The header repeats the window's title.
    QVERIFY2(texts.contains(QStringLiteral("[BitcoinGUI] Close Confirmation")), qPrintable(texts.join(QLatin1Char('|'))));
    QVERIFY2(texts.contains(QStringLiteral("[BitcoinGUI] Exit the Gridcoin wallet?")), qPrintable(texts.join(QLatin1Char('|'))));
    QCOMPARE(Child(question, "confirmExitYes")->property("text").toString(), QStringLiteral("Yes"));
    QCOMPARE(Child(question, "confirmExitNo")->property("text").toString(), QStringLiteral("No"));
    shell.answerExitConfirmation(false);
}

// The tray's Quit while a change runs: the question first, then, after Yes, the
// change's window again and the quit that waits for the change, once and with
// no second question.
void QmlSecurityTests::trayQuitAsksThenHolds()
{
    qml_test::Watchdog watchdog("trayQuitAsksThenHolds");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    qml_test::SecurityFakeWallet& fake = FakeOf(harness);
    fake.setPassphrase("old");
    fake.setLockState(true, true, false);
    fake.hold_change = true;
    harness.options.setData(harness.options.index(OptionsModel::ConfirmOnClose), true, Qt::EditRole);
    GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&] {
        fake.releaseAll();
        fe.detachModels();
    });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    ShellAdapter& shell = fe.provider().shell();
    shell.setMacCloseRule(false);
    SecurityAdapter& security = fe.provider().security();
    Spies spies(security);
    CloseSignals seen(shell);

    // What StartCall() needs of a bench.
    struct {
        qml_test::SecurityFakeWallet& fake;
        SecurityAdapter& adapter;
        SecurityAdapter& security() { return adapter; }
    } bench{fake, security};
    const quint64 id = StartCall(bench, spies, SecurityAdapter::ChangePassphrase);
    QVERIFY(id != 0);
    const QPointer<QQuickWindow> window(WaitWindow(fe.rootObject()));
    QVERIFY(window);

    QString error;
    EvaluateIn(fe.rootObject(), QStringLiteral("trayQuit.triggered()"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(seen.take(), QStringLiteral("ask"));
    QObject* const question = fe.rootObject()->property("confirmExitWindow").value<QObject*>();
    QVERIFY(Visible(question));
    QVERIFY(!security.quitHeld());

    QVERIFY(Click(Child(question, "confirmExitYes")));
    QVERIFY(security.quitHeld());
    QVERIFY(Visible(Child(window, "heldPage")));
    QVERIFY2(qml_test::PumpUntil([&] { return window && QGuiApplication::focusWindow() == window.data(); }, WAIT_BOUND),
             "the change's window did not come back after the question");
    QCOMPARE(fe.quits, 0);

    fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QCOMPARE(fe.quits, 0);
    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return fe.quits > 0; }, WAIT_BOUND));
    QVERIFY(PumpThrough(100ms));
    QCOMPARE(fe.quits, 1);
    QCOMPARE(seen.take(), QStringLiteral("closed"));
}

void QmlSecurityTests::userQuitLeavesUnlock_data()
{
    QTest::addColumn<bool>("button");
    QTest::addColumn<bool>("cancelling");
    QTest::newRow("button") << true << false;
    QTest::newRow("tray") << false << false;
    QTest::newRow("button, while cancelling") << true << true;
    QTest::newRow("tray, while cancelling") << false << true;
}

// An unlock holds no quit: nothing about its result needs to be read.
void QmlSecurityTests::userQuitLeavesUnlock()
{
    qml_test::Watchdog watchdog("userQuitLeavesUnlock");
    NoQuitOnLastWindow no_quit;
    QFETCH(bool, button);
    QFETCH(bool, cancelling);
    Bench b;
    b.encrypted();
    b.fake.hold_unlock = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    QVERIFY(StartCall(b, spies, SecurityAdapter::UnlockStaking) != 0);
    QQuickWindow* window = WaitWindow(host.object.get());
    QVERIFY(window);
    if (cancelling) {
        QVERIFY(Click(Child(window, "cancelButton")));
        QVERIFY(security.cancelling());
    }
    if (button) {
        QObject* quit = Child(window, "quitButton");
        QVERIFY(Visible(quit) && Enabled(quit));
        QVERIFY(Click(quit));
    } else {
        b.shell().requestQuit();
    }
    QCOMPARE(b.fe.quits, 1);
    QVERIFY(!security.quitHeld());
    QVERIFY(!b.fake.call_returned.load());
    b.fe.detachModels();
    QVERIFY(!b.fake.call_returned.load());
}

void QmlSecurityTests::autounlockNote_data()
{
    QTest::addColumn<bool>("configured");
    QTest::addColumn<QString>("scope");
    QTest::addColumn<bool>("throws");
    QTest::addColumn<bool>("non_std");
    QTest::addColumn<bool>("note");
    QTest::newRow("helper") << true << QStringLiteral("helper") << false << false << true;
    QTest::newRow("helper, nothing stored") << false << QStringLiteral("helper") << false << false << false;
    QTest::newRow("machine") << true << QStringLiteral("machine") << false << false << false;
    QTest::newRow("status throws") << true << QStringLiteral("helper") << true << false << false;
    QTest::newRow("status throws, non-standard") << true << QStringLiteral("helper") << true << true << false;
}

// After a change the notice names where the autounlock helper keeps the old
// passphrase, as plain text. A status that cannot be read only drops the note.
void QmlSecurityTests::autounlockNote()
{
    qml_test::Watchdog watchdog("autounlockNote");
    NoQuitOnLastWindow no_quit;
    QFETCH(bool, configured);
    QFETCH(QString, scope);
    QFETCH(bool, throws);
    QFETCH(bool, non_std);
    QFETCH(bool, note);
    const QString location = QStringLiteral("/etc/<b>grc</b>/secret");
    Bench b;
    b.encrypted();
    b.fake.autounlock_status.supported = true;
    b.fake.autounlock_status.configured = configured;
    b.fake.autounlock_status.scope = scope.toStdString();
    b.fake.autounlock_status.location = location.toStdString();
    b.fake.autounlock_throw = throws;
    b.fake.throw_non_std = non_std;
    b.attach();
    Spies spies(b.security());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
    QVERIFY(id != 0);
    QVERIFY(WaitFinished(spies.finished, id));
    // A second read would be a job of its own.
    b.worker->Drain();
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Changed);
    QCOMPARE(b.fake.autounlock_calls.load(), 1);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QObject* plain = Child(notice, "noticePlainText");
    QVERIFY(Visible(plain));
    QCOMPARE(plain->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QString expected = QStringLiteral("Wallet passphrase was successfully changed.");
    if (note) expected += QStringLiteral("\n\nAutounlock for staking still has the old passphrase, in %1. Encrypt the new passphrase into it before the core next starts, or the wallet stays locked.").arg(location);
    QCOMPARE(Text(plain), expected);
}

void QmlSecurityTests::passphraseWindowShowsItsTexts_data()
{
    QTest::addColumn<int>("op");
    QTest::newRow("encrypt") << int(SecurityAdapter::Encrypt);
    QTest::newRow("change") << int(SecurityAdapter::ChangePassphrase);
    QTest::newRow("unlock") << int(SecurityAdapter::UnlockStaking);
}

// Every text the passphrase window shows for each request, and with it which
// fields the request has. The window while it cancels is cancelThenRefusal's,
// and after the confirmation's Yes quitHeldBeforeEncryptionNotice's.
void QmlSecurityTests::passphraseWindowShowsItsTexts()
{
    qml_test::Watchdog watchdog("passphraseWindowShowsItsTexts");
    NoQuitOnLastWindow no_quit;
    QFETCH(int, op);
    const bool encrypt = op == SecurityAdapter::Encrypt;
    const bool change = op == SecurityAdapter::ChangePassphrase;
    MarkingTranslator marking({QStringLiteral("AskPassphraseDialog"), QStringLiteral("OptionsDialog")});
    QCoreApplication::installTranslator(&marking);
    qml_test::ScopeExit remove([&marking] { QCoreApplication::removeTranslator(&marking); });

    Bench b;
    if (!encrypt) b.encrypted();
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = encrypt ? security.requestEncrypt()
                       : change ? security.requestChangePassphrase()
                                : security.requestStakingUnlock();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QQuickWindow* window = WaitWindow(host.object.get());
    QVERIFY(window);
    QObject* old_field = Child(window, "oldField");
    QObject* new_field = Child(window, "newField");
    QObject* repeat_field = Child(window, "repeatField");
    QObject* staking_box = Child(window, "stakingBox");
    QObject* busy = Child(window, "busyIndicator");
    QVERIFY(old_field && new_field && repeat_field && staking_box && busy);

    // The fields: which there are, and which one takes the first key.
    QCOMPARE(Visible(old_field), !encrypt);
    QCOMPARE(Visible(new_field), encrypt || change);
    QCOMPARE(Visible(repeat_field), encrypt || change);
    QCOMPARE(Visible(staking_box), !encrypt && !change);
    QVERIFY((encrypt ? new_field : old_field)->property("focus").toBool());

    const QString title = encrypt ? Ask("Encrypt wallet") : change ? Ask("Change passphrase") : Ask("Unlock wallet");
    const QStringList form = encrypt
        ? QStringList{title,
                      Ask("Enter the new passphrase to the wallet.<br/>Please use a passphrase of <b>ten or more random characters</b>, or <b>eight or more words</b>."),
                      Ask("New passphrase"), Ask("Repeat new passphrase")}
        : change
        ? QStringList{title, Ask("Enter the old and new passphrase to the wallet."), Ask("Enter passphrase"),
                      Ask("New passphrase"), Ask("Repeat new passphrase")}
        : QStringList{title, Ask("Enter your wallet passphrase to unlock the wallet. It stays unlocked until you lock it again."),
                      Ask("Enter passphrase"), Ask("For staking only")};
    const QString action = encrypt ? QStringLiteral("Encrypt") : change ? QStringLiteral("Save") : QStringLiteral("Unlock");
    const QStringList buttons{action, MARKED_CANCEL};
    QCOMPARE(window->title(), title);
    QCOMPARE(ShownTexts(window), form + buttons);
    QVERIFY(!busy->property("running").toBool());

    // Caps Lock, on and off again.
    QVERIFY(PressActive(window, Qt::Key_CapsLock));
    QCOMPARE(ShownTexts(window), form + QStringList{Ask("Warning: The Caps Lock key is on!")} + buttons);
    Press(window, Qt::Key_CapsLock);
    QCOMPARE(ShownTexts(window), form + buttons);

    // The confirmation of another request is not this window's.
    emit security.encryptConfirmationRequested(id + 1);
    QCOMPARE(window->title(), title);
    QCOMPARE(ShownTexts(window), form + buttons);

    // Each failure. One of another request changes nothing.
    const char* const nul_change = "The old passphrase entered for the wallet decryption is incorrect. It contains a null character (ie - a zero byte). If the passphrase was set with a version of this software prior to 5.4.6, please try again with only the characters up to \xe2\x80\x94 but not including \xe2\x80\x94 the first null character.";
    const char* const nul_unlock = "The passphrase entered for the wallet decryption is incorrect. It contains a null character (ie - a zero byte). If the passphrase was set with a version of this software prior to 5.4.6, please try again with only the characters up to \xe2\x80\x94 but not including \xe2\x80\x94 the first null character. If this is successful, please set a new passphrase to avoid this issue in the future.";
    const std::vector<std::pair<Failure, QString>> failures{
        {SecurityAdapter::Empty, QStringLiteral("Enter a passphrase.")},
        {SecurityAdapter::Mismatch, Ask("The supplied passphrases do not match.")},
        {SecurityAdapter::WrongPassphraseNul, Ask(change ? nul_change : nul_unlock)},
        {SecurityAdapter::WrongPassphrase, Ask("The passphrase entered for the wallet decryption was incorrect.")},
    };
    for (const auto& [failure, text] : failures) {
        emit security.passphraseFailed(id, failure);
        QCOMPARE(ShownTexts(window), form + QStringList{text} + buttons);
        emit security.passphraseFailed(id + 1, failure == SecurityAdapter::Empty ? SecurityAdapter::Mismatch : SecurityAdapter::Empty);
        QCOMPARE(ShownTexts(window), form + QStringList{text} + buttons);
    }

    // A passphrase the wallet refuses gives the form back, with the reason.
    if (!encrypt) {
        const int refused = spies.failed.count();
        for (QObject* field : {old_field, new_field, repeat_field}) field->setProperty("text", QStringLiteral("wrong"));
        QVERIFY(Click(Child(window, "okButton")));
        QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == refused + 1; }, WAIT_BOUND));
        QCOMPARE(ShownTexts(window), form + QStringList{Ask("The passphrase entered for the wallet decryption was incorrect.")} + buttons);
        QVERIFY(!busy->property("running").toBool());
        for (QObject* control : {old_field, new_field, repeat_field, staking_box}) QVERIFY2(Enabled(control), qPrintable(control->objectName()));
        b.fake.call_entered = false;
        b.fake.hold_change = true;
        b.fake.hold_unlock = true;
    }

    // The answer takes the failure away. An encryption asks for its
    // confirmation; the two calls say what runs, and leave Cancel and the way
    // out.
    for (QObject* field : {old_field, new_field, repeat_field}) field->setProperty("text", QStringLiteral("old"));
    QVERIFY(Click(Child(window, "okButton")));
    if (encrypt) {
        QCOMPARE(window->title(), Ask("Confirm wallet encryption"));
        QCOMPARE(ShownTexts(window),
                 (QStringList{Ask("Confirm wallet encryption"),
                              Ask("Warning: If you encrypt your wallet and lose your passphrase, you will <b>LOSE ALL OF YOUR COINS</b>!") +
                                  QStringLiteral("<br><br>") + Ask("Are you sure you wish to encrypt your wallet?"),
                              QStringLiteral("Yes"), MARKED_CANCEL}));
        QVERIFY(security.cancel(id));
        return;
    }
    QVERIFY(qml_test::PumpUntil([&] { return b.fake.call_entered.load(); }, WAIT_BOUND));
    const QStringList running{change ? Ask("Changing the passphrase...") : Ask("Checking the passphrase..."), QStringLiteral("Quit Gridcoin")};
    QCOMPARE(ShownTexts(window), form + running + buttons);
    QVERIFY(busy->property("running").toBool());
    for (QObject* control : {old_field, new_field, repeat_field, staking_box}) QVERIFY2(!Enabled(control), qPrintable(control->objectName()));
    // The action's button is disabled by the call, not only by empty fields.
    for (QObject* field : {old_field, new_field, repeat_field}) field->setProperty("text", QStringLiteral("x"));
    QVERIFY(!Enabled(Child(window, "okButton")));
    if (!change) return;
    QVERIFY(!b.fe.requestUserQuit());
    QCOMPARE(ShownTexts(window),
             (QStringList{title, QStringLiteral("Gridcoin closes when the core has answered. The passphrase may already be changed."),
                          QStringLiteral("Close now")}));
}

// Each field hides what is typed and is needed for the answer, Return and Enter
// answer in each field of the change, and the confirmation's Cancel has the
// focus and takes a click and both keys.
void QmlSecurityTests::passphraseFieldsAndKeys()
{
    qml_test::Watchdog watchdog("passphraseFieldsAndKeys");
    NoQuitOnLastWindow no_quit;
    const Qt::Key keys[] = {Qt::Key_Return, Qt::Key_Enter};
    struct Prompt {
        SecurityAdapter::Op op;
        std::vector<const char*> fields;
    };
    const Prompt prompts[] = {
        {SecurityAdapter::Encrypt, {"newField", "repeatField"}},
        {SecurityAdapter::ChangePassphrase, {"oldField", "newField", "repeatField"}},
        {SecurityAdapter::UnlockStaking, {"oldField"}},
    };
    for (const Prompt& prompt : prompts) {
        Bench b;
        const bool encrypt = prompt.op == SecurityAdapter::Encrypt;
        if (!encrypt) b.encrypted();
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = encrypt ? security.requestEncrypt()
                           : prompt.op == SecurityAdapter::ChangePassphrase ? security.requestChangePassphrase()
                                                                           : security.requestStakingUnlock();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QQuickWindow* window = WaitWindow(host.object.get());
        QVERIFY(window);
        QObject* ok = Child(window, "okButton");
        QVERIFY(ok);
        for (const char* name : prompt.fields) {
            QObject* field = Child(window, name);
            QVERIFY(field);
            QString error;
            const QString attributes = QStringLiteral(
                "%1.echoMode === TextInput.Password && %1.maximumLength === 1024 && "
                "%1.inputMethodHints === (Qt.ImhSensitiveData | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase)").arg(QLatin1String(name));
            QVERIFY2(EvaluateIn(field, attributes, error).toBool(), qPrintable(QLatin1String(name) + QStringLiteral(" ") + error));
            // All filled, then all but this one.
            for (const char* other : prompt.fields) Child(window, other)->setProperty("text", QStringLiteral("x"));
            QVERIFY2(Enabled(ok), name);
            field->setProperty("text", QString());
            QVERIFY2(!Enabled(ok), name);
        }
        if (encrypt) {
            // The button sends the repeat too.
            Child(window, "newField")->setProperty("text", QStringLiteral("x"));
            Child(window, "repeatField")->setProperty("text", QStringLiteral("y"));
            QVERIFY(Click(ok));
            QCOMPARE(spies.failed.count(), 1);
            QCOMPARE(FailureAt(spies.failed, 0), SecurityAdapter::Mismatch);
            QCOMPARE(spies.confirm.count(), 0);
        }
        if (prompt.op != SecurityAdapter::ChangePassphrase) {
            QVERIFY(security.cancel(id));
            continue;
        }

        // The two new ones differ, so an answer calls nothing. The mismatch
        // shows also that the repeat is sent.
        for (const char* name : prompt.fields) {
            for (const Qt::Key key : keys) {
                const int failed = spies.failed.count();
                Child(window, "oldField")->setProperty("text", QStringLiteral("old"));
                Child(window, "newField")->setProperty("text", QStringLiteral("x"));
                Child(window, "repeatField")->setProperty("text", QStringLiteral("y"));
                QVERIFY(QMetaObject::invokeMethod(Child(window, name), "forceActiveFocus"));
                QVERIFY(PressActive(window, key));
                QVERIFY2(spies.failed.count() == failed + 1, name);
                QCOMPARE(FailureAt(spies.failed, failed), SecurityAdapter::Mismatch);
                for (const char* other : prompt.fields) QCOMPARE(Text(Child(window, other)), QString());
            }
        }
        b.worker->Drain();
        QCOMPARE(b.fake.change_calls.load(), 0);
        QVERIFY(security.cancel(id));
    }

    for (const Qt::Key key : {Qt::Key_unknown, keys[0], keys[1]}) {
        Bench b;
        b.attach();
        SecurityAdapter& security = b.security();
        Spies spies(security);
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = security.requestEncrypt();
        QVERIFY(WaitPrompt(spies.requested, 1));
        QQuickWindow* window = WaitWindow(host.object.get());
        QVERIFY(window);
        QVERIFY(security.answerEncrypt(id, QStringLiteral("x"), QStringLiteral("x")));
        QObject* cancel = Child(window, "confirmCancelButton");
        QVERIFY(cancel);
        QVERIFY(cancel->property("focus").toBool());
        QVERIFY(key == Qt::Key_unknown ? Click(cancel) : PressActive(window, key));
        QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::Cancelled), 1);
        QCOMPARE(b.fake.encrypt_calls.load(), 0);
    }
}

// What each result shows, when no passphrase window is open: the caption, the
// message, styled or plain, and whether the notice is modal. The others show
// nothing. Return, Enter and Escape close a notice.
void QmlSecurityTests::noticePerResult()
{
    qml_test::Watchdog watchdog("noticePerResult");
    NoQuitOnLastWindow no_quit;
    MarkingTranslator marking({QStringLiteral("AskPassphraseDialog"), QStringLiteral("OptionsDialog"), QStringLiteral("SendCoinsDialog")});
    QCoreApplication::installTranslator(&marking);
    qml_test::ScopeExit remove([&marking] { QCoreApplication::removeTranslator(&marking); });
    Bench b;
    b.attach();
    SecurityAdapter& security = b.security();
    Host host(b.fe);
    QVERIFY(host.object);

    const QString message = QStringLiteral("<b>said</b>");
    const QString busy = QStringLiteral("[SendCoinsDialog] Another wallet operation is in progress. Please try again when it has finished.");
    struct Shown {
        Result result;
        QString caption;
        QString text;
        bool plain;
        bool modal;
    };
    const Shown shown[] = {
        {SecurityAdapter::Encrypted, Ask("Wallet encrypted"), message, false, true},
        {SecurityAdapter::Changed, Ask("Wallet encrypted"), message, true, true},
        {SecurityAdapter::NotChanged, Ask("Passphrase change failed"), message, false, true},
        {SecurityAdapter::Unknown, Ask("Wallet unlock failed"), message, false, true},
        {SecurityAdapter::Busy, QStringLiteral("Wallet busy"), busy, false, false},
    };
    for (const Shown& s : shown) {
        emit security.finished(77, s.result, message);
        QWindow* notice = WaitNotice();
        QVERIFY2(notice, qPrintable(s.caption));
        QCOMPARE(notice->title(), s.caption);
        QCOMPARE(ShownTexts(notice), (QStringList{s.caption, s.text, MARKED_OK}));
        QCOMPARE(Visible(Child(notice, "noticePlainText")), s.plain);
        QCOMPARE(Visible(Child(notice, "noticeText")), !s.plain);
        QString error;
        const QString formats = QStringLiteral("noticeText.textFormat === Text.StyledText && plainText.textFormat === Text.PlainText");
        QVERIFY2(EvaluateIn(Child(notice, "noticeText"), formats, error).toBool(), qPrintable(error));
        QCOMPARE(notice->modality(), s.modal ? Qt::ApplicationModal : Qt::NonModal);
        QVERIFY(Dismiss(notice));
    }
    for (const Result result : {SecurityAdapter::Failed, SecurityAdapter::Locked, SecurityAdapter::Unlocked,
                                SecurityAdapter::Cancelled, SecurityAdapter::NotApplicable, SecurityAdapter::NotReady}) {
        emit security.finished(77, result, message);
        qml_test::PumpFor(50ms);
        QVERIFY2(Notices().empty(), qPrintable(QString::number(int(result))));
    }
    for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Escape}) {
        emit security.finished(77, SecurityAdapter::Busy, QString());
        QWindow* notice = WaitNotice();
        QVERIFY(notice);
        QVERIFY(PressActive(notice, key));
        QVERIFY2(qml_test::PumpUntil([] { return Notices().empty(); }, WAIT_BOUND), qPrintable(QString::number(int(key), 16)));
    }
    QCOMPARE(b.fe.quits, 0);
}

// In each state of the wallet the Lock button does what its label says, and so
// does Alt+7, except for an unencrypted wallet, where it does nothing. The
// Settings menu offers what applies, and each item asks for what it says.
void QmlSecurityTests::menusFollowTheState()
{
    qml_test::Watchdog watchdog("menusFollowTheState");
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    qml_test::SecurityFakeWallet& fake = FakeOf(harness);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    qt_test::FakeLatch read_latch;
    fake.m_read_latch = &read_latch;
    qml_test::ScopeExit open_latch([&] {
        read_latch.open = true;
        fake.m_read_latch = nullptr;
    });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SecurityAdapter& security = fe.provider().security();
    QSignalSpy requested(&security, &SecurityAdapter::passphraseRequested);
    QQuickWindow* main = MainWindow(fe);
    QVERIFY(main);
    QObject* lock_button = main->findChild<QObject*>(QStringLiteral("lockButton"));
    QVERIFY(lock_button);

    // The Settings menu of macOS's menu bar, which the offscreen platform does
    // not show.
    QVERIFY(fe.rootObject()->setProperty("nativeMenuBar", true));
    const auto setting = [&fe](int index) {
        QString error;
        return EvaluateIn(fe.rootObject(), QStringLiteral("nativeMenuBarLoader.item.menus[1].items[%1]").arg(index), error).value<QObject*>();
    };
    const QString encrypt = QStringLiteral("&Encrypt Wallet...");
    const QString change = QStringLiteral("&Change Passphrase...");
    const QString unlock = QStringLiteral("&Unlock Wallet...");
    const QString lock = QStringLiteral("&Lock Wallet");
    const QStringList settings{encrypt, change, unlock, lock};
    for (int i = 0; i < settings.size(); ++i) QCOMPARE(Text(setting(i)), settings.at(i));

    // Until the state is known nothing is offered.
    QVERIFY(!Enabled(lock_button));
    QVERIFY(!Enabled(setting(0)));
    QVERIFY(!Enabled(setting(1)));
    QVERIFY(!Visible(setting(2)));
    QVERIFY(!Visible(setting(3)));
    read_latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return Enabled(lock_button); }, WAIT_BOUND));

    struct State {
        WalletModel::EncryptionStatus status;
        bool crypted;
        bool locked;
        bool staking_only;
        QStringList actions; //!< What the Settings menu offers.
        QString button;      //!< What a click on the Lock button does.
        QString key;         //!< What Alt+7 does.
    };
    const State states[] = {
        {WalletModel::Unencrypted, false, false, false, {encrypt}, encrypt, QString()},
        {WalletModel::Locked, true, true, false, {unlock, change}, unlock, unlock},
        {WalletModel::Unlocked, true, false, false, {lock, change}, lock, lock},
        {WalletModel::UnlockedForStakingOnly, true, false, true, {lock, change}, lock, lock},
    };
    for (const State& state : states) {
        // Runs `act` and checks that it asked for `action` and nothing else.
        const auto asks = [&](const QString& action, const std::function<bool()>& act) {
            fake.setLockState(state.crypted, state.locked, state.staking_only);
            const int prompts = requested.count();
            const int locks = fake.lockCalls();
            QVERIFY(act());
            if (action.isEmpty() || action == lock) {
                const int more = action.isEmpty() ? 0 : 1;
                QVERIFY2(qml_test::PumpUntil([&] { return fake.lockCalls() == locks + more; }, WAIT_BOUND), qPrintable(action));
                // First what `act` posted on the serial lane, then what its
                // delivery asks for.
                QVERIFY(WaitSerialLane(fe));
                QVERIFY(WaitSerialLane(fe));
                QCOMPARE(fake.lockCalls(), locks + more);
                QCOMPARE(requested.count(), prompts);
                return;
            }
            QVERIFY2(WaitPrompt(requested, prompts + 1), qPrintable(action));
            QCOMPARE(OpAt(requested, prompts), action == encrypt ? SecurityAdapter::Encrypt
                                               : action == change ? SecurityAdapter::ChangePassphrase
                                                                  : SecurityAdapter::UnlockStaking);
            QVERIFY(WaitSerialLane(fe));
            QCOMPARE(fake.lockCalls(), locks);
            QCOMPARE(requested.count(), prompts + 1);
            QVERIFY(security.cancel(IdAt(requested, prompts)));
            QVERIFY(qml_test::PumpUntil([&] {
                QQuickWindow* window = PassphraseWindow(fe.rootObject());
                return !window || !window->isVisible();
            }, WAIT_BOUND));
        };
        const auto trigger = [](QObject* item) { return item && QMetaObject::invokeMethod(item, "triggered"); };

        emit harness.wallet_model.encryptionStatusChanged(state.status);
        QVERIFY(qml_test::PumpUntil([&] { return Enabled(setting(1)) == state.crypted && Visible(setting(2)) == state.locked; }, WAIT_BOUND));
        asks(state.button, [&] { return Click(lock_button); });
        if (QTest::currentTestFailed()) return;

        QCOMPARE(Enabled(setting(0)), !state.crypted);
        QCOMPARE(Enabled(setting(1)), state.crypted);
        QCOMPARE(Visible(setting(2)), state.locked);
        QCOMPARE(Visible(setting(3)), state.crypted && !state.locked);
        for (int i = 0; i < settings.size(); ++i) {
            if (!state.actions.contains(settings.at(i))) continue;
            asks(settings.at(i), [&] { return trigger(setting(i)); });
            if (QTest::currentTestFailed()) return;
        }

        asks(state.key, [&] { return PressActive(main, Qt::Key_7, Qt::AltModifier); });
        if (QTest::currentTestFailed()) return;
    }
}

void QmlSecurityTests::qmlQuitWaitsForChange_data()
{
    QTest::addColumn<QString>("quit");
    for (const char* quit : {"trayQuit.triggered()", "Qt.quit()", "Qt.exit(3)"}) QTest::newRow(quit) << QString::fromLatin1(quit);
}

// The tray's Quit, and any other quit QML asks the engine for, is the user's:
// it waits for a running change and is made when the notice is closed.
void QmlSecurityTests::qmlQuitWaitsForChange()
{
    qml_test::Watchdog watchdog("qmlQuitWaitsForChange");
    NoQuitOnLastWindow no_quit;
    QFETCH(QString, quit);
    qml_test::ModelHarness harness(std::make_unique<qml_test::SecurityFakeWallet>());
    qml_test::ScopeExit reap(ReapPool);
    GuiIpcWorker worker(GuiIpcWorker::Role::Modal);
    qml_test::SecurityFakeWallet& fake = FakeOf(harness);
    fake.setPassphrase("old");
    fake.setLockState(true, true, false);
    fake.hold_change = true;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&] {
        fake.releaseAll();
        fe.detachModels();
    });
    QVERIFY2(Preamble(fe, harness), "the root did not load");
    SecurityAdapter& security = fe.provider().security();
    Spies spies(security);
    const quint64 id = security.requestChangePassphrase();
    QVERIFY(WaitPrompt(spies.requested, 1));
    QVERIFY(security.answerChangePassphrase(id, QStringLiteral("old"), QStringLiteral("new"), QStringLiteral("new")));
    QVERIFY(qml_test::PumpUntil([&] { return fake.call_entered.load(); }, WAIT_BOUND));

    QString error;
    EvaluateIn(fe.rootObject(), quit, error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(qml_test::PumpUntil([&] { return security.quitHeld(); }, WAIT_BOUND));
    qml_test::PumpFor(50ms);
    QCOMPARE(fe.quits, 0);

    fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, id));
    QCOMPARE(LastResult(spies.finished, id), SecurityAdapter::Changed);
    QWindow* notice = WaitNotice();
    QVERIFY(notice);
    QCOMPARE(fe.quits, 0);
    QVERIFY(Dismiss(notice));
    QVERIFY(qml_test::PumpUntil([&] { return fe.quits > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(fe.quits, 1);
}

// Two changes overlap: closing the first one's notice makes no remembered quit
// while the second change or its notice still holds it. The quit is made once,
// also when another change ends after it.
void QmlSecurityTests::quitWaitsForEveryEnding()
{
    qml_test::Watchdog watchdog("quitWaitsForEveryEnding");
    Bench b;
    b.encrypted();
    b.attach(/*split=*/true);
    SecurityAdapter& security = b.security();
    Spies spies(security);
    const quint64 first = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
    QVERIFY(first != 0);
    QVERIFY(WaitFinished(spies.finished, first));
    QCOMPARE(LastResult(spies.finished, first), SecurityAdapter::Changed);

    // The finished change has given the latch back, so the next one starts. Its
    // first answer is refused; the core stops while the second one runs, whose
    // end is waited for.
    const quint64 second = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QStringLiteral("wrong"));
    QVERIFY(second != 0);
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 1; }, WAIT_BOUND));
    b.fake.hold_change = true;
    b.fake.call_entered = false;
    QVERIFY(security.answerChangePassphrase(second, QStringLiteral("new"), QStringLiteral("new"), QStringLiteral("new")));
    QVERIFY(qml_test::PumpUntil([&] { return b.fake.call_entered.load(); }, WAIT_BOUND));
    b.fe.requestQuitForCoreStop();
    QCOMPARE(b.fe.quits, 0);
    QCOMPARE(CountFor(spies.finished, second), 0);
    security.acknowledge(first);
    QCOMPARE(b.fe.quits, 0);
    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, second));
    QCOMPARE(LastResult(spies.finished, second), SecurityAdapter::Changed);
    QCOMPARE(b.fe.quits, 0);

    // A refused unlock meanwhile waits for another answer: the quit that is
    // remembered ends a refused change only.
    const quint64 unlock = StartCall(b, spies, SecurityAdapter::UnlockStaking, QStringLiteral("wrong"));
    QVERIFY(unlock != 0);
    QVERIFY(qml_test::PumpUntil([&] { return spies.failed.count() == 2; }, WAIT_BOUND));
    QCOMPARE(CountFor(spies.finished, unlock), 0);
    QVERIFY(security.cancel(unlock));

    security.acknowledge(second);
    QCOMPARE(b.fe.quits, 1);
    const quint64 third = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QStringLiteral("new"));
    QVERIFY(third != 0);
    QVERIFY(WaitFinished(spies.finished, third));
    security.acknowledge(third);
    QCOMPARE(b.fe.quits, 1);

    // Two endings whose notices are both open: the first closing makes no quit,
    // the last one does.
    const quint64 fourth = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QStringLiteral("new"));
    QVERIFY(fourth != 0);
    QVERIFY(WaitFinished(spies.finished, fourth));
    const quint64 fifth = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QStringLiteral("new"));
    QVERIFY(fifth != 0);
    QVERIFY(WaitFinished(spies.finished, fifth));
    b.fe.requestQuitForCoreStop();
    security.acknowledge(fourth);
    QCOMPARE(b.fe.quits, 1);
    security.acknowledge(fifth);
    QCOMPARE(b.fe.quits, 2);

    // An encryption that waits for its list of old backups while a change's
    // notice is open. The program cannot reach this state.
    const quint64 sixth = StartCall(b, spies, SecurityAdapter::ChangePassphrase, QStringLiteral("new"));
    QVERIFY(sixth != 0);
    QVERIFY(WaitFinished(spies.finished, sixth));
    b.fake.setLockState(false, false, false);
    b.fake.call_latch.open = false;
    b.fake.hold_old_backups = true;
    const quint64 encryption = ConfirmEncryption(security, spies);
    QVERIFY(encryption != 0);
    b.fe.requestQuitForCoreStop();
    security.acknowledge(sixth);
    QVERIFY(security.encrypting());
    QCOMPARE(b.fe.quits, 2);
    b.fake.releaseAll();
    QVERIFY(WaitFinished(spies.finished, encryption));
    QCOMPARE(b.fe.quits, 2);
    security.acknowledge(encryption);
    QCOMPARE(b.fe.quits, 3);
}

// The lock-state read of a request that was cancelled meanwhile opens no
// prompt, and the request opened after it goes by its own read. The earlier id
// cancels nothing.
void QmlSecurityTests::cancelledRequestDeliversNothing()
{
    qml_test::Watchdog watchdog("cancelledRequestDeliversNothing");
    qt_test::FakeLatch read_latch;
    Bench b;
    qml_test::ScopeExit open_latch([&] {
        read_latch.open = true;
        b.fake.m_read_latch = nullptr;
    });
    b.encrypted();
    b.fake.m_read_latch = &read_latch;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);

    // The first read finds the wallet locked, the second one unlocked: only the
    // cancelled request's would open a prompt.
    interfaces::WalletLockState unlocked{};
    unlocked.crypted = true;
    b.fake.flipAfterNextRead(unlocked);
    const quint64 old_id = security.requestStakingUnlock();
    QVERIFY(security.cancel(old_id));
    QCOMPARE(CountResult(spies.finished, old_id, SecurityAdapter::Cancelled), 1);
    const quint64 id = security.requestStakingUnlock();
    QVERIFY(!security.cancel(old_id));
    QVERIFY(security.busy());

    read_latch.open = true;
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(spies.requested.count(), 0);
    QCOMPARE(CountResult(spies.finished, id, SecurityAdapter::NotApplicable), 1);
    QCOMPARE(CountFor(spies.finished, old_id), 1);

    // The same with no request open when the read arrives.
    b.encrypted();
    read_latch.open = false;
    const quint64 last = security.requestStakingUnlock();
    QVERIFY(security.cancel(last));
    read_latch.open = true;
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(spies.requested.count(), 0);
    QCOMPARE(CountFor(spies.finished, last), 1);
    QCOMPARE(spies.failed.count(), 0);

    // Such a read opens the prompt of a request that is still open.
    const quint64 current = security.requestStakingUnlock();
    QVERIFY(WaitSerialLane(b.fe));
    QCOMPARE(CountFor(spies.requested, current), 1);
    QVERIFY(security.cancel(current));
}

// The front end detached from inside the encryption's call, which then returns
// false or throws: the request is no longer open, so nothing is finished and no
// notice is owed. A call that succeeds is not covered: the program detaches only
// after the event loop has returned, and this call has ended by then.
void QmlSecurityTests::detachDuringEncryptionDeliversNothing()
{
    qml_test::Watchdog watchdog("detachDuringEncryptionDeliversNothing");
    Bench b;
    b.fake.encrypt_result = false;
    b.fake.during_encrypt = [&b] { b.fe.detachModels(); };
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    QSignalSpy busy(&security, &SecurityAdapter::busyChanged);
    QVERIFY(ConfirmEncryption(security, spies) != 0);
    QCOMPARE(b.fake.encrypt_calls.load(), 1);
    qml_test::PumpFor(100ms);
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(spies.failed.count(), 0);
    QCOMPARE(spies.requested.count(), 1);
    QCOMPARE(busy.count(), 1);
    QVERIFY(!security.busy());
    QVERIFY(!b.latch().busy());

    // After a throw a notice's closing would quit.
    Bench thrown;
    thrown.fake.encrypt_throw = "disk";
    thrown.fake.during_encrypt = [&thrown] { thrown.fe.detachModels(); };
    thrown.attach();
    Spies after(thrown.security());
    const quint64 id = ConfirmEncryption(thrown.security(), after);
    QVERIFY(id != 0);
    qml_test::PumpFor(100ms);
    QCOMPARE(after.finished.count(), 0);
    QCOMPARE(after.failed.count(), 0);
    QCOMPARE(after.requested.count(), 1);
    thrown.security().acknowledge(id);
    QCOMPARE(thrown.fe.quits, 0);
}

// A change's result that was queued before the detach and arrives after it is
// dropped. Neither it nor the detach signals the end of the call or the request.
void QmlSecurityTests::detachDropsAQueuedResult()
{
    qml_test::Watchdog watchdog("detachDropsAQueuedResult");
    LogCapture capture;
    Bench b;
    b.encrypted();
    b.fake.hold_change = true;
    b.attach();
    SecurityAdapter& security = b.security();
    Spies spies(security);
    QSignalSpy busy(&security, &SecurityAdapter::busyChanged);
    QVERIFY(StartCall(b, spies, SecurityAdapter::ChangePassphrase) != 0);
    b.fake.releaseAll();
    // The job has ended and queued its result; no event is processed here.
    b.worker->Drain();
    QVERIFY(b.fake.call_returned.load());
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(spies.in_flight.count(), 1);
    QCOMPARE(busy.count(), 1);
    b.fe.detachModels();
    QVERIFY(qml_test::PumpUntil([&] { return capture.count("Security: result for request") > 0; }, WAIT_BOUND));
    qml_test::PumpFor(100ms);
    QCOMPARE(capture.count("Security: result for request"), 1);
    QCOMPARE(spies.in_flight.count(), 1);
    QCOMPARE(busy.count(), 1);
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(spies.failed.count(), 0);
    QCOMPARE(spies.requested.count(), 1);
    QCOMPARE(b.fe.quits, 0);
}

// With the function for the user's quit taken away again, the shell asks the
// front end.
void QmlSecurityTests::quitWithNoUserQuitSet()
{
    qml_test::Watchdog watchdog("quitWithNoUserQuitSet");
    Bench b;
    b.shell().setTrayAvailableProbe([] { return false; });
    b.shell().setUserQuit([] { return false; });
    QVERIFY(!b.shell().requestClose());
    QCOMPARE(b.fe.quits, 0);
    b.shell().setUserQuit({});
    QVERIFY(b.shell().requestClose());
    QCOMPARE(b.fe.quits, 1);
    b.shell().requestQuit();
    QCOMPARE(b.fe.quits, 2);
}

// The adapter without a function for the end of a hold, and without one that
// recognises a lost connection: a notice still closes, and an error is an
// error like any other.
void QmlSecurityTests::unsetFunctionsAreAllowed()
{
    // One watchdog for each leg: a wait for an error thrown on another thread can
    // last long on a loaded machine, and there are several.
    {
        qml_test::Watchdog watchdog("unsetFunctionsAreAllowed");
        Bench b;
        b.encrypted();
        b.attach();
        SecurityAdapter& security = b.security();
        security.setHoldEnded({});
        Spies spies(security);
        const quint64 id = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(id != 0);
        QVERIFY(WaitFinished(spies.finished, id));
        QVERIFY_THROWS_NO_EXCEPTION(security.acknowledge(id));
        QCOMPARE(b.fe.quits, 0);
    }
    {
        qml_test::Watchdog watchdog("unsetFunctionsAreAllowed");
        Bench b;
        b.encrypted();
        SecurityAdapter& security = b.security();
        security.attach(b.wallet_ptr, b.fe.callRunner(), b.latch(), {});
        Spies spies(security);
        b.fake.setThrow(Method::GetLockState, qt_test::ScriptedWallet::ThrowKind::Runtime, DISCONNECT);
        const quint64 read = security.requestStakingUnlock();
        QVERIFY(WaitFinished(spies.finished, read));
        QCOMPARE(LastResult(spies.finished, read), SecurityAdapter::Failed);
    }
    {
        qml_test::Watchdog watchdog("unsetFunctionsAreAllowed");
        Bench b;
        b.encrypted();
        SecurityAdapter& security = b.security();
        security.attach(b.wallet_ptr, b.fe.callRunner(), b.latch(), {});
        Spies spies(security);
        b.fake.setThrow(Method::LockWallet, qt_test::ScriptedWallet::ThrowKind::Runtime, DISCONNECT);
        const quint64 lock = security.lock();
        QVERIFY(WaitFinished(spies.finished, lock));
        QCOMPARE(LastResult(spies.finished, lock), SecurityAdapter::Failed);
        b.fake.setChangeThrow(DISCONNECT);
        const quint64 change = StartCall(b, spies, SecurityAdapter::ChangePassphrase);
        QVERIFY(change != 0);
        QVERIFY(WaitFinished(spies.finished, change));
        QCOMPARE(LastResult(spies.finished, change), SecurityAdapter::Unknown);
        QVERIFY(MessageAt(spies.finished, spies.finished.count() - 1).contains(QLatin1String("Try the old passphrase first")));
        security.acknowledge(change);
        QCOMPARE(b.fe.quits, 0);
    }
    {
        qml_test::Watchdog watchdog("unsetFunctionsAreAllowed");
        Bench b;
        b.fake.encrypt_throw = "disk";
        b.attach();
        SecurityAdapter& security = b.security();
        security.setHoldEnded({});
        Spies spies(security);
        const quint64 id = ConfirmEncryption(security, spies);
        QVERIFY(id != 0);
        QVERIFY_THROWS_NO_EXCEPTION(security.acknowledge(id));
        QVERIFY(qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, WAIT_BOUND));
        QCOMPARE(TakeFailures().size(), std::size_t{1});
    }
}
