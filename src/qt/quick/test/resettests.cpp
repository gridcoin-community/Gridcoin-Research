// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "resettests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "securityfakes.h"
#include "windowtestutil.h"

#include <interfaces/wallet.h>
#include <qt/guifrontend.h>
#include <qt/guiipcinfo.h>
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/securityadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletbackup.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>

#include <QCoreApplication>
#include <QEvent>
#include <QList>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QUrl>
#include <QVariant>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>

//!
//! \file resettests.cpp
//! \brief The question before the blockchain data is deleted. The data is
//! deleted at exit when fResetBlockchainRequest is set, and nothing clears that
//! flag, so it may be set only in the call that makes the quit: set for a quit
//! that was refused or is held, it would let an ordinary quit days later delete
//! the data. No test runs the deletion. The front ends count the requests, and
//! every test checks that the real flag stays false.
//!

//! The core's flag, which GuiMain reads. Declared here because no test of the
//! GUI includes the core's init.h.
extern bool fResetBlockchainRequest;

namespace {

using namespace std::chrono_literals;
using qml_test::Child;
using qml_test::Click;
using qml_test::CloseSignals;
using qml_test::g_reset_requests;
using qml_test::PumpThrough;
using qml_test::PumpUntil;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

constexpr auto WAIT_BOUND{5s};

const QString RESET_TITLE{QStringLiteral("Reset blockchain data")};
const QString BUSY_TEXT{QStringLiteral("Another wallet operation is in progress. Please try again when it has finished.")};
const QString NO_RESET_TEXT{QStringLiteral("No reset was made. The wallet may close when the operation ends.")};
const QString SPLIT_TEXT{QStringLiteral("This is not available in multiprocess mode. The blockchain data belongs to the "
                                        "separate Gridcoin core process, which keeps running when this window closes. "
                                        "Stop the core and reset its data directly.")};

//! The carried root over a front end with its models attached, as GuiMain runs
//! it: an encrypted, locked wallet whose passphrase is "old", confirm-on-close
//! on, and the modal worker. The destructor lets a held call go and detaches.
template <typename FrontEnd>
struct BenchOf {
    BenchOf() : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        wallet.setPassphrase("old");
        wallet.setLockState(true, true, false);
        harness.options.setData(harness.options.index(OptionsModel::ConfirmOnClose), true, Qt::EditRole);
        loaded = qml_test::Preamble(fe, harness);
        shell().setMacCloseRule(false);
    }
    ~BenchOf()
    {
        wallet.releaseAll();
        fe.detachModels();
    }
    BenchOf(const BenchOf&) = delete;
    BenchOf& operator=(const BenchOf&) = delete;

    ShellAdapter& shell() { return fe.provider().shell(); }
    SecurityAdapter& security() { return fe.provider().security(); }
    WalletOpGate& ops() { return fe.provider().walletOps(); }
    WalletBackup& backup() { return fe.provider().walletBackup(); }
    WalletPromptLatch& latch() { return fe.provider().walletPromptLatch(); }
    //! The reset question the root holds, or null.
    QQuickWindow* question()
    {
        return qobject_cast<QQuickWindow*>(fe.rootObject()->property("confirmResetWindow").template value<QObject*>());
    }

    qml_test::NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness{std::make_unique<qml_test::SecurityFakeWallet>()};
    qml_test::ScopeExit reap{qml_test::ReapPool};
    qml_test::SecurityFakeWallet& wallet{static_cast<qml_test::SecurityFakeWallet&>(harness.wallet())};
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    std::atomic<int> disconnects{0};
    FrontEnd fe;
    bool loaded{false};
};
using Bench = BenchOf<qml_test::CountingQuitFrontEnd>;
using QuitBench = BenchOf<qml_test::ForwardingQuitFrontEnd>;

//! What the shell says about a reset.
struct Spies {
    explicit Spies(ShellAdapter& shell)
        : asked(&shell, &ShellAdapter::resetConfirmationRequested),
          closed(&shell, &ShellAdapter::resetConfirmationClosed),
          messages(&shell, &ShellAdapter::coreMessage)
    {
    }
    QSignalSpy asked;
    QSignalSpy closed;
    QSignalSpy messages;
};

//! Checks that `reason` is the one message shown, in a modal window.
void CheckReason(const Spies& spies, const QString& reason)
{
    QCOMPARE(spies.messages.count(), 1);
    const QList<QVariant> message = spies.messages.at(0);
    QCOMPARE(message.at(0).toString(), RESET_TITLE);
    QCOMPARE(message.at(1).toString(), reason);
    QCOMPARE(message.at(2).toBool(), true);
}

//! Whether an answered question was destroyed, past its deferred destroy().
bool Gone(const QPointer<QQuickWindow>& question)
{
    if (!PumpThrough(100ms)) return false;
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    return question.isNull();
}

//! Opens the passphrase prompt of a request; its id, or 0 when none came.
quint64 Prompt(SecurityAdapter& security, SecurityAdapter::Op op)
{
    QSignalSpy prompted(&security, &SecurityAdapter::passphraseRequested);
    const quint64 id = op == SecurityAdapter::Encrypt            ? security.requestEncrypt()
                       : op == SecurityAdapter::ChangePassphrase ? security.requestChangePassphrase()
                                                                 : security.requestStakingUnlock();
    return PumpUntil([&] { return prompted.count() == 1; }, WAIT_BOUND) ? id : 0;
}

//! Starts a passphrase change that the wallet holds; its id, or 0.
quint64 HoldChange(Bench& b)
{
    b.wallet.hold_change = true;
    const quint64 id = Prompt(b.security(), SecurityAdapter::ChangePassphrase);
    const QString next = QStringLiteral("new");
    if (id == 0 || !b.security().answerChangePassphrase(id, QStringLiteral("old"), next, next)) return 0;
    return PumpUntil([&] { return b.wallet.call_entered.load(); }, WAIT_BOUND) ? id : 0;
}

//! Encrypts the wallet, so that closing the notice quits; the id, or 0.
quint64 EncryptToNotice(Bench& b)
{
    b.wallet.setLockState(false, false, false);
    QSignalSpy finished(&b.security(), &SecurityAdapter::finished);
    const quint64 id = Prompt(b.security(), SecurityAdapter::Encrypt);
    const QString pass = QStringLiteral("p");
    if (id == 0 || !b.security().answerEncrypt(id, pass, pass) || !b.security().confirmEncrypt(id, true)) return 0;
    return PumpUntil([&] { return finished.count() == 1; }, WAIT_BOUND) ? id : 0;
}

} // namespace

void QmlResetTests::init()
{
    g_reset_requests = 0;
    QVERIFY(!fResetBlockchainRequest);
}

void QmlResetTests::cleanup()
{
    QVERIFY2(!fResetBlockchainRequest, "a test asked for the real deletion");
}

// Yes makes one quit and one request, and the exit question does not follow.
void QmlResetTests::yesQuitsAndResetsOnce()
{
    qml_test::Watchdog watchdog("yesQuitsAndResetsOnce");
    Bench b;
    QVERIFY2(b.loaded, "the root did not load");
    Spies spies(b.shell());
    CloseSignals exits(b.shell());
    // An ordinary exit is asked about.
    QVERIFY(!b.shell().requestExit());
    b.shell().answerExitConfirmation(false);
    QCOMPARE(exits.take(), QStringLiteral("ask closed"));

    b.shell().requestBlockchainReset();
    const QPointer<QQuickWindow> question(b.question());
    QVERIFY2(question && question->isVisible(), "the question was not shown");
    QCOMPARE(question->modality(), Qt::ApplicationModal);
    // A further request raises the open question.
    b.shell().requestBlockchainReset();
    QCOMPARE(b.question(), question.data());
    QCOMPARE(b.fe.quits, 0);
    QCOMPARE(g_reset_requests, 0);

    QVERIFY(Click(Child(question, "confirmResetYes")));
    QCOMPARE(b.fe.quits, 1);
    QCOMPARE(g_reset_requests, 1);
    QVERIFY(!b.question());
    QVERIFY2(Gone(question), "the question was not destroyed after Yes");
    QCOMPARE(exits.take(), QString());

    b.shell().answerBlockchainReset(true);
    QCOMPARE(b.fe.quits, 1);
    QCOMPARE(g_reset_requests, 1);
    QCOMPARE(spies.closed.count(), 1);
    QCOMPARE(spies.messages.count(), 0);
}

void QmlResetTests::onlyYesResets_data()
{
    QTest::addColumn<QString>("act");
    QTest::addColumn<bool>("resets");
    for (const char* act : {"No", "Escape", "close", "Return", "Enter"}) QTest::newRow(act) << QString::fromLatin1(act) << false;
    QTest::newRow("Return on Yes") << QStringLiteral("Return on Yes") << true;
}

// No, Escape, the window's own close, and Return and Enter where the focus
// starts all leave the wallet open and the data alone.
void QmlResetTests::onlyYesResets()
{
    qml_test::Watchdog watchdog("onlyYesResets");
    QFETCH(QString, act);
    QFETCH(bool, resets);
    Bench b;
    QVERIFY2(b.loaded, "the root did not load");
    Spies spies(b.shell());
    b.shell().requestBlockchainReset();
    const QPointer<QQuickWindow> question(b.question());
    QVERIFY(question);
    question->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(question.data()));

    if (act == QLatin1String("No")) {
        QVERIFY(Click(Child(question, "confirmResetNo")));
    } else if (act == QLatin1String("close")) {
        question->close();
    } else if (act == QLatin1String("Escape")) {
        QTest::keyClick(question.data(), Qt::Key_Escape);
    } else if (act == QLatin1String("Enter")) {
        QTest::keyClick(question.data(), Qt::Key_Enter);
    } else {
        if (resets) {
            QQuickItem* yes = question->findChild<QQuickItem*>(QStringLiteral("confirmResetYes"));
            QVERIFY(yes);
            yes->forceActiveFocus();
        }
        QTest::keyClick(question.data(), Qt::Key_Return);
    }
    QCOMPARE(spies.closed.count(), 1);
    QVERIFY(!b.question());
    QVERIFY2(Gone(question), "the question was not destroyed");
    QCOMPARE(b.fe.quits, resets ? 1 : 0);
    QCOMPARE(g_reset_requests, resets ? 1 : 0);
    QCOMPARE(spies.messages.count(), 0);
}

// A quit that is not made requests nothing, then or later. The adapter alone,
// because the front end refuses the reset before its quit could be held.
void QmlResetTests::resetFlagOnlyWithAQuit()
{
    for (const bool held : {true, false}) {
        qml_test::QueuingFrontEnd frontend;
        ShellAdapter shell(frontend, 1);
        int requests = 0;
        int quits = 0;
        bool hold = held;
        shell.setBlockchainReset([] { return QString(); }, [&requests] { ++requests; });
        shell.setUserQuit([&] {
            ++quits;
            if (!hold) shell.setQuitRequested();
            return !hold;
        });
        Spies spies(shell);

        shell.setShown(true);
        shell.requestBlockchainReset();
        QCOMPARE(spies.asked.count(), 1);
        shell.answerBlockchainReset(true);
        QCOMPARE(quits, 1);
        if (!held) {
            QCOMPARE(requests, 1);
            QCOMPARE(spies.messages.count(), 0);
            continue;
        }
        QCOMPARE(requests, 0);
        CheckReason(spies, NO_RESET_TEXT);
        if (QTest::currentTestFailed()) return;

        // Days later, an ordinary quit.
        hold = false;
        shell.requestQuit();
        QCOMPARE(quits, 2);
        QVERIFY(shell.quitRequested());
        QCOMPARE(requests, 0);
    }
}

void QmlResetTests::refusedDuringAnOperation_data()
{
    QTest::addColumn<QString>("op");
    QTest::addColumn<bool>("at_yes");
    for (const char* op : {"change", "encryption", "staking unlock", "staking unlock without the latch",
                           "unlock for a send", "held quit", "encryption notice"}) {
        for (const bool at_yes : {false, true}) {
            const std::string name = std::string(op) + (at_yes ? ", at Yes" : ", opening");
            QTest::newRow(name.c_str()) << QString::fromLatin1(op) << at_yes;
        }
    }
}

// A reset is refused with its reason while the wallet has something open, both
// when it is asked for and when an operation began while the question was open.
// The operation goes on, and no quit is remembered for its end.
void QmlResetTests::refusedDuringAnOperation()
{
    qml_test::Watchdog watchdog("refusedDuringAnOperation");
    QFETCH(QString, op);
    QFETCH(bool, at_yes);
    Bench b;
    QVERIFY2(b.loaded, "the root did not load");
    ShellAdapter& shell = b.shell();
    SecurityAdapter& security = b.security();
    Spies spies(shell);
    QSignalSpy finished(&security, &SecurityAdapter::finished);
    QSignalSpy gate_finished(&b.ops(), &WalletOpGate::finished);
    if (at_yes) {
        shell.requestBlockchainReset();
        QCOMPARE(spies.asked.count(), 1);
    }

    // The two in which the program is going to quit close an open question.
    const bool held = op == QLatin1String("held quit");
    const bool notice = op == QLatin1String("encryption notice");
    const bool change = held || op == QLatin1String("change");
    const bool send = op == QLatin1String("unlock for a send");
    quint64 id = 0;
    if (change) {
        id = HoldChange(b);
        if (held) shell.requestQuit();
    } else if (notice) {
        id = EncryptToNotice(b);
        // Nothing but the quit that is coming is left to refuse the reset.
        QVERIFY(!security.busy() && !b.latch().busy());
    } else if (op == QLatin1String("encryption")) {
        b.wallet.setLockState(false, false, false);
        id = Prompt(security, SecurityAdapter::Encrypt);
    } else if (send) {
        QSignalSpy prompted(&b.ops(), &WalletOpGate::unlockRequested);
        id = b.ops().begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {});
        QVERIFY(PumpUntil([&] { return prompted.count() == 1; }, WAIT_BOUND));
        QVERIFY(!security.busy() && b.latch().busy());
    } else {
        id = Prompt(security, SecurityAdapter::UnlockStaking);
        if (op == QLatin1String("staking unlock without the latch")) {
            b.latch().release(WalletPromptLatch::Owner::Security);
            QVERIFY(security.busy() && !b.latch().busy());
        }
    }
    QVERIFY(id != 0);
    QCOMPARE(security.quitHeld(), held);
    const int finished_before = finished.count();
    const bool quit_coming = held || notice;

    if (at_yes) {
        QCOMPARE(spies.closed.count(), quit_coming ? 1 : 0);
        shell.answerBlockchainReset(true);
        QCOMPARE(spies.closed.count(), 1);
    } else {
        shell.requestBlockchainReset();
        QCOMPARE(spies.asked.count(), 0);
        shell.answerBlockchainReset(true);
    }
    if (at_yes && quit_coming) {
        QCOMPARE(spies.messages.count(), 0);
    } else {
        CheckReason(spies, quit_coming ? NO_RESET_TEXT : BUSY_TEXT);
        if (QTest::currentTestFailed()) return;
    }
    QVERIFY(!b.question());
    QCOMPARE(b.fe.quits, 0);
    QCOMPARE(g_reset_requests, 0);

    // The operation is as it was.
    QCOMPARE(finished.count(), finished_before);
    QCOMPARE(gate_finished.count(), 0);
    QCOMPARE(security.quitHeld(), held);
    QVERIFY(!security.cancelling());
    QCOMPARE(security.busy(), !send && !notice);
    QCOMPARE(b.ops().busy(), send);
    if (!change && !notice) return;

    // It ends as it would have, and only a quit that was asked for is made.
    b.wallet.releaseAll();
    QVERIFY(PumpUntil([&] { return finished.count() == 1; }, WAIT_BOUND));
    QCOMPARE(finished.at(0).at(0).toULongLong(), id);
    QCOMPARE(finished.at(0).at(1).value<SecurityAdapter::Result>(),
             notice ? SecurityAdapter::Encrypted : SecurityAdapter::Changed);
    security.acknowledge(id);
    QVERIFY(PumpThrough(100ms));
    QCOMPARE(b.fe.quits, quit_coming ? 1 : 0);
    QCOMPARE(g_reset_requests, 0);
}

// The request follows the quit, inside the call that answers the question: no
// event is handled in between.
void QmlResetTests::requestFollowsTheQuit()
{
    std::atomic<int> disconnects{0};
    QStringList seen;
    QmlFrontEnd::Callbacks callbacks = qml_test::CountingCallbacks(disconnects);
    callbacks.request_blockchain_reset = [&seen] { seen << QStringLiteral("reset"); };
    qml_test::ForwardingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, callbacks);
    ShellAdapter& shell = fe.provider().shell();
    QObject::connect(&shell, &ShellAdapter::quitRequestedChanged, &shell, [&seen] { seen << QStringLiteral("quit"); });

    shell.setShown(true);
    shell.requestBlockchainReset();
    shell.answerBlockchainReset(true);
    QCOMPARE(seen.join(QLatin1Char(' ')), QStringLiteral("quit reset"));
    QCOMPARE(fe.quits, 1);
}

// Before the main window is shown the event loop does not run, and the start can
// still fail: nothing is asked, and a Yes does nothing.
void QmlResetTests::nothingAskedBeforeShown()
{
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
    ShellAdapter& shell = fe.provider().shell();
    Spies spies(shell);
    shell.requestBlockchainReset();
    QCOMPARE(spies.asked.count(), 0);
    shell.answerBlockchainReset(true);
    QCOMPARE(fe.quits, 0);
    QCOMPARE(g_reset_requests, 0);
    QCOMPARE(spies.messages.count(), 0);

    fe.showMain(false);
    shell.requestBlockchainReset();
    QCOMPARE(spies.asked.count(), 1);
    QCOMPARE(fe.quits, 0);
    QCOMPARE(g_reset_requests, 0);
}

// In a split build the data belongs to the core.
void QmlResetTests::splitBuildRefuses()
{
    for (const bool at_yes : {false, true}) {
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(qml_test::FIXTURE_ROOT_URL, qml_test::CountingCallbacks(disconnects));
        ShellAdapter& shell = fe.provider().shell();
        Spies spies(shell);
        shell.setShown(true);
        if (at_yes) shell.requestBlockchainReset();
        GuiIpcInfo info;
        info.active = true;
        fe.setIpcConnectionInfo(info);
        if (!at_yes) shell.requestBlockchainReset();
        QCOMPARE(spies.asked.count(), at_yes ? 1 : 0);
        shell.answerBlockchainReset(true);
        CheckReason(spies, SPLIT_TEXT);
        if (QTest::currentTestFailed()) return;
        QCOMPARE(fe.quits, 0);
        QCOMPARE(g_reset_requests, 0);
    }
}

void QmlResetTests::backupRefuses_data()
{
    QTest::addColumn<bool>("at_yes");
    QTest::newRow("opening") << false;
    QTest::newRow("at Yes") << true;
}

// An open backup refuses a reset and goes on. It holds no latch at its form.
void QmlResetTests::backupRefuses()
{
    qml_test::Watchdog watchdog("backupRefuses");
    QFETCH(bool, at_yes);
    Bench b;
    QVERIFY2(b.loaded, "the root did not load");
    Spies spies(b.shell());
    QSignalSpy form(&b.backup(), &WalletBackup::formRequested);
    QSignalSpy finished(&b.backup(), &WalletBackup::finished);
    if (at_yes) b.shell().requestBlockchainReset();
    b.backup().start();
    QVERIFY(PumpUntil([&] { return form.count() == 1; }, WAIT_BOUND));
    QVERIFY(!b.latch().busy());

    if (!at_yes) b.shell().requestBlockchainReset();
    QCOMPARE(spies.asked.count(), at_yes ? 1 : 0);
    b.shell().answerBlockchainReset(true);
    CheckReason(spies, BUSY_TEXT);
    if (QTest::currentTestFailed()) return;
    QVERIFY(!b.question());
    QVERIFY(b.backup().busy());
    QCOMPARE(finished.count(), 0);
    QCOMPARE(b.fe.quits, 0);
    QCOMPARE(g_reset_requests, 0);
}

// Without its window the question is answered No, and the next request asks
// again.
void QmlResetTests::missingFileMeansNo()
{
    qml_test::Watchdog watchdog("missingFileMeansNo");
    Bench b;
    QVERIFY2(b.loaded, "the root did not load");
    Spies spies(b.shell());
    const QVariant file = b.fe.rootObject()->property("confirmResetFile");
    QVERIFY(b.fe.rootObject()->setProperty("confirmResetFile", QStringLiteral("Missing.qml")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("the blockchain reset question could not be shown: .*Missing\\.qml")));
    b.shell().requestBlockchainReset();
    QCOMPARE(spies.asked.count(), 1);
    QCOMPARE(spies.closed.count(), 1);
    QVERIFY(!b.question());
    QVERIFY(PumpThrough(100ms));
    QCOMPARE(b.fe.quits, 0);
    QCOMPARE(g_reset_requests, 0);

    QVERIFY(b.fe.rootObject()->setProperty("confirmResetFile", file));
    b.shell().requestBlockchainReset();
    QVERIFY2(b.question() && b.question()->isVisible(), "the question was not shown after a failure");
}

void QmlResetTests::quitClosesTheQuestion_data()
{
    QTest::addColumn<QString>("how");
    for (const char* how : {"signal", "core stop", "exit question", "event loop ended"}) QTest::newRow(how) << QString::fromLatin1(how);
}

// Whatever ends the program first closes the question, and a late Yes neither
// quits nor deletes.
void QmlResetTests::quitClosesTheQuestion()
{
    qml_test::Watchdog watchdog("quitClosesTheQuestion");
    QFETCH(QString, how);
    QuitBench b;
    QVERIFY2(b.loaded, "the root did not load");
    ShellAdapter& shell = b.shell();
    Spies spies(shell);
    shell.requestBlockchainReset();
    const QPointer<QQuickWindow> question(b.question());
    QVERIFY(question && question->isVisible());

    int quits = 1;
    if (how == QLatin1String("signal")) {
        b.fe.requestQuit();
    } else if (how == QLatin1String("core stop")) {
        b.fe.requestQuitForCoreStop();
    } else if (how == QLatin1String("exit question")) {
        QVERIFY(!shell.requestExit());
        QCOMPARE(spies.closed.count(), 0);
        shell.answerExitConfirmation(true);
    } else {
        // As after Qt's own quit event, which passes no front-end function.
        b.fe.detachModels();
        quits = 0;
    }
    QCOMPARE(b.fe.quits, quits);
    QCOMPARE(spies.closed.count(), 1);
    QVERIFY(!b.question());
    QVERIFY2(!question || !question->isVisible(), "the question stayed on screen");
    shell.answerBlockchainReset(true);
    QCOMPARE(b.fe.quits, quits);
    QCOMPARE(g_reset_requests, 0);
    QCOMPARE(spies.messages.count(), 0);
    if (quits == 0) return;

    // Nor can it be asked again.
    shell.requestBlockchainReset();
    QCOMPARE(spies.asked.count(), 1);
    CheckReason(spies, NO_RESET_TEXT);
}

void QmlResetTests::emptyResetCallbackRefused()
{
    std::atomic<int> disconnects{0};
    QmlFrontEnd::Callbacks callbacks = qml_test::CountingCallbacks(disconnects);
    callbacks.request_blockchain_reset = nullptr;
    try {
        QmlFrontEnd fe(qml_test::FIXTURE_ROOT_URL, callbacks);
        QFAIL("a front end was built with an empty request_blockchain_reset");
    } catch (const std::invalid_argument& e) {
        QVERIFY2(std::string(e.what()).find("request_blockchain_reset") != std::string::npos, e.what());
    }
}

// The composition root's own setter. The flag is put back at once: this program
// deletes nothing, and the other tests check that it is false.
void QmlResetTests::setterSetsTheFlag()
{
    RequestBlockchainReset();
    const bool set = fResetBlockchainRequest;
    fResetBlockchainRequest = false;
    QVERIFY(set);
}

// The question's texts are looked up in the Widgets front end's context.
void QmlResetTests::questionTexts()
{
    qml_test::MarkingTranslator marking({QStringLiteral("BitcoinGUI")});
    Bench b;
    QVERIFY2(b.loaded, "the root did not load");
    QVERIFY(QCoreApplication::installTranslator(&marking));
    qml_test::ScopeExit remove([&marking] { QCoreApplication::removeTranslator(&marking); });
    b.shell().requestBlockchainReset();
    QQuickWindow* const question = b.question();
    QVERIFY(question);
    QCOMPARE(question->title(), QStringLiteral("[BitcoinGUI] ") + RESET_TITLE);
    QStringList texts;
    for (const QObject* child : question->findChildren<QObject*>()) texts << child->property("text").toString();
    for (const char* text : {"Do you want to delete blockchain data and sync from zero?",
                             "Warning: After the blockchain data is deleted, the wallet will shutdown and when restarted will begin syncing from zero. Your balance will temporarily show as 0 GRC while syncing."}) {
        QVERIFY2(texts.contains(QStringLiteral("[BitcoinGUI] ") + QLatin1String(text)), qPrintable(texts.join(QLatin1Char('|'))));
    }
}
