// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "backuptests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"
#include "securityfakes.h"
#include "test/wine.h"
#include "windowtestutil.h"

#include <crypto/sha256.h>
#include <interfaces/file_transfer.h>
#include <interfaces/node.h>
#include <qt/guiipcinfo.h>
#include <qt/guiipcworker.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlengine.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletbackup.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/modelfakes.h>
#include <tinyformat.h>

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QPointF>
#include <QPointer>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QTranslator>
#include <QUrl>
#include <QVariant>
#include <QWindow>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using qml_test::Child;
using qml_test::Enabled;
using qml_test::PumpFor;
using qml_test::PumpUntil;
using qml_test::Text;
using qml_test::Visible;
using qml_test::WAIT_BOUND;
using Result = WalletBackup::Result;

const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};
const QUrl HOST_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/BackupHost.qml")};

//! What libmultiprocess throws from a call whose connection was lost.
const std::string DISCONNECT = "IPC client method call interrupted by disconnect.";

//! The bytes one read sends, so that each file takes three.
constexpr std::size_t CHUNK = 4;
const QByteArray WALLET_BYTES{"wallet-bytes"};
const QByteArray SECOND_BYTES{"config-bytes"};

const QString CANCEL{QStringLiteral("Cancel")};

//! Why a case whose backup writes a file is skipped under Wine: the temporary
//! file needs a protected access list, which Wine does not keep
//! (util::TransferTempFile refuses it there). Windows runs them.
constexpr const char* NO_LIST_UNDER_WINE = "Wine keeps no protected access list, which a backup's temporary file needs";

//! How long a quit may take. A held call of the script goes on by itself after
//! 30 s, and a quit that waits for it must fail before that.
constexpr std::chrono::seconds QUIT_BOUND{15};

//! One backup as the core makes it: what it sends, and where it stops. The
//! test sets the plain members before the copy starts, and reads the atomics.
struct Script {
    std::optional<std::string> begin_throw;
    //! beginBackup() returns no source, and this text.
    bool no_source{false};
    std::string begin_error;
    //! The call in which the connection is lost: "entries", "read0", "read1"
    //! or "trailer0".
    std::string lost_in;
    //! The call that throws something not derived from std::exception: "begin"
    //! or one of the four above.
    std::string odd_in;
    //! The size the wallet file claims, or its real one.
    std::optional<int64_t> wallet_claims;
    //! The second file is there and has nothing in it.
    bool empty_second{false};
    //! The second file is not sent, for this reason.
    std::string second_note;
    //! The read that waits, counted over both files from 1; 0 for none.
    int hold_read{0};
    bool hold_begin{false};

    qml_test::Latch release;
    //! A call waits on `release` now.
    std::atomic<bool> held{false};
    std::atomic<int> begins{0};
    std::atomic<int> items{0};
    std::atomic<int> reads{0};
    std::atomic<int> second_reads{0};
    std::atomic<int> sources{0};
    std::atomic<std::thread::id> source_gone_on{};

    void hold()
    {
        held = true;
        release.wait();
        held = false;
    }
    void fail(const std::string& call) const
    {
        if (lost_in == call) throw std::runtime_error(DISCONNECT);
        if (odd_in == call) throw 1;
    }
};

class ScriptedSource : public interfaces::FileSource
{
public:
    ScriptedSource(std::shared_ptr<Script> script, bool settings) : m_script(std::move(script)), m_settings(settings)
    {
        ++m_script->sources;
    }
    ~ScriptedSource() override
    {
        m_script->source_gone_on = std::this_thread::get_id();
        --m_script->sources;
    }

    std::vector<interfaces::FileEntryInfo> entries() override
    {
        m_script->fail("entries");
        interfaces::FileEntryInfo wallet;
        wallet.name = "wallet.dat";
        wallet.size = m_script->wallet_claims.value_or(WALLET_BYTES.size());
        interfaces::FileEntryInfo second;
        second.name = m_settings ? "gridcoinsettings.json" : "gridcoinresearch.conf";
        second.size = m_script->second_note.empty() ? content(1).size() : 0;
        second.note = m_script->second_note;
        return {wallet, second};
    }
    interfaces::FileChunk read(uint32_t entry, uint32_t) override
    {
        if (entry == 1) ++m_script->second_reads;
        if (++m_script->reads == m_script->hold_read) m_script->hold();
        m_script->fail(tfm::format("read%u", entry));
        const QByteArray bytes = content(entry);
        std::size_t& at = m_at[entry];
        interfaces::FileChunk chunk;
        const std::size_t end = std::min<std::size_t>(at + CHUNK, bytes.size());
        chunk.data.assign(bytes.begin() + at, bytes.begin() + end);
        at = end;
        chunk.eof = at == static_cast<std::size_t>(bytes.size());
        return chunk;
    }
    interfaces::FileTrailer trailer(uint32_t entry) override
    {
        m_script->fail(tfm::format("trailer%u", entry));
        const QByteArray bytes = content(entry);
        interfaces::FileTrailer trailer;
        trailer.ok = true;
        trailer.size = bytes.size();
        CSHA256 hasher;
        hasher.Write(reinterpret_cast<const unsigned char*>(bytes.constData()), bytes.size());
        hasher.Finalize(trailer.sha256.begin());
        return trailer;
    }
    void cancel() override {}

private:
    QByteArray content(uint32_t entry) const
    {
        if (entry == 0) return WALLET_BYTES;
        return m_script->empty_second ? QByteArray() : SECOND_BYTES;
    }

    const std::shared_ptr<Script> m_script;
    const bool m_settings;
    std::size_t m_at[2]{0, 0};
};

//! The scripted wallet, unencrypted unless a test locks it, with a backup.
class BackupWallet : public qml_test::SecurityFakeWallet
{
public:
    explicit BackupWallet(std::shared_ptr<Script> script_in) : script(std::move(script_in))
    {
        setPassphrase("old");
        setLockState(false, false, false);
    }

    std::unique_ptr<interfaces::FileSource> beginBackup(uint8_t items, std::string& error_out) override
    {
        script->items = items;
        ++script->begins;
        if (script->hold_begin) script->hold();
        script->fail("begin");
        if (script->begin_throw) throw std::runtime_error(*script->begin_throw);
        if (script->no_source) {
            error_out = script->begin_error;
            return nullptr;
        }
        return std::make_unique<ScriptedSource>(script, (items & static_cast<uint8_t>(interfaces::BackupItem::Settings)) != 0);
    }

    const std::shared_ptr<Script> script;
};

QByteArray Bytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void WriteFile(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
}

//! Waits until a backup has nothing under way: first what the serial lane was
//! given so far, then a copy that this started, then what the copy's end posted
//! on the lane. `worker` is null when there is none. False when the lane takes
//! no call or too long.
bool Settle(QmlCallRunner& runner, GuiIpcWorker* worker)
{
    const auto lane = [&runner] {
        const auto done = std::make_shared<bool>(false);
        return runner.postSerial([] {}, [done] { *done = true; }) && PumpUntil([&] { return *done; }, WAIT_BOUND);
    };
    if (!lane()) return false;
    if (worker) worker->Drain();
    // Delivers the copy's end, which posts a lost connection on the lane.
    QCoreApplication::processEvents();
    return lane();
}

//! Waits until two polls of the progress, one every 50 ms, are due and made.
//! By a timer: PumpFor goes by the clock, so when the event loop stands still
//! meanwhile it can end before a poll that is overdue.
bool PollsPass()
{
    QTimer past;
    past.setSingleShot(true);
    past.setTimerType(Qt::PreciseTimer);
    past.start(150);
    return PumpUntil([&] { return !past.isActive(); }, WAIT_BOUND);
}

//! A front end with its provider, runner and modal worker, over the scripted
//! wallet and node; `core` stands for the core's data directory and `out` for
//! the folder the user saves in. The destructor releases a held call and
//! detaches, as GuiMain does after its loop.
template <typename FrontEnd>
struct BenchOf {
    explicit BenchOf(bool with_worker = true) : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects))
    {
        if (with_worker) worker.emplace(GuiIpcWorker::Role::Modal);
        QmlProvider::install(&fe.provider());
        interfaces::CorePaths paths;
        paths.datadir = core.path().toStdString();
        paths.wallet_file = core.filePath(QStringLiteral("wallet.dat")).toStdString();
        paths.config_file = core.filePath(QStringLiteral("gridcoinresearch.conf")).toStdString();
        paths.settings_file = core.filePath(QStringLiteral("gridcoinsettings.json")).toStdString();
        node.setCorePaths(paths);
        WriteFile(core.filePath(QStringLiteral("wallet.dat")), "core");
    }
    ~BenchOf()
    {
        script->release.open = true;
        node_latch.open = true;
        fe.detachModels();
    }
    BenchOf(const BenchOf&) = delete;
    BenchOf& operator=(const BenchOf&) = delete;

    void attach(bool folder_only = false, bool other_account = false)
    {
        GuiIpcInfo info;
        info.core_other_account = other_account;
        fe.setIpcConnectionInfo(info);
        ops().attach(wallet, fe.callRunner());
        backup().attach(node, wallet, fe.callRunner(), latch(), qml_test::CountingCallbacks(disconnects).is_disconnect,
                        folder_only);
    }

    WalletBackup& backup() { return fe.provider().walletBackup(); }
    WalletOpGate& ops() { return fe.provider().walletOps(); }
    WalletPromptLatch& latch() { return fe.provider().walletPromptLatch(); }
    ShellAdapter& shell() { return fe.provider().shell(); }

    QString walletDest() const { return QDir::toNativeSeparators(out.filePath(QStringLiteral("wallet.dat"))); }
    QString secondDest() const { return QDir::toNativeSeparators(out.filePath(QStringLiteral("second.conf"))); }
    bool save(quint64 id) { return backup().submit(id, walletDest(), secondDest()); }
    bool settle() { return Settle(fe.callRunner(), worker ? &*worker : nullptr); }
    //! Every name in the user's folder.
    QStringList saved() const
    {
        return QDir(out.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
    }

    QTemporaryDir core;
    QTemporaryDir out;
    std::shared_ptr<Script> script{std::make_shared<Script>()};
    std::shared_ptr<BackupWallet> wallet{std::make_shared<BackupWallet>(script)};
    qml_test::StatusFakeNode node;
    qml_test::Latch node_latch;
    std::atomic<int> disconnects{0};
    std::optional<GuiIpcWorker> worker;
    FrontEnd fe;
};
using Bench = BenchOf<qml_test::CountingQuitFrontEnd>;
using QuitBench = BenchOf<qml_test::ForwardingQuitFrontEnd>;

//! BackupHost.qml over an installed provider. Declared after the bench, so its
//! windows go first.
struct Host {
    explicit Host(QmlFrontEnd& fe) : object(SetupQmlEngine(engine, fe.provider(), HOST_URL)) {}
    QQmlEngine engine;
    std::unique_ptr<QObject> object;
};

//! Every signal of a backup.
struct Spies {
    explicit Spies(WalletBackup& backup)
        : form(&backup, &WalletBackup::formRequested),
          copy(&backup, &WalletBackup::copyStarted),
          finished(&backup, &WalletBackup::finished),
          progress(&backup, &WalletBackup::progressChanged),
          changed(&backup, &WalletBackup::formChanged)
    {
    }
    //! How often each came, for a check that none comes any more.
    QList<qsizetype> signalCounts() const
    {
        return {form.count(), copy.count(), finished.count(), progress.count(), changed.count()};
    }
    QSignalSpy form;
    QSignalSpy copy;
    QSignalSpy finished;
    QSignalSpy progress;
    QSignalSpy changed;
};

//! The arguments of the finished for `id`, waited for; empty when there is not
//! exactly one.
QList<QVariant> Finished(const Spies& spies, quint64 id)
{
    const auto all = [&] {
        QList<QList<QVariant>> found;
        for (const QList<QVariant>& args : spies.finished) {
            if (args.at(0).toULongLong() == id) found << args;
        }
        return found;
    };
    PumpUntil([&] { return !all().isEmpty(); }, WAIT_BOUND);
    return all().size() == 1 ? all().first() : QList<QVariant>();
}

//! Compares the end of the backup `id`.
void CheckEnd(const Spies& spies, quint64 id, Result result, const QString& title, const QString& text)
{
    const QList<QVariant> end = Finished(spies, id);
    QVERIFY2(!end.isEmpty(), "not exactly one finished");
    QCOMPARE(end.at(1).value<Result>(), result);
    QCOMPARE(end.at(2).toString(), title);
    QCOMPARE(end.at(3).toString(), text);
}

//! Starts a backup and waits for its form; 0 when none came.
quint64 OpenForm(WalletBackup& backup, const Spies& spies)
{
    const int before = spies.form.count();
    const quint64 id = backup.start();
    if (!PumpUntil([&] { return spies.form.count() == before + 1; }, WAIT_BOUND)) return 0;
    return spies.form.last().at(0).toULongLong() == id ? id : 0;
}

QString SavedText(const QString& wallet, const QString& second)
{
    return QStringLiteral("Saved 12 bytes to %1.\nSaved 12 bytes to %2.").arg(wallet, second);
}

//! The visible windows of a backup, with its messages.
QList<QQuickWindow*> BackupWindows()
{
    QList<QQuickWindow*> windows;
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        if (window->isVisible() && (window->objectName() == QLatin1String("backupWindow") ||
                                    window->objectName() == QLatin1String("securityNoticeWindow"))) {
            windows << qobject_cast<QQuickWindow*>(window);
        }
    }
    return windows;
}

//! "form", "progress" or "message".
QString Page(QQuickWindow* window)
{
    if (window->objectName() == QLatin1String("securityNoticeWindow")) return QStringLiteral("message");
    return window->property("copying").toBool() ? QStringLiteral("progress") : QStringLiteral("form");
}

//! Waits until exactly one window is shown and is at `page`; null otherwise.
QQuickWindow* WaitPage(const char* page)
{
    const auto shown = [&] {
        const QList<QQuickWindow*> windows = BackupWindows();
        return windows.size() == 1 && Page(windows.first()) == QLatin1String(page);
    };
    return PumpUntil(shown, WAIT_BOUND) ? BackupWindows().first() : nullptr;
}

bool NoWindow()
{
    return PumpUntil([] { return BackupWindows().isEmpty(); }, WAIT_BOUND);
}

//! Clicks a button if a user could.
bool Click(QObject* button)
{
    return Visible(button) && Enabled(button) && qml_test::Click(button);
}

QObject* Field(QQuickWindow* window, int row)
{
    return Child(window, row == 0 ? "walletField" : "secondField");
}

QString FieldText(QQuickWindow* window, int row)
{
    return Text(Field(window, row));
}

//! A text that says exactly `text` is on the window.
bool Shows(QQuickWindow* window, const QString& text)
{
    for (QQuickItem* item : window->findChildren<QQuickItem*>()) {
        if (Text(item) == text && Visible(item)) return true;
    }
    return false;
}

void SetFields(QQuickWindow* window, const QString& wallet, const QString& second)
{
    QObject* const fields[]{Field(window, 0), Field(window, 1)};
    QVERIFY(fields[0] && fields[1]);
    QVERIFY(fields[0]->setProperty("text", wallet));
    QVERIFY(fields[1]->setProperty("text", second));
}

//! The folder dialog the form has open, or null.
QObject* FolderDialog(QObject* window)
{
    QObject* dialog = window->property("folderDialog").value<QObject*>();
    return Visible(dialog) ? dialog : nullptr;
}

//! The dialog Qt draws itself, which the offscreen platform always gets.
QObject* DrawnDialog(QObject* window)
{
    for (QObject* object : window->findChildren<QObject*>()) {
        if (object->inherits("QQuickFolderDialogImpl")) return object;
    }
    return nullptr;
}

QUrl FolderUrl(const QString& path)
{
    return QUrl::fromLocalFile(path);
}

//! Counts the queued calls that reach an object.
class QueuedCalls : public QObject
{
public:
    explicit QueuedCalls(QObject& target) { target.installEventFilter(this); }
    int count{0};

protected:
    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() == QEvent::MetaCall) ++count;
        return false;
    }
};

} // namespace

void QmlBackupTests::cleanup()
{
    QVERIFY2(GuiIpcWorker::Current(GuiIpcWorker::Role::Modal) == nullptr, "a test left a modal worker");
    const auto failures = qml_test::TakeFailures();
    QVERIFY2(failures.empty(), failures.empty() ? "" : failures.front().first.c_str());
    QVERIFY2(qml_test::g_rethrown.empty(), "a test left an exception in Qt's event delivery");
}

void QmlBackupTests::backupItemsAndDestinations_data()
{
    QTest::addColumn<bool>("other_account");
    QTest::addColumn<QString>("note");
    QTest::newRow("configuration") << false << QString();
    QTest::newRow("settings of another account's core") << true << QString();
    QTest::newRow("no configuration file") << false << QStringLiteral("there is none");
}

void QmlBackupTests::backupItemsAndDestinations()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(bool, other_account);
    QFETCH(QString, note);
    qml_test::Watchdog watchdog("backupItemsAndDestinations");
    qml_test::LogCapture capture;
    Bench b;
    b.attach(false, other_account);
    b.script->second_note = note.toStdString();
    Spies spies(b.backup());

    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(id != 0);
    QVERIFY(b.backup().busy());
    QCOMPARE(b.backup().settingsInstead(), other_account);
    QVERIFY(QFileInfo(b.backup().secondPath()).fileName().startsWith(
        other_account ? QLatin1String("gridcoinsettings") : QLatin1String("gridcoinresearch")));
    QVERIFY(b.save(id));
    // A file the core does not send is named, and is no failure.
    const bool sent = note.isEmpty();
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"),
             sent ? SavedText(b.walletDest(), b.secondDest())
                  : QStringLiteral("Saved 12 bytes to %1.\ngridcoinresearch.conf was not backed up: %2").arg(b.walletDest(), note));
    if (QTest::currentTestFailed()) return;
    QVERIFY(b.settle());
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(capture.count("WalletBackup: the copy ended; saved: " + b.walletDest().toStdString() +
                           (sent ? ", " + b.secondDest().toStdString() : "")), 1);
    if (!sent) QCOMPARE(capture.count(b.secondDest().toStdString()), 0);
    const auto second = other_account ? interfaces::BackupItem::Settings : interfaces::BackupItem::Config;
    QCOMPARE(b.script->items.load(), static_cast<int>(interfaces::BackupItem::Wallet) | static_cast<int>(second));
    QCOMPARE(b.script->begins.load(), 1);
    QCOMPARE(Bytes(b.walletDest()), WALLET_BYTES);
    QCOMPARE(Bytes(b.secondDest()), sent ? SECOND_BYTES : QByteArray());
    QCOMPARE(b.saved().size(), sent ? 2 : 1);
    QVERIFY(!b.backup().busy());
    QVERIFY(!b.latch().busy());
}

void QmlBackupTests::namesComeFromTheCore_data()
{
    QTest::addColumn<bool>("named");
    QTest::addColumn<bool>("other_account");
    QTest::addColumn<QString>("wallet");
    QTest::addColumn<QString>("second");
    QTest::newRow("its own names") << true << false << QStringLiteral("mine.dat") << QStringLiteral("mine.conf");
    QTest::newRow("its own names, settings") << true << true << QStringLiteral("mine.dat") << QStringLiteral("mine.json");
    QTest::newRow("no paths") << false << false << QStringLiteral("wallet.dat") << QStringLiteral("gridcoinresearch.conf");
    QTest::newRow("no paths, settings") << false << true << QStringLiteral("wallet.dat") << QStringLiteral("gridcoinsettings.json");
}

void QmlBackupTests::namesComeFromTheCore()
{
    QFETCH(bool, named);
    QFETCH(bool, other_account);
    QFETCH(QString, wallet);
    QFETCH(QString, second);
    qml_test::Watchdog watchdog("namesComeFromTheCore");
    Bench b;
    b.attach(false, other_account);
    interfaces::CorePaths paths;
    if (named) {
        paths.datadir = b.core.path().toStdString();
        paths.wallet_file = b.core.filePath(QStringLiteral("mine.dat")).toStdString();
        paths.config_file = b.core.filePath(QStringLiteral("mine.conf")).toStdString();
        paths.settings_file = b.core.filePath(QStringLiteral("mine.json")).toStdString();
    }
    b.node.setCorePaths(paths);
    Spies spies(b.backup());
    QSignalSpy changed(&b.backup(), &WalletBackup::formChanged);

    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(id != 0);
    QCOMPARE(changed.count(), 1);
    QVERIFY(b.backup().setFolder(id, FolderUrl(b.out.path()), QString(), QString()));
    QCOMPARE(b.backup().walletPath(), QDir::toNativeSeparators(b.out.filePath(wallet)));
    QCOMPARE(b.backup().secondPath(), QDir::toNativeSeparators(b.out.filePath(second)));
}

void QmlBackupTests::backupAsksOnce_data()
{
    QTest::addColumn<bool>("crypted");
    QTest::addColumn<bool>("locked");
    QTest::addColumn<bool>("staking");
    QTest::addColumn<int>("prompts");
    QTest::newRow("unencrypted") << false << false << false << 0;
    QTest::newRow("unlocked") << true << false << false << 0;
    QTest::newRow("locked") << true << true << false << 1;
    QTest::newRow("staking only") << true << false << true << 1;
}

void QmlBackupTests::backupAsksOnce()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(bool, crypted);
    QFETCH(bool, locked);
    QFETCH(bool, staking);
    QFETCH(int, prompts);
    qml_test::Watchdog watchdog("backupAsksOnce");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    b.wallet->setLockState(crypted, locked, staking);
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    // A modal window would block the prompt, which is in the main window.
    int windows_at_prompt = -1;
    QSignalSpy unlock(&b.ops(), &WalletOpGate::unlockRequested);
    connect(&b.ops(), &WalletOpGate::unlockRequested, host.object.get(),
            [&] { windows_at_prompt = static_cast<int>(BackupWindows().size()); });

    const quint64 id = b.backup().start();
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    SetFields(form, b.walletDest(), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    if (prompts > 0) {
        QVERIFY(PumpUntil([&] { return unlock.count() == 1; }, WAIT_BOUND));
        QCOMPARE(windows_at_prompt, 0);
        QVERIFY(b.settle());
        QCOMPARE(b.script->begins.load(), 0);
        QVERIFY(b.ops().answerUnlock(unlock.first().at(0).toULongLong(), QStringLiteral("old")));
    }
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
    if (QTest::currentTestFailed()) return;
    QVERIFY(b.settle());
    QCOMPARE(unlock.count(), prompts);
    QCOMPARE(b.wallet->beginCalls(), prompts);
    for (const qt_test::ScriptedWallet::Call& call : b.wallet->log()) {
        if (call.method == qt_test::ScriptedWallet::Method::BeginElevation) QVERIFY(call.kind == CapabilityKind::Backup);
    }
    QVERIFY(PumpUntil([&] { return !b.wallet->capability(); }, WAIT_BOUND));
}

void QmlBackupTests::refusedPathStaysOnForm_data()
{
    // %1 is the user's folder and %2 the core's; `linked` is a link to %1.
    QTest::addColumn<QString>("wallet");
    QTest::addColumn<QString>("second");
    QTest::addColumn<QString>("problem");
    const QString good = QStringLiteral("%1/wallet.dat");
    const QString full = QStringLiteral("Enter a full path: the folder and the file name.");
    const QString twice = QStringLiteral(" is already chosen for another file of this backup.");
    QTest::newRow("empty") << QString() << good << full;
    QTest::newRow("relative") << QStringLiteral("wallet.dat") << good << full;
    QTest::newRow("one quote") << QStringLiteral("\"%1/wallet.dat") << good << full;
    QTest::newRow("no folder") << QStringLiteral("%1/none/wallet.dat") << good << QStringLiteral("The folder %1/none does not exist.");
    QTest::newRow("a folder") << QStringLiteral("%1") << good
                              << QStringLiteral("The backup cannot be saved there: %1 is a directory");
    QTest::newRow("the core's file") << QStringLiteral("%2/wallet.dat") << good
                                     << QStringLiteral("The backup cannot be saved there: %2/wallet.dat is one of the core's own files (%2/wallet.dat)");
    QTest::newRow("the core's configuration") << QStringLiteral("%2/gridcoinresearch.conf") << good
                                              << QStringLiteral("The backup cannot be saved there: %2/gridcoinresearch.conf is one of the core's own files (%2/gridcoinresearch.conf)");
    QTest::newRow("the core's folder") << QStringLiteral("%2/database/wallet.dat") << good
                                       << QStringLiteral("The backup cannot be saved there: %2/database/wallet.dat is inside the core's %2/database directory");
    QTest::newRow("second relative") << good << QStringLiteral("second.conf") << full;
    QTest::newRow("second in no folder") << good << QStringLiteral("%1/none/second.conf")
                                         << QStringLiteral("The folder %1/none does not exist.");
    QTest::newRow("second the core's file") << good << QStringLiteral("%2/wallet.dat")
                                            << QStringLiteral("The backup cannot be saved there: %2/wallet.dat is one of the core's own files (%2/wallet.dat)");
    QTest::newRow("second exists") << good << QStringLiteral("%1/there.dat")
                                   << QStringLiteral("%1/there.dat already exists. Choose another name.");
    QTest::newRow("twice") << good << good << good + twice;
#ifndef WIN32
    QTest::newRow("twice, through a link") << good << QStringLiteral("%1/linked/wallet.dat") << QStringLiteral("%1/linked/wallet.dat") + twice;
    QTest::newRow("a link to nothing") << QStringLiteral("%1/dangling") << QStringLiteral("%1/second.conf")
                                       << QStringLiteral("%1/dangling already exists. Choose another name.");
#endif
    QTest::newRow("exists") << QStringLiteral("%1/there.dat") << QStringLiteral("%1/second.conf")
                            << QStringLiteral("%1/there.dat already exists. Choose another name.");
}

void QmlBackupTests::refusedPathStaysOnForm()
{
    QFETCH(QString, wallet);
    QFETCH(QString, second);
    QFETCH(QString, problem);
    qml_test::Watchdog watchdog("refusedPathStaysOnForm");
    Bench b;
    b.attach();
    Spies spies(b.backup());
    WriteFile(b.out.filePath(QStringLiteral("there.dat")), "mine");
    QVERIFY(QDir(b.core.path()).mkdir(QStringLiteral("database")));
#ifndef WIN32
    QVERIFY(QFile::link(b.out.path(), b.out.filePath(QStringLiteral("linked"))));
    QVERIFY(QFile::link(b.out.filePath(QStringLiteral("nothing")), b.out.filePath(QStringLiteral("dangling"))));
#endif
    const QStringList before = b.saved();
    const auto fill = [&](QString text) {
        return QDir::toNativeSeparators(text.replace(QStringLiteral("%1"), b.out.path()).replace(QStringLiteral("%2"), b.core.path()));
    };

    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(id != 0);
    QVERIFY(!b.backup().submit(id, fill(wallet), fill(second)));
    QCOMPARE(QDir::toNativeSeparators(b.backup().problem()), fill(problem));
    QCOMPARE(b.backup().walletPath(), fill(wallet));
    QCOMPARE(b.backup().secondPath(), fill(second));
    QVERIFY(b.settle());
    QCOMPARE(b.script->begins.load(), 0);
    QCOMPARE(b.saved(), before);
    QCOMPARE(spies.finished.count(), 0);

    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    // The form is still open. Quotes around a path and space around it go.
    QVERIFY(b.backup().submit(id, QStringLiteral(" \"%1\" ").arg(b.walletDest()), b.secondDest()));
    QCOMPARE(b.backup().problem(), QString());
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
}

void QmlBackupTests::existingFileIsNeverReplaced()
{
    qml_test::Watchdog watchdog("existingFileIsNeverReplaced");
    Bench b;
    b.attach();
    b.script->hold_begin = true;
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));

    // It appears after the form was accepted.
    WriteFile(b.walletDest(), "mine");
    b.script->release.open = true;
    const QList<QVariant> end = Finished(spies, id);
    QVERIFY(!end.isEmpty());
    QCOMPARE(end.at(1).value<Result>(), WalletBackup::Failed);
    QCOMPARE(end.at(2).toString(), QStringLiteral("Backup Failed"));
    QCOMPARE(end.at(3).toString(),
             QStringLiteral("wallet.dat was not saved: %1 is already there, and is not replaced").arg(b.walletDest()));
    QCOMPARE(Bytes(b.walletDest()), QByteArray("mine"));
    QCOMPARE(b.saved(), QStringList{QStringLiteral("wallet.dat")});
}

void QmlBackupTests::cancelWritesNothing()
{
    qml_test::Watchdog watchdog("cancelWritesNothing");
    Bench b;
    b.attach();
    b.wallet->setLockState(true, true, false);
    Spies spies(b.backup());
    QSignalSpy unlock(&b.ops(), &WalletOpGate::unlockRequested);

    // At the form.
    const quint64 first = OpenForm(b.backup(), spies);
    QVERIFY(b.backup().cancel(first));
    CheckEnd(spies, first, WalletBackup::Cancelled, QString(), QString());
    QVERIFY(!b.save(first));

    // At the passphrase.
    const quint64 second = OpenForm(b.backup(), spies);
    QVERIFY(second != 0);
    QVERIFY(b.save(second));
    QVERIFY(PumpUntil([&] { return unlock.count() == 1; }, WAIT_BOUND));
    QVERIFY(!b.save(second));
    QVERIFY(!b.backup().cancel(second));
    QVERIFY(b.ops().cancelUnlock(unlock.first().at(0).toULongLong()));
    CheckEnd(spies, second, WalletBackup::Cancelled, QString(), QString());
    QVERIFY(b.settle());
    QCOMPARE(b.script->begins.load(), 0);
    QCOMPARE(b.saved(), QStringList());

    // Neither is left open.
    b.wallet->setLockState(false, false, false);
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    const quint64 third = OpenForm(b.backup(), spies);
    QVERIFY(third != 0);
    QVERIFY(b.save(third));
    CheckEnd(spies, third, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
}

void QmlBackupTests::heldBeginLeavesTheRest()
{
    qml_test::Watchdog watchdog("heldBeginLeavesTheRest");
    Bench b;
    b.attach();
    b.script->hold_begin = true;
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));

    // The serial lane is free, and the gate is not.
    bool delivered = false;
    QVERIFY(b.fe.callRunner().postSerial([] {}, [&] { delivered = true; }));
    QVERIFY(PumpUntil([&] { return delivered; }, WAIT_BOUND));
    QCOMPARE(b.ops().begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {}), quint64(0));

    // The detach does not wait, and the wallet goes when the job ends.
    const auto before = spies.signalCounts();
    b.fe.detachModels();
    QVERIFY2(b.script->held, "the detach waited for the copy");
    const std::weak_ptr<BackupWallet> wallet = b.wallet;
    b.wallet.reset();
    QVERIFY(!wallet.expired());
    b.script->release.open = true;
    QVERIFY(PumpUntil([&] { return wallet.expired(); }, WAIT_BOUND));
    b.worker->Drain();
    PumpFor(50ms);
    QCOMPARE(spies.signalCounts(), before);
    QCOMPARE(b.script->reads.load(), 0);
    QCOMPARE(b.saved(), QStringList());
}

void QmlBackupTests::cancelDuringCopy_data()
{
    QTest::addColumn<int>("read");
    for (int read = 0; read <= 6; ++read) QTest::newRow(qPrintable(QStringLiteral("read %1").arg(read))) << read;
}

void QmlBackupTests::cancelDuringCopy()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(int, read);
    qml_test::Watchdog watchdog("cancelDuringCopy");
    Bench b;
    b.attach();
    // Row 0 cancels while the core still makes its copies.
    b.script->hold_begin = read == 0;
    b.script->hold_read = read;
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    QVERIFY(PumpUntil([&] { return b.script->held.load() && spies.copy.count() == 1; }, WAIT_BOUND));
    if (read > 0) QVERIFY(PumpUntil([&] { return b.backup().progress() >= 0; }, WAIT_BOUND));
    QVERIFY(!b.backup().cancel(id + 1));
    QVERIFY(b.backup().cancel(id));
    // The copy still runs, and what it has reported is no longer shown.
    QVERIFY(PollsPass());
    QVERIFY(b.backup().cancelling());
    QCOMPARE(b.backup().statusText(), QStringLiteral("Cancelling..."));
    QCOMPARE(b.backup().progress(), -1.0);
    QCOMPARE(spies.finished.count(), 0);
    b.script->release.open = true;

    const QString stopped = QStringLiteral("The backup was cancelled; nothing was saved to %1.");
    CheckEnd(spies, id, WalletBackup::Cancelled, QStringLiteral("Backup Wallet"),
             read > 3 ? QStringLiteral("Saved 12 bytes to %1.\n").arg(b.walletDest()) + stopped.arg(b.secondDest())
                      : stopped.arg(b.walletDest()));
    if (QTest::currentTestFailed()) return;
    // Reads 3 and 6 are the last of their files: a cancel then still keeps the
    // file from its name. No temporary file is left either.
    QCOMPARE(b.saved(), read > 3 ? QStringList{QStringLiteral("wallet.dat")} : QStringList());
    if (read > 3) QCOMPARE(Bytes(b.walletDest()), WALLET_BYTES);
    QCOMPARE(b.script->sources.load(), 0);
    QVERIFY(b.script->source_gone_on.load() != std::this_thread::get_id());
    QVERIFY(!b.backup().cancelling());
}

void QmlBackupTests::suggestedPaths()
{
    qml_test::Watchdog watchdog("suggestedPaths");
    Bench b;
    b.attach();
    Spies spies(b.backup());
    WalletBackup& backup = b.backup();
    const auto at = [](const QString& folder, const char* name) {
        return QDir::toNativeSeparators(QDir(folder).filePath(QString::fromLatin1(name)));
    };
    const QString out = b.out.path();

#if defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)
    // The first suggestion: the Documents folder, or without one the home
    // folder, and a number past every taken name.
    QTemporaryDir home;
    const QByteArray old_home = qgetenv("HOME");
    const QByteArray old_config = qgetenv("XDG_CONFIG_HOME");
    qml_test::ScopeExit restore([&] {
        qputenv("HOME", old_home);
        if (old_config.isNull()) {
            qunsetenv("XDG_CONFIG_HOME");
        } else {
            qputenv("XDG_CONFIG_HOME", old_config);
        }
    });
    qputenv("HOME", home.path().toUtf8());
    qputenv("XDG_CONFIG_HOME", home.path().toUtf8());
    const quint64 homeless = OpenForm(backup, spies);
    QVERIFY(homeless != 0);
    QCOMPARE(backup.walletPath(), at(home.path(), "wallet.dat"));
    QCOMPARE(backup.secondPath(), at(home.path(), "gridcoinresearch.conf"));
    QVERIFY(backup.cancel(homeless));

    const QString documents = home.filePath(QStringLiteral("Documents"));
    QVERIFY(QDir(home.path()).mkdir(QStringLiteral("Documents")));
    WriteFile(at(documents, "wallet.dat"), "x");
    WriteFile(at(documents, "wallet-2.dat"), "x");
    const quint64 id = OpenForm(backup, spies);
    QVERIFY(id != 0);
    QCOMPARE(backup.walletPath(), at(documents, "wallet-3.dat"));
    QCOMPARE(backup.secondPath(), at(documents, "gridcoinresearch.conf"));
#else
    const quint64 id = OpenForm(backup, spies);
    QVERIFY(id != 0);
#endif

    // A suggestion is numbered again for each folder.
    QSignalSpy changed(&backup, &WalletBackup::formChanged);
    QVERIFY(backup.setFolder(id, FolderUrl(out), backup.walletPath(), backup.secondPath()));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(backup.walletPath(), at(out, "wallet.dat"));
    WriteFile(at(out, "wallet.dat"), "x");
    QVERIFY(backup.setFolder(id, FolderUrl(out), backup.walletPath(), backup.secondPath()));
    QCOMPARE(backup.walletPath(), at(out, "wallet-2.dat"));

    // A typed name stays, also one with a number, and is numbered when taken.
    // Only a leading dot starts no ending. A text without a name gets the
    // core's.
    WriteFile(at(out, ".conf"), "x");
    QVERIFY(backup.setFolder(id, FolderUrl(out), QStringLiteral("/elsewhere/mine-2.dat"), QStringLiteral("/elsewhere/.conf")));
    QCOMPARE(backup.walletPath(), at(out, "mine-2.dat"));
    QCOMPARE(backup.secondPath(), at(out, ".conf-2"));
    QVERIFY(backup.setFolder(id, FolderUrl(out), out, QString()));
    QCOMPARE(backup.walletPath(), at(out, "wallet-2.dat"));
    QCOMPARE(backup.secondPath(), at(out, "gridcoinresearch.conf"));

    // Quotes around a typed path are no part of its name.
    QVERIFY(backup.setFolder(id, FolderUrl(out), QStringLiteral("\"/elsewhere/quoted.dat\""), QString()));
    QCOMPARE(backup.walletPath(), at(out, "quoted.dat"));

    // Two equal names are refused when the form is accepted.
    QVERIFY(backup.setFolder(id, FolderUrl(out), QStringLiteral("/a/same"), QStringLiteral("/b/same")));
    QCOMPARE(backup.secondPath(), backup.walletPath());
    QVERIFY(!backup.submit(id, backup.walletPath(), backup.secondPath()));
    QVERIFY(backup.problem().endsWith(QLatin1String(" is already chosen for another file of this backup.")));

    // No local folder, or none that is there: refused, with the paths as they
    // were typed. The next answer takes the text away.
    for (const QUrl& folder : {QUrl(QStringLiteral("smb://host") + out), FolderUrl(at(out, "missing"))}) {
        QVERIFY(!backup.setFolder(id, folder, QStringLiteral("typed"), QStringLiteral("too")));
        QCOMPARE(backup.problem(), QStringLiteral("That is not a folder on this computer. Choose another one."));
        QCOMPARE(backup.walletPath(), QStringLiteral("typed"));
        QCOMPARE(backup.secondPath(), QStringLiteral("too"));
        QVERIFY(backup.setFolder(id, FolderUrl(out), QStringLiteral("typed"), QStringLiteral("too")));
        QCOMPARE(backup.problem(), QString());
        QCOMPARE(backup.walletPath(), at(out, "typed"));
    }

    // Where the folder dialog starts.
    QCOMPARE(backup.startFolder(at(out, "wallet.dat")), FolderUrl(out));
    QCOMPARE(backup.startFolder(at(out, "missing/wallet.dat")), FolderUrl(QDir::homePath()));
    QCOMPARE(backup.startFolder(QString()), FolderUrl(QDir::homePath()));
    QCOMPARE(backup.startFolder(QStringLiteral("wallet.dat")), FolderUrl(QDir::homePath()));
    QCOMPARE(backup.startFolder(QStringLiteral(" \"%1\" ").arg(at(out, "wallet.dat"))), FolderUrl(out));

    // One folder has one text, however its address ends.
    QCOMPARE(backup.localFolder(FolderUrl(out + QLatin1Char('/'))), QDir::toNativeSeparators(out));

    // A problem goes with its form.
    QVERIFY(!backup.submit(id, QStringLiteral("typed"), QStringLiteral("too")));
    QVERIFY(!backup.problem().isEmpty());
    QVERIFY(backup.cancel(id));
    QVERIFY(OpenForm(backup, spies) != 0);
    QCOMPARE(backup.problem(), QString());
}

void QmlBackupTests::folderOnlyFillsBothPaths()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::Watchdog watchdog("folderOnlyFillsBothPaths");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach(/*folder_only=*/true);
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);

    const quint64 id = OpenForm(b.backup(), spies);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    for (int row = 0; row < 2; ++row) {
        QCOMPARE(FieldText(form, row), QString());
        QVERIFY(Field(form, row)->property("readOnly").toBool());
    }
    QVERIFY(Visible(Child(form, "chooseFolderButton")));
    QVERIFY(b.backup().setFolder(id, FolderUrl(b.out.path()), QString(), QString()));
    const QString wallet = QDir::toNativeSeparators(b.out.filePath(QStringLiteral("wallet.dat")));
    const QString second = QDir::toNativeSeparators(b.out.filePath(QStringLiteral("gridcoinresearch.conf")));
    QCOMPARE(b.backup().walletPath(), wallet);
    QCOMPARE(b.backup().secondPath(), second);
    QVERIFY(b.backup().submit(id, wallet, second));
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(wallet, second));
    QCOMPARE(b.saved().size(), 2);
}

void QmlBackupTests::connectionLostMidCopy_data()
{
    QTest::addColumn<QString>("lost_in");
    QTest::addColumn<bool>("wallet_saved");
    QTest::newRow("listing") << QStringLiteral("entries") << false;
    QTest::newRow("first file") << QStringLiteral("read0") << false;
    QTest::newRow("first file's checksum") << QStringLiteral("trailer0") << false;
    QTest::newRow("second file") << QStringLiteral("read1") << true;
}

void QmlBackupTests::connectionLostMidCopy()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(QString, lost_in);
    QFETCH(bool, wallet_saved);
    qml_test::Watchdog watchdog("connectionLostMidCopy");
    qml_test::LogCapture capture;
    Bench b;
    b.attach();
    b.script->lost_in = lost_in.toStdString();
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));

    // The runner's policy quits; the user gets no message.
    QVERIFY(PumpUntil([&] { return b.disconnects.load() > 0; }, WAIT_BOUND));
    QVERIFY(b.settle());
    QCOMPARE(b.disconnects.load(), 1);
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(spies.form.count(), 1);
    QCOMPARE(spies.copy.count(), 1);
    QVERIFY(b.backup().busy());
    QVERIFY(!b.backup().cancel(id));

    // One log line names what is on the disk.
    QCOMPARE(b.saved(), wallet_saved ? QStringList{QStringLiteral("wallet.dat")} : QStringList());
    QCOMPARE(capture.count("WalletBackup: the copy ended"), 1);
    QCOMPARE(capture.count("with a lost connection; saved: " + (wallet_saved ? b.walletDest().toStdString() : "nothing")), 1);
    QCOMPARE(capture.count(b.secondDest().toStdString()), 0);
}

void QmlBackupTests::beginFails_data()
{
    QTest::addColumn<QString>("throws");
    QTest::addColumn<QString>("error");
    QTest::addColumn<QString>("text");
    QTest::newRow("lost connection") << QString::fromStdString(DISCONNECT) << QString() << QString();
    QTest::newRow("another exception") << QStringLiteral("disk") << QString() << QStringLiteral("disk");
    QTest::newRow("refused") << QString() << QStringLiteral("no room") << QStringLiteral("no room");
    QTest::newRow("refused without a text") << QString() << QString() << QStringLiteral("The backup could not begin.");
}

void QmlBackupTests::beginFails()
{
    QFETCH(QString, throws);
    QFETCH(QString, error);
    QFETCH(QString, text);
    qml_test::Watchdog watchdog("beginFails");
    Bench b;
    b.attach();
    if (!throws.isEmpty()) b.script->begin_throw = throws.toStdString();
    b.script->no_source = true;
    b.script->begin_error = error.toStdString();
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    if (text.isEmpty()) {
        QVERIFY(PumpUntil([&] { return b.disconnects.load() > 0; }, WAIT_BOUND));
        QVERIFY(b.settle());
        QCOMPARE(b.disconnects.load(), 1);
        QCOMPARE(spies.finished.count(), 0);
        QCOMPARE(spies.form.count(), 1);
        QCOMPARE(spies.copy.count(), 1);
        return;
    }
    CheckEnd(spies, id, WalletBackup::Failed, QStringLiteral("Backup Failed"), text);
    if (QTest::currentTestFailed()) return;
    QVERIFY(b.settle());
    QCOMPARE(spies.finished.count(), 1);
    QCOMPARE(b.disconnects.load(), 0);
    QVERIFY(!b.backup().busy());
    QCOMPARE(b.saved(), QStringList());
}

void QmlBackupTests::oddThrowNamesTheSavedFile_data()
{
    // %1 is the wallet's destination.
    QTest::addColumn<QString>("call");
    QTest::addColumn<QStringList>("saved");
    QTest::addColumn<QString>("text");
    const QString failed = QStringLiteral("the transfer failed");
    QTest::newRow("begin") << QStringLiteral("begin") << QStringList() << failed;
    QTest::newRow("listing") << QStringLiteral("entries") << QStringList() << failed;
    QTest::newRow("first file") << QStringLiteral("read0") << QStringList() << QStringLiteral("wallet.dat was not saved: ") + failed;
    QTest::newRow("second file") << QStringLiteral("read1") << QStringList{QStringLiteral("wallet.dat")}
                                 << QStringLiteral("Saved 12 bytes to %1.\ngridcoinresearch.conf was not saved: ") + failed;
}

void QmlBackupTests::oddThrowNamesTheSavedFile()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(QString, call);
    QFETCH(QStringList, saved);
    QFETCH(QString, text);
    qml_test::Watchdog watchdog("oddThrowNamesTheSavedFile");
    Bench b;
    b.attach();
    b.script->odd_in = call.toStdString();
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    CheckEnd(spies, id, WalletBackup::Failed, QStringLiteral("Backup Failed"), text.replace(QStringLiteral("%1"), b.walletDest()));
    if (QTest::currentTestFailed()) return;
    // No temporary file is left.
    QCOMPARE(b.saved(), saved);
    QCOMPARE(b.script->sources.load(), 0);
    QVERIFY(!b.backup().busy());
}

void QmlBackupTests::folderGoneAfterSave()
{
    qml_test::Watchdog watchdog("folderGoneAfterSave");
    Bench b;
    b.attach();
    b.script->hold_begin = true;
    Spies spies(b.backup());
    QVERIFY(QDir(b.out.path()).mkdir(QStringLiteral("usb")));
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.backup().submit(id, b.out.filePath(QStringLiteral("usb/wallet.dat")), b.secondDest()));
    QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));
    QVERIFY(QDir(b.out.path()).rmdir(QStringLiteral("usb")));
    b.script->release.open = true;

    const QList<QVariant> end = Finished(spies, id);
    QVERIFY(!end.isEmpty());
    QCOMPARE(end.at(1).value<Result>(), WalletBackup::Failed);
    QVERIFY2(end.at(3).toString().startsWith(QLatin1String("wallet.dat was not saved: ")), qPrintable(end.at(3).toString()));
    QCOMPARE(b.script->second_reads.load(), 0);
    QCOMPARE(b.saved(), QStringList());
}

void QmlBackupTests::destinationFull()
{
    qml_test::Watchdog watchdog("destinationFull");
    Bench b;
    b.attach();
    b.script->wallet_claims = std::numeric_limits<int64_t>::max() / 2;
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    const QList<QVariant> end = Finished(spies, id);
    QVERIFY(!end.isEmpty());
    QCOMPARE(end.at(1).value<Result>(), WalletBackup::Failed);
    QCOMPARE(end.at(2).toString(), QStringLiteral("Backup Failed"));
    QVERIFY2(end.at(3).toString().startsWith(QLatin1String("wallet.dat was not saved: ")), qPrintable(end.at(3).toString()));
    QCOMPARE(b.script->reads.load(), 0);
    QCOMPARE(b.saved(), QStringList());
}

void QmlBackupTests::coreTextIsPlain()
{
    qml_test::Watchdog watchdog("coreTextIsPlain");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    b.script->no_source = true;
    b.script->begin_error = "<b>core</b>";
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);

    QVERIFY(OpenForm(b.backup(), spies) != 0);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    SetFields(form, b.out.filePath(QStringLiteral("<i>x/wallet.dat")), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    QObject* problem = Child(form, "problemText");
    QVERIFY2(Visible(problem) && Text(problem).contains(QLatin1String("<i>x")), qPrintable(Text(problem)));
    QCOMPARE(problem->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));

    // The form can still be used.
    for (const char* name : {"walletField", "secondField", "chooseFolderButton", "cancelButton"}) {
        QVERIFY2(Visible(Child(form, name)) && Enabled(Child(form, name)), name);
    }
    SetFields(form, b.walletDest(), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    QQuickWindow* message = WaitPage("message");
    QVERIFY(message);
    QCOMPARE(message->title(), QStringLiteral("Backup Failed"));
    QCOMPARE(Text(Child(message, "noticePlainText")), QStringLiteral("<b>core</b>"));
    QCOMPARE(Child(message, "noticePlainText")->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
}

void QmlBackupTests::quitAtEveryStage_data()
{
    QTest::addColumn<QString>("stage");
    for (const char* stage : {"form", "dialog", "progress", "message"}) QTest::newRow(stage) << QString::fromLatin1(stage);
}

void QmlBackupTests::quitAtEveryStage()
{
    QFETCH(QString, stage);
    qml_test::Watchdog watchdog("quitAtEveryStage");
    qml_test::NoQuitOnLastWindow no_quit;
    QuitBench b;
    b.attach();
    b.script->hold_begin = stage == QLatin1String("progress");
    b.script->no_source = stage == QLatin1String("message");
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);

    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(id != 0);
    QQuickWindow* window = WaitPage("form");
    QVERIFY(window);
    if (stage == QLatin1String("dialog")) {
        QVERIFY(Click(Child(window, "chooseFolderButton")));
        QVERIFY(FolderDialog(window));
    } else if (stage != QLatin1String("form")) {
        SetFields(window, b.walletDest(), b.secondDest());
        QVERIFY(Click(Child(window, "saveButton")));
        window = WaitPage(qPrintable(stage));
        QVERIFY(window);
    }
    QCOMPARE(window->modality(), Qt::ApplicationModal);
    const auto before = spies.signalCounts();

    QVERIFY(qml_test::LoopReturns([&] { b.shell().requestQuit(); }, QUIT_BOUND));
    QCOMPARE(b.fe.quits, 1);
    // Hides every window first, then detaches.
    b.fe.detachModels();
    for (QWindow* top : QGuiApplication::topLevelWindows()) {
        QVERIFY2(!top->isVisible(), qPrintable(top->objectName()));
    }
    // The dialog's answer to its close makes no new form.
    if (stage == QLatin1String("dialog")) {
        QCOMPARE(host.object->findChildren<QQuickWindow*>(QStringLiteral("backupWindow")).size(), qsizetype(1));
    }
    // The copy's end must not even be queued for an adapter that is detached.
    QCoreApplication::processEvents();
    QueuedCalls calls(b.backup());
    b.script->release.open = true;
    b.worker->Drain();
    PumpFor(100ms);
    QCOMPARE(calls.count, 0);
    QCOMPARE(BackupWindows().size(), qsizetype(0));
    QCOMPARE(spies.signalCounts(), before);
    QVERIFY(!b.backup().cancel(id));
    QCOMPARE(b.saved(), QStringList());
}

void QmlBackupTests::nothingOpensAfterQuit()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::NoQuitOnLastWindow no_quit;
    {
        qml_test::Watchdog watchdog("nothingOpensAfterQuit");
        // The folder dialog is answered between the quit and the detach.
        Bench b;
        b.attach();
        Spies spies(b.backup());
        Host host(b.fe);
        QVERIFY(host.object);
        QVERIFY(OpenForm(b.backup(), spies) != 0);
        const QPointer<QQuickWindow> form(WaitPage("form"));
        QVERIFY(form);
        QVERIFY(Click(Child(form, "chooseFolderButton")));
        QVERIFY(FolderDialog(form));
        QObject* drawn = DrawnDialog(form);
        QVERIFY(drawn);
        b.shell().setQuitRequested();
        QVERIFY(QMetaObject::invokeMethod(drawn, "reject"));
        PumpFor(100ms);
        QVERIFY2(form, "a new form took the old one's place");
        QCOMPARE(host.object->findChildren<QQuickWindow*>(QStringLiteral("backupWindow")).size(), qsizetype(1));
    }
    {
        qml_test::Watchdog watchdog("nothingOpensAfterQuit");
        // The copy ends between them.
        Bench b;
        b.attach();
        b.script->hold_begin = true;
        Spies spies(b.backup());
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = OpenForm(b.backup(), spies);
        QVERIFY(b.save(id));
        QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));
        QVERIFY(WaitPage("progress"));
        b.shell().setQuitRequested();
        b.script->release.open = true;
        CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
        PumpFor(50ms);
        QCOMPARE(BackupWindows().size(), qsizetype(0));
    }
}

void QmlBackupTests::lateAnswerAfterQuit_data()
{
    QTest::addColumn<bool>("copy");
    QTest::newRow("the core's paths") << false;
    QTest::newRow("the passphrase") << true;
}

//! An answer that comes between the quit and the detach takes the backup one
//! step on, but opens no window. The detach ends it as it does with one.
void QmlBackupTests::lateAnswerAfterQuit()
{
    QFETCH(bool, copy);
    qml_test::Watchdog watchdog("lateAnswerAfterQuit");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    b.wallet->setLockState(true, true, false);
    b.script->hold_begin = true;
    Spies spies(b.backup());
    QSignalSpy unlock(&b.ops(), &WalletOpGate::unlockRequested);
    Host host(b.fe);
    QVERIFY(host.object);

    if (copy) {
        QVERIFY(OpenForm(b.backup(), spies) != 0);
        QQuickWindow* form = WaitPage("form");
        QVERIFY(form);
        SetFields(form, b.walletDest(), b.secondDest());
        QVERIFY(Click(Child(form, "saveButton")));
        QVERIFY(PumpUntil([&] { return unlock.count() == 1; }, WAIT_BOUND));
        QVERIFY(NoWindow());
        b.shell().setQuitRequested();
        QVERIFY(b.ops().answerUnlock(unlock.first().at(0).toULongLong(), QStringLiteral("old")));
        QVERIFY(PumpUntil([&] { return b.script->held.load() && spies.copy.count() == 1; }, WAIT_BOUND));
    } else {
        b.node.m_core_paths_latch = &b.node_latch;
        QVERIFY(b.backup().start() != 0);
        b.shell().setQuitRequested();
        b.node_latch.open = true;
        QVERIFY(PumpUntil([&] { return spies.form.count() == 1; }, WAIT_BOUND));
    }
    // The window would be shown from the signal itself.
    QCOMPARE(BackupWindows().size(), qsizetype(0));
    QVERIFY(b.backup().busy());
    QCOMPARE(b.latch().busy(), copy);
    QVERIFY(!b.backup().cancelling());

    const auto before = spies.signalCounts();
    b.fe.detachModels();
    QVERIFY(!b.backup().busy());
    QVERIFY(!b.latch().busy());
    b.script->release.open = true;
    b.worker->Drain();
    QCoreApplication::processEvents();
    QCOMPARE(spies.signalCounts(), before);
    QCOMPARE(b.saved(), QStringList());
}

void QmlBackupTests::closeAfterQuit_data()
{
    QTest::addColumn<QString>("page");
    for (const char* page : {"form", "progress"}) QTest::newRow(page) << QString::fromLatin1(page);
}

//! A window closed between the quit and the detach goes, and nothing is
//! cancelled. The quit itself closes no QML window.
void QmlBackupTests::closeAfterQuit()
{
    QFETCH(QString, page);
    qml_test::Watchdog watchdog("closeAfterQuit");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    b.script->hold_begin = true;
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(id != 0);
    if (page == QLatin1String("progress")) {
        QVERIFY(b.save(id));
        QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));
    }
    QQuickWindow* window = WaitPage(qPrintable(page));
    QVERIFY(window);

    b.shell().setQuitRequested();
    window->close();
    QVERIFY2(NoWindow(), "the close was refused");
    QVERIFY(!b.backup().cancelling());
    QCOMPARE(spies.finished.count(), 0);
}

void QmlBackupTests::bothMenusStart()
{
    qml_test::Watchdog watchdog("bothMenusStart");
    qml_test::NoQuitOnLastWindow no_quit;
    auto script = std::make_shared<Script>();
    qml_test::ModelHarness harness(std::make_unique<BackupWallet>(script));
    qml_test::ScopeExit reap(qml_test::ReapPool);
    auto& wallet = static_cast<BackupWallet&>(harness.wallet());
    qt_test::FakeLatch read_latch;
    wallet.m_read_latch = &read_latch;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&] {
        read_latch.open = true;
        fe.detachModels();
    });
    QVERIFY2(qml_test::Preamble(fe, harness), "the root did not load");
    Spies spies(fe.provider().walletBackup());
    const QString label = QStringLiteral("&Back Up Wallet and Settings...");

    QObject* file_item = Child(fe.rootObject(), "backupMenuItem");
    QVERIFY(file_item);
    QCOMPARE(Text(file_item), label);
    QObject* menu = Child(qml_test::MainWindow(fe), "securityActionsMenu");
    QVERIFY(menu);
    QVERIFY(!Enabled(file_item));
    QCOMPARE(menu->property("count").toInt(), 0);
    read_latch.open = true;
    QVERIFY(PumpUntil([&] { return Enabled(file_item); }, WAIT_BOUND));

    // Last in the Lock button's menu, in every state.
    for (const WalletModel::EncryptionStatus status : {WalletModel::Locked, WalletModel::Unlocked, WalletModel::UnlockedForStakingOnly,
                                                         WalletModel::Unencrypted}) {
        emit harness.wallet_model.encryptionStatusChanged(status);
        QCOMPARE(menu->property("actions").toStringList().last(), QStringLiteral("backup"));
    }
    QQuickItem* menu_item = nullptr;
    QVERIFY(QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, menu_item),
                                      Q_ARG(int, menu->property("count").toInt() - 1)));
    QVERIFY(menu_item);
    QCOMPARE(Text(menu_item), label);

    int forms = 0;
    for (QObject* item : {file_item, static_cast<QObject*>(menu_item)}) {
        QVERIFY2(Enabled(item), qPrintable(item->objectName()));
        QVERIFY(QMetaObject::invokeMethod(item, "triggered"));
        QVERIFY(PumpUntil([&] { return spies.form.count() == forms + 1; }, WAIT_BOUND));
        ++forms;
        QQuickWindow* form = WaitPage("form");
        QVERIFY(form);
        QVERIFY(form->close());
        QVERIFY(NoWindow());
        QCOMPARE(spies.finished.count(), forms);
    }
}

void QmlBackupTests::noWorker()
{
    qml_test::Watchdog watchdog("noWorker");
    qml_test::LogCapture capture;
    Bench b(/*with_worker=*/false);
    b.attach();
    Spies spies(b.backup());
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(b.save(id));
    CheckEnd(spies, id, WalletBackup::Failed, QStringLiteral("Backup Failed"), QStringLiteral("The backup could not begin."));
    QVERIFY(!b.backup().busy());
    QVERIFY(!b.latch().busy());
    QCOMPARE(spies.copy.count(), 0);
    QCOMPARE(capture.count("WalletBackup: no thread is running to make the copy"), 1);
}

void QmlBackupTests::busyRefusedAndStale()
{
    qml_test::Watchdog watchdog("busyRefusedAndStale");
    const QString title = QStringLiteral("Backup Wallet");
    const QString busy = QStringLiteral("Another wallet operation is in progress. Please try again when it has finished.");
    Bench b;
    Spies spies(b.backup());

    // Each refusal arrives after start() has returned the id.
    const quint64 unattached = b.backup().start();
    QCOMPARE(spies.finished.count(), 0);
    CheckEnd(spies, unattached, WalletBackup::NotReady, title, QString());
    b.attach();
    for (const auto owner : {WalletPromptLatch::Owner::WalletOps, WalletPromptLatch::Owner::Security}) {
        QVERIFY(b.latch().tryAcquire(owner));
        const quint64 held = b.backup().start();
        QCOMPARE(spies.finished.count(), owner == WalletPromptLatch::Owner::WalletOps ? 1 : 2);
        CheckEnd(spies, held, WalletBackup::Busy, title, busy);
        b.latch().release(owner);
    }

    // A second start leaves the open one alone, and its id reaches nothing.
    const quint64 id = OpenForm(b.backup(), spies);
    QVERIFY(id != 0);
    const quint64 again = b.backup().start();
    CheckEnd(spies, again, WalletBackup::Busy, title, busy);
    for (const quint64 stale : {again, unattached, quint64(0)}) {
        QVERIFY(!b.save(stale));
        QVERIFY(!b.backup().setFolder(stale, FolderUrl(b.out.path()), QString(), QString()));
        QVERIFY(!b.backup().cancel(stale));
    }
    QVERIFY(b.settle());
    QCOMPARE(spies.form.count(), 1);

    // The latch is taken while the form is open.
    QVERIFY(b.latch().tryAcquire(WalletPromptLatch::Owner::Security));
    QVERIFY(b.save(id));
    CheckEnd(spies, id, WalletBackup::Busy, title, busy);
    b.latch().release(WalletPromptLatch::Owner::Security);
    QVERIFY(b.settle());
    QCOMPARE(b.script->begins.load(), 0);
    QVERIFY(!b.backup().busy());
}

void QmlBackupTests::corePathsFail()
{
    {
        qml_test::Watchdog watchdog("corePathsFail");
        Bench b;
        b.attach();
        Spies spies(b.backup());
        b.node.setCorePathsThrow(DISCONNECT);
        const auto before = spies.signalCounts();
        b.backup().start();
        QVERIFY(b.settle());
        QCOMPARE(b.disconnects.load(), 1);
        QCOMPARE(spies.signalCounts(), before);
    }
    {
        qml_test::Watchdog watchdog("corePathsFail");
        Bench b;
        b.attach();
        Spies spies(b.backup());
        b.fe.callRunner().close();
        const quint64 id = b.backup().start();
        CheckEnd(spies, id, WalletBackup::NotReady, QStringLiteral("Backup Wallet"), QString());
        QVERIFY(!b.backup().busy());
    }
    {
        qml_test::Watchdog watchdog("corePathsFail");
        // Any other error is the runner's too, and fatal, as in Widgets.
        Bench b;
        b.attach();
        Spies spies(b.backup());
        b.node.setCorePathsThrow("no paths");
        const auto before = spies.signalCounts();
        b.backup().start();
        QVERIFY(b.settle());
        const auto failures = qml_test::TakeFailures();
        QCOMPARE(failures.size(), std::size_t(1));
        QCOMPARE(failures.front().first, std::string("no paths"));
        QCOMPARE(b.disconnects.load(), 0);
        QCOMPARE(spies.signalCounts(), before);
    }
    {
        qml_test::Watchdog watchdog("corePathsFail");
        // A second start while the read is held. Nothing can be cancelled yet,
        // also not after a backup that had its form.
        Bench b;
        b.attach();
        Spies spies(b.backup());
        QVERIFY(b.backup().cancel(OpenForm(b.backup(), spies)));
        b.node.m_core_paths_latch = &b.node_latch;
        const quint64 id = b.backup().start();
        const quint64 again = b.backup().start();
        CheckEnd(spies, again, WalletBackup::Busy, QStringLiteral("Backup Wallet"),
                 QStringLiteral("Another wallet operation is in progress. Please try again when it has finished."));
        QVERIFY(!b.backup().cancel(id));
        b.node_latch.open = true;
        QVERIFY(PumpUntil([&] { return spies.form.count() == 2; }, WAIT_BOUND));
        QCOMPARE(spies.form.last().at(0).toULongLong(), id);
    }
}

void QmlBackupTests::detachedWhileDeliveriesWait()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    {
        qml_test::Watchdog watchdog("detachedWhileDeliveriesWait");
        // The core's paths.
        Bench b;
        b.attach();
        Spies spies(b.backup());
        const auto before = spies.signalCounts();
        QVERIFY(b.backup().start() != 0);
        b.backup().detach();
        QVERIFY(b.settle());
        QCOMPARE(spies.signalCounts(), before);
    }
    {
        qml_test::Watchdog watchdog("detachedWhileDeliveriesWait");
        // The end of the copy.
        Bench b;
        b.attach();
        b.script->hold_begin = true;
        Spies spies(b.backup());
        const quint64 id = OpenForm(b.backup(), spies);
        QVERIFY(b.save(id));
        QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));
        b.script->release.open = true;
        b.worker->Drain();
        const auto before = spies.signalCounts();
        b.backup().detach();
        QVERIFY(b.settle());
        QCOMPARE(spies.signalCounts(), before);
        QCOMPARE(b.saved().size(), 2);
    }
}

void QmlBackupTests::frontEndWiresTheBackup()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::Watchdog watchdog("frontEndWiresTheBackup");
    qml_test::NoQuitOnLastWindow no_quit;
    QTemporaryDir out;
    auto script = std::make_shared<Script>();
    script->lost_in = "read0";
    std::optional<GuiIpcWorker> worker(std::in_place, GuiIpcWorker::Role::Modal);
    qml_test::ModelHarness harness(std::make_unique<BackupWallet>(script));
    qml_test::ScopeExit reap(qml_test::ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&] {
        fe.detachModels();
        worker.reset();
    });
    QVERIFY2(qml_test::Preamble(fe, harness), "the root did not load");
    WalletBackup& backup = fe.provider().walletBackup();
    Spies spies(backup);
    QCOMPARE(backup.folderOnly(), QFileInfo::exists(QStringLiteral("/.flatpak-info")));

    // The front end's own test of a text tells it a lost connection.
    const quint64 id = OpenForm(backup, spies);
    QVERIFY(id != 0);
    QVERIFY(backup.submit(id, out.filePath(QStringLiteral("wallet.dat")), out.filePath(QStringLiteral("second.conf"))));
    QVERIFY(PumpUntil([&] { return disconnects.load() > 0; }, WAIT_BOUND));
    QVERIFY(Settle(fe.callRunner(), &*worker));
    QCOMPARE(disconnects.load(), 1);
    QCOMPARE(spies.finished.count(), 0);
    QCOMPARE(spies.form.count(), 1);
    QCOMPARE(spies.copy.count(), 1);
}

void QmlBackupTests::formShowsItsControls_data()
{
    QTest::addColumn<bool>("other_account");
    QTest::newRow("configuration") << false;
    QTest::newRow("settings") << true;
}

void QmlBackupTests::formShowsItsControls()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(bool, other_account);
    qml_test::Watchdog watchdog("formShowsItsControls");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach(false, other_account);
    b.script->hold_begin = true;
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = OpenForm(b.backup(), spies);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);

    QCOMPARE(form->type(), Qt::Dialog);
    QVERIFY(form->flags().testFlag(Qt::WindowCloseButtonHint));
    QVERIFY(Shows(form, QStringLiteral("Backup Wallet")));
    QVERIFY(Shows(form, QStringLiteral("Where should the backup be saved? An existing file is not replaced.")));
    QVERIFY(Shows(form, QStringLiteral("Wallet file")));
    QVERIFY(Shows(form, other_account ? QStringLiteral("Settings file") : QStringLiteral("Configuration file")));
    QVERIFY(!Shows(form, other_account ? QStringLiteral("Configuration file") : QStringLiteral("Settings file")));
    QCOMPARE(Visible(Child(form, "settingsNote")), other_account);
    // From the top: each label, then its field.
    const auto label = [&](const QString& text) -> QObject* {
        for (QQuickItem* item : form->findChildren<QQuickItem*>()) {
            if (Text(item) == text && Visible(item)) return item;
        }
        return nullptr;
    };
    std::vector<QQuickItem*> column;
    for (QObject* object : {label(QStringLiteral("Wallet file")), Field(form, 0),
                            label(other_account ? QStringLiteral("Settings file") : QStringLiteral("Configuration file")), Field(form, 1)}) {
        column.push_back(qobject_cast<QQuickItem*>(object));
        QVERIFY(column.back());
    }
    const auto top = [](const QQuickItem* item) { return item->mapToScene(QPointF(0, 0)).y(); };
    QVERIFY2(PumpUntil([&] {
        return std::adjacent_find(column.begin(), column.end(), [&](QQuickItem* above, QQuickItem* below) { return top(above) >= top(below); }) == column.end();
    }, WAIT_BOUND), "a label is not above its field");
    for (int row = 0; row < 2; ++row) {
        QVERIFY(Visible(Field(form, row)));
        QVERIFY(!Field(form, row)->property("readOnly").toBool());
        QCOMPARE(FieldText(form, row), row == 0 ? b.backup().walletPath() : b.backup().secondPath());
    }
    const std::vector<std::pair<const char*, QString>> buttons{{"chooseFolderButton", QStringLiteral("Choose folder...")},
                                                               {"saveButton", QStringLiteral("Save")},
                                                               {"cancelButton", CANCEL}};
    for (const auto& [name, text] : buttons) {
        QObject* button = Child(form, name);
        QVERIFY2(Visible(button) && Enabled(button), name);
        QCOMPARE(Text(button), text);
    }
    for (const char* name : {"useFolderButton", "problemText", "progressText", "progressBar"}) {
        QVERIFY2(Child(form, name) && !Visible(Child(form, name)), name);
    }

    SetFields(form, b.walletDest(), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    QQuickWindow* progress = WaitPage("progress");
    QVERIFY(progress);
    QVERIFY(Shows(progress, QStringLiteral("Backup Wallet")));
    for (const char* name : {"progressText", "progressBar", "cancelButton"}) {
        QVERIFY2(Visible(Child(progress, name)) && Enabled(Child(progress, name)), name);
    }
    for (const char* name : {"walletField", "secondField", "chooseFolderButton", "saveButton"}) {
        QVERIFY2(Child(progress, name) && !Visible(Child(progress, name)), name);
    }
    b.script->release.open = true;
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
}

void QmlBackupTests::enterSaves_data()
{
    QTest::addColumn<int>("row");
    QTest::newRow("in the wallet's field") << 0;
    QTest::newRow("in the second field") << 1;
}

void QmlBackupTests::enterSaves()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    QFETCH(int, row);
    qml_test::Watchdog watchdog("enterSaves");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = OpenForm(b.backup(), spies);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    SetFields(form, b.walletDest(), b.secondDest());
    form->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(form, WAIT_BOUND / 1ms));
    auto* field = qobject_cast<QQuickItem*>(Field(form, row));
    QVERIFY(field);
    field->forceActiveFocus();
    QVERIFY(field->hasActiveFocus());
    qml_test::Press(form, Qt::Key_Return);
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
}

void QmlBackupTests::secondStartKeepsTheForm()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::Watchdog watchdog("secondStartKeepsTheForm");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = OpenForm(b.backup(), spies);
    const QPointer<QQuickWindow> form(WaitPage("form"));
    QVERIFY(form);

    // The refusal is told over the form, which stays.
    b.backup().start();
    QVERIFY(PumpUntil([] { return BackupWindows().size() == 2; }, WAIT_BOUND));
    QPointer<QQuickWindow> message;
    for (QQuickWindow* window : BackupWindows()) {
        if (Page(window) == QLatin1String("message")) message = window;
    }
    QVERIFY(message);
    QCOMPARE(message->title(), QStringLiteral("Backup Wallet"));
    QCOMPARE(Text(Child(message, "noticePlainText")),
             QStringLiteral("Another wallet operation is in progress. Please try again when it has finished."));
    QVERIFY(Click(Child(message, "noticeOkButton")));
    QVERIFY2(PumpUntil([&] { return message.isNull(); }, WAIT_BOUND), "the message was not destroyed");
    QVERIFY(form);
    QVERIFY(WaitPage("form") == form);

    // It still saves, and the end is told.
    SetFields(form, b.walletDest(), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
    message = WaitPage("message");
    QVERIFY(message);
    QCOMPARE(message->title(), QStringLiteral("Backup Wallet"));
    QCOMPARE(Text(Child(message, "noticePlainText")), SavedText(b.walletDest(), b.secondDest()));
}

void QmlBackupTests::longProblemFitsTheForm()
{
    qml_test::Watchdog watchdog("longProblemFitsTheForm");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    QVERIFY(OpenForm(b.backup(), spies) != 0);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    // Cancel is the last thing on the form.
    auto* cancel = qobject_cast<QQuickItem*>(Child(form, "cancelButton"));
    QVERIFY(cancel);
    const auto bottom = [&] { return cancel->mapToScene(QPointF(0, cancel->height())).y(); };
    QVERIFY(PumpUntil([&] { return bottom() <= form->height(); }, WAIT_BOUND));
    const int before = form->height();

    SetFields(form, b.out.filePath(QString(2000, QLatin1Char('x')) + QStringLiteral("/wallet.dat")), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    QVERIFY(PumpUntil([&] { return bottom() > before; }, WAIT_BOUND));
    QVERIFY2(PumpUntil([&] { return bottom() <= form->height(); }, WAIT_BOUND), "the form does not grow with its text");
}

void QmlBackupTests::backupWindowDrivesTheBackup()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::NoQuitOnLastWindow no_quit;
    const std::vector<std::pair<const char*, std::function<void(QQuickWindow*, const char*)>>> ways{
        {"button", [](QQuickWindow* window, const char* button) { QVERIFY(Click(Child(window, button))); }},
        {"close", [](QQuickWindow* window, const char*) { window->close(); }},
        {"Escape",
         [](QQuickWindow* window, const char*) {
             window->requestActivate();
             QVERIFY(QTest::qWaitForWindowActive(window, WAIT_BOUND / 1ms));
             qml_test::Press(window, Qt::Key_Escape);
         }},
    };
    for (const auto& [name, act] : ways) {
        qml_test::Watchdog watchdog("backupWindowDrivesTheBackup");
        Bench b;
        b.attach();
        Spies spies(b.backup());
        Host host(b.fe);
        QVERIFY(host.object);

        // The form: the wallet's field has the focus, and each way cancels the
        // backup.
        const quint64 first = OpenForm(b.backup(), spies);
        QQuickWindow* form = WaitPage("form");
        QVERIFY2(form, name);
        QVERIFY2(Child(form, "walletField")->property("focus").toBool(), name);
        act(form, "cancelButton");
        QVERIFY2(NoWindow(), name);
        CheckEnd(spies, first, WalletBackup::Cancelled, QString(), QString());

        // The progress: each way asks the copy to stop, and the window stays.
        b.script->hold_begin = true;
        const quint64 second = OpenForm(b.backup(), spies);
        form = WaitPage("form");
        QVERIFY2(form, name);
        SetFields(form, b.walletDest(), b.secondDest());
        QVERIFY(Click(Child(form, "saveButton")));
        QQuickWindow* progress = WaitPage("progress");
        QVERIFY2(progress, name);
        QVERIFY(PumpUntil([&] { return b.script->held.load(); }, WAIT_BOUND));
        act(progress, "cancelButton");
        PumpFor(50ms);
        QVERIFY2(b.backup().cancelling(), name);
        QVERIFY2(WaitPage("progress") == progress, name);
        QVERIFY(!Enabled(Child(progress, "cancelButton")));

        // The message: each way closes it, and nothing else follows.
        b.script->release.open = true;
        QQuickWindow* message = WaitPage("message");
        QVERIFY2(message, name);
        QCOMPARE(Finished(spies, second).at(1).value<Result>(), WalletBackup::Cancelled);
        QCOMPARE(Text(Child(message, "noticePlainText")),
                 QStringLiteral("The backup was cancelled; nothing was saved to %1.").arg(b.walletDest()));
        act(message, "noticeOkButton");
        QVERIFY2(NoWindow(), name);
        QVERIFY(b.settle());
        QVERIFY2(BackupWindows().isEmpty(), name);

        // The main window goes: a folder dialog is closed, since a native one
        // is no window the front end can hide, and no new form takes the
        // answer.
        QVERIFY(OpenForm(b.backup(), spies) != 0);
        form = WaitPage("form");
        QVERIFY(form);
        QVERIFY(Click(Child(form, "chooseFolderButton")));
        QVERIFY(FolderDialog(form));
        b.shell().notifyHideMain();
        QVERIFY(!FolderDialog(form));
        PumpFor(50ms);
        QVERIFY(WaitPage("form") == form);
        QVERIFY(b.backup().busy());
    }
}

void QmlBackupTests::progressIsShown()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::NoQuitOnLastWindow no_quit;
    // %1 is the wallet's destination and %2 the second file's. A part of -1 is
    // not known.
    struct Row {
        int hold_read;
        bool sized;
        bool empty_second;
        const char* text;
        double part;
    };
    for (const Row& row : {Row{2, true, false, "Saving %1 (1 of 2)\n4 of 12 bytes", 4.0 / 12.0},
                           Row{2, false, false, "Saving %1 (1 of 2)\n4 bytes", -1},
                           Row{4, true, false, "Saving %2 (2 of 2)\n0 of 12 bytes", 0},
                           Row{5, true, false, "Saving %2 (2 of 2)\n4 of 12 bytes", 4.0 / 12.0},
                           Row{4, true, true, "Saving %2 (2 of 2)\n0 of 0 bytes", -1}}) {
        qml_test::Watchdog watchdog("progressIsShown");
        Bench b;
        b.attach();
        b.script->hold_read = row.hold_read;
        b.script->empty_second = row.empty_second;
        if (!row.sized) b.script->wallet_claims = -1;
        Spies spies(b.backup());
        Host host(b.fe);
        QVERIFY(host.object);
        const quint64 id = OpenForm(b.backup(), spies);
        QQuickWindow* form = WaitPage("form");
        QVERIFY(form);
        SetFields(form, b.walletDest(), b.secondDest());
        QVERIFY(Click(Child(form, "saveButton")));
        QQuickWindow* progress = WaitPage("progress");
        QVERIFY(progress);

        const QString shown = QString::fromLatin1(row.text).replace(QStringLiteral("%1"), b.walletDest()).replace(QStringLiteral("%2"), b.secondDest());
        QObject* text = Child(progress, "progressText");
        QObject* bar = Child(progress, "progressBar");
        QVERIFY(text && bar);
        QVERIFY2(PumpUntil([&] { return Text(text) == shown; }, WAIT_BOUND), qPrintable(Text(text)));
        QCOMPARE(text->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
        QCOMPARE(b.backup().progress(), row.part);
        QCOMPARE(bar->property("indeterminate").toBool(), row.part < 0);
        if (row.part >= 0) QCOMPARE(bar->property("value").toDouble(), row.part);

        b.script->release.open = true;
        CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"),
                 row.empty_second ? QStringLiteral("Saved 12 bytes to %1.\nSaved 0 bytes to %2.").arg(b.walletDest(), b.secondDest())
                                  : SavedText(b.walletDest(), b.secondDest()));
        const int changes = spies.progress.count();
        QVERIFY(PollsPass());
        QCOMPARE(spies.progress.count(), changes);

        // The next copy starts with nothing of the last one, and says so until
        // its first file begins.
        b.script->hold_begin = true;
        b.script->release.open = false;
        const quint64 next = OpenForm(b.backup(), spies);
        QVERIFY(b.backup().submit(next, b.out.filePath(QStringLiteral("next.dat")), b.out.filePath(QStringLiteral("next.conf"))));
        QVERIFY(PumpUntil([&] { return spies.copy.count() == 2; }, WAIT_BOUND));
        QCOMPARE(b.backup().progress(), -1.0);
        QVERIFY(PollsPass());
        QCOMPARE(spies.progress.count(), changes + 1);
        QCOMPARE(b.backup().statusText(), QStringLiteral("Preparing the backup..."));
        QCOMPARE(b.backup().progress(), -1.0);
        b.script->release.open = true;
        QVERIFY(!Finished(spies, next).isEmpty());
    }
}

void QmlBackupTests::folderDialogReplacesTheForm()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::Watchdog watchdog("folderDialogReplacesTheForm");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    QDir out(b.out.path());
    QVERIFY(out.mkdir(QStringLiteral("start")) && out.mkdir(QStringLiteral("empty")));
    const QString start = out.filePath(QStringLiteral("start"));
    const QString empty = out.filePath(QStringLiteral("empty"));
    QVERIFY(QDir::currentPath() != start);

    const quint64 id = OpenForm(b.backup(), spies);
    QPointer<QQuickWindow> form(WaitPage("form"));
    QVERIFY(form);
    QVERIFY(!Visible(Child(form, "offeredFolder")));

    // Opens the dialog, answers it through `answer`, and waits for the form
    // that takes the old one's place.
    const auto answer = [&](const std::function<void(QObject*)>& act) {
        const QPointer<QQuickWindow> old(form);
        QVERIFY(Click(Child(form, "chooseFolderButton")));
        QVERIFY(FolderDialog(form));
        QObject* drawn = DrawnDialog(form);
        QVERIFY(drawn);
        // The working directory is not the form's folder.
        QCOMPARE(drawn->property("currentFolder").toUrl(), FolderUrl(start));
        act(drawn);
        QVERIFY2(PumpUntil([&] { return old.isNull(); }, WAIT_BOUND), "the old form was not destroyed");
        form = WaitPage("form");
        QVERIFY(form);
    };

    // Cancelled where it started: the typed texts stay, and nothing is
    // offered.
    const QString typed = QDir::toNativeSeparators(start + QStringLiteral("/mine.dat"));
    SetFields(form, typed, QStringLiteral("half a pa"));
    answer([](QObject* drawn) { QVERIFY(QMetaObject::invokeMethod(drawn, "reject")); });
    if (QTest::currentTestFailed()) return;
    QCOMPARE(FieldText(form, 0), typed);
    QCOMPARE(FieldText(form, 1), QStringLiteral("half a pa"));
    QVERIFY(!Visible(Child(form, "offeredFolder")));

    // Cancelled in another folder: that one is offered, since Qt's dialog
    // returns a folder from its list and not the one that is open.
    answer([&](QObject* drawn) {
        QVERIFY(drawn->setProperty("currentFolder", FolderUrl(empty)));
        QVERIFY(QMetaObject::invokeMethod(drawn, "reject"));
    });
    if (QTest::currentTestFailed()) return;
    QCOMPARE(FieldText(form, 0), typed);
    QVERIFY(Visible(Child(form, "offeredFolder")));
    QCOMPARE(Text(Child(form, "offeredFolder")), QDir::toNativeSeparators(empty));
    QCOMPARE(Child(form, "offeredFolder")->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QVERIFY(Visible(Child(form, "useFolderButton")));
    QCOMPARE(Text(Child(form, "useFolderButton")), QStringLiteral("Use this folder"));
    QVERIFY(Click(Child(form, "useFolderButton")));
    form = WaitPage("form");
    QVERIFY(form);
    QCOMPARE(FieldText(form, 0), QDir::toNativeSeparators(empty + QStringLiteral("/mine.dat")));
    QCOMPARE(FieldText(form, 1), QDir::toNativeSeparators(empty + QStringLiteral("/half a pa")));
    QVERIFY(!Visible(Child(form, "offeredFolder")));

    // Offered, and gone when it is taken: a new form says so and keeps the texts.
    QVERIFY(out.mkdir(QStringLiteral("gone")));
    const QString gone = out.filePath(QStringLiteral("gone"));
    SetFields(form, typed, QStringLiteral("half a pa"));
    answer([&](QObject* drawn) {
        QVERIFY(drawn->setProperty("currentFolder", FolderUrl(gone)));
        QVERIFY(QMetaObject::invokeMethod(drawn, "reject"));
    });
    if (QTest::currentTestFailed()) return;
    QVERIFY(out.rmdir(QStringLiteral("gone")));
    const QPointer<QQuickWindow> refused(form);
    QVERIFY(Click(Child(form, "useFolderButton")));
    QVERIFY2(PumpUntil([&] { return refused.isNull(); }, WAIT_BOUND), "the refused form was not replaced");
    form = WaitPage("form");
    QVERIFY(form);
    QVERIFY(Visible(Child(form, "problemText")));
    QCOMPARE(Text(Child(form, "problemText")), QStringLiteral("That is not a folder on this computer. Choose another one."));
    QCOMPARE(FieldText(form, 0), typed);
    QCOMPARE(FieldText(form, 1), QStringLiteral("half a pa"));
    QVERIFY(!Visible(Child(form, "offeredFolder")));

    // Chosen from its parent, for names typed since the form opened.
    SetFields(form, QDir::toNativeSeparators(start + QStringLiteral("/other.dat")), QString());
    answer([&](QObject* drawn) {
        QVERIFY(drawn->setProperty("selectedFolder", FolderUrl(empty)));
        QVERIFY(QMetaObject::invokeMethod(drawn, "accept"));
    });
    if (QTest::currentTestFailed()) return;
    const QString wallet = QDir::toNativeSeparators(empty + QStringLiteral("/other.dat"));
    const QString second = QDir::toNativeSeparators(empty + QStringLiteral("/gridcoinresearch.conf"));
    QCOMPARE(FieldText(form, 0), wallet);
    QCOMPARE(FieldText(form, 1), second);
    QVERIFY(!Visible(Child(form, "problemText")));
    QCOMPARE(spies.finished.count(), 0);
    QVERIFY(Click(Child(form, "saveButton")));
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(wallet, second));
}

void QmlBackupTests::offerNeedsAFolder_data()
{
    QTest::addColumn<QString>("shown");
    QTest::addColumn<bool>("offered");
    QTest::newRow("on this computer") << QStringLiteral("there") << true;
    QTest::newRow("on another computer") << QStringLiteral("smb://host/share") << false;
    QTest::newRow("gone") << QStringLiteral("missing") << false;
}

// The folder dialog is cancelled with `shown` as its folder. The button that
// takes the folder is there only with the text that names it.
void QmlBackupTests::offerNeedsAFolder()
{
    QFETCH(QString, shown);
    QFETCH(bool, offered);
    qml_test::Watchdog watchdog("offerNeedsAFolder");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    QVERIFY(QDir(b.out.path()).mkdir(QStringLiteral("there")));
    const QUrl folder = shown.contains(QLatin1String("://")) ? QUrl(shown) : FolderUrl(b.out.filePath(shown));

    QVERIFY(OpenForm(b.backup(), spies) != 0);
    const QPointer<QQuickWindow> old(WaitPage("form"));
    QVERIFY(old);
    QVERIFY(Click(Child(old, "chooseFolderButton")));
    QVERIFY(FolderDialog(old));
    QObject* drawn = DrawnDialog(old);
    QVERIFY(drawn);
    QVERIFY(drawn->setProperty("currentFolder", folder));
    QCOMPARE(drawn->property("currentFolder").toUrl(), folder);
    QVERIFY(QMetaObject::invokeMethod(drawn, "reject"));
    QVERIFY2(PumpUntil([&] { return old.isNull(); }, WAIT_BOUND), "the old form was not destroyed");

    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    QCOMPARE(Visible(Child(form, "offeredFolder")), offered);
    QCOMPARE(Visible(Child(form, "useFolderButton")), offered);
    QCOMPARE(b.backup().problem(), QString());
}

void QmlBackupTests::folderDialogBlocksTheForm()
{
    qml_test::Watchdog watchdog("folderDialogBlocksTheForm");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    const quint64 id = OpenForm(b.backup(), spies);
    QPointer<QQuickWindow> form(WaitPage("form"));
    QVERIFY(form);
    SetFields(form, b.walletDest(), b.secondDest());
    QVERIFY(Click(Child(form, "chooseFolderButton")));
    QVERIFY(FolderDialog(form));

    // Qt 6.4 draws it in the form, which must have the room for it.
    QObject* drawn = DrawnDialog(form);
    QVERIFY(drawn);
    QVERIFY(drawn->property("implicitWidth").toReal() > 0);
    QVERIFY(drawn->property("implicitWidth").toReal() <= form->width());
    QVERIFY(drawn->property("implicitHeight").toReal() <= form->height());

    // Nothing on the form takes a click.
    for (const char* button : {"saveButton", "cancelButton", "chooseFolderButton"}) {
        QVERIFY2(!Enabled(Child(form, button)), button);
    }
    // Closing the form closes the dialog only; so does Escape.
    QVERIFY(!form->close());
    QVERIFY(PumpUntil([&] { return !form && WaitPage("form"); }, WAIT_BOUND));
    form = WaitPage("form");
    QCOMPARE(FieldText(form, 0), b.walletDest());
    QVERIFY(Click(Child(form, "chooseFolderButton")));
    QVERIFY(FolderDialog(form));
    QWindow* active = nullptr;
    QVERIFY(PumpUntil([&] { return (active = QGuiApplication::focusWindow()) != nullptr; }, WAIT_BOUND));
    qml_test::Press(active, Qt::Key_Escape);
    PumpFor(100ms);
    QVERIFY2(b.backup().busy(), "Escape in the folder dialog ended the backup");
    form = WaitPage("form");
    QVERIFY(form);
    QCOMPARE(FieldText(form, 0), b.walletDest());
    QCOMPARE(spies.finished.count(), 0);

    // An answer from a form that was released does nothing: this one ends with
    // its backup while the dialog is open.
    if (!FolderDialog(form)) QVERIFY(Click(Child(form, "chooseFolderButton")));
    QVERIFY(b.backup().cancel(id));
    // Hidden at once, and destroyed later.
    QVERIFY(form);
    QVERIFY(!form->isVisible());
    QString error;
    qml_test::EvaluateIn(form, QStringLiteral("replaced({})"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(NoWindow());
    PumpFor(50ms);
    QCOMPARE(BackupWindows().size(), qsizetype(0));
}

void QmlBackupTests::backupLabelsReuseWidgetsContexts()
{
    qml_test::Watchdog watchdog("backupLabelsReuseWidgetsContexts");
    qml_test::NoQuitOnLastWindow no_quit;
    qml_test::MarkingTranslator marking({QStringLiteral("BitcoinGUI"), QStringLiteral("QObject"), QStringLiteral("OptionsDialog"),
                                         QStringLiteral("SendCoinsDialog")});
    QCoreApplication::installTranslator(&marking);
    qml_test::ScopeExit remove([&] { QCoreApplication::removeTranslator(&marking); });
    Bench b;
    b.attach(false, /*other_account=*/true);
    b.script->hold_begin = true;
    b.script->no_source = true;
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);

    const quint64 id = OpenForm(b.backup(), spies);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    QCOMPARE(form->title(), QStringLiteral("[BitcoinGUI] Backup Wallet"));
    QCOMPARE(Text(Child(form, "settingsNote")),
             QStringLiteral("[BitcoinGUI] The configuration file belongs to the administrator in this mode; the settings file is backed up instead."));
    QCOMPARE(Text(Child(form, "cancelButton")), QStringLiteral("[OptionsDialog] ") + CANCEL);
    QVERIFY(!b.backup().submit(id, b.core.filePath(QStringLiteral("wallet.dat")), b.secondDest()));
    QVERIFY(b.backup().problem().startsWith(QLatin1String("[QObject] The backup cannot be saved there: ")));
    QVERIFY(!b.backup().submit(id, b.walletDest(), b.walletDest()));
    QCOMPARE(b.backup().problem(),
             QStringLiteral("[QObject] %1 is already chosen for another file of this backup.").arg(b.walletDest()));

    QVERIFY(b.save(id));
    QVERIFY(PumpUntil([&] { return spies.copy.count() == 1; }, WAIT_BOUND));
    QCOMPARE(b.backup().statusText(), QStringLiteral("[QObject] Preparing the backup..."));
    QVERIFY(b.backup().cancel(id));
    QCOMPARE(b.backup().statusText(), QStringLiteral("[QObject] Cancelling..."));
    b.script->release.open = true;
    CheckEnd(spies, id, WalletBackup::Failed, QStringLiteral("[BitcoinGUI] Backup Failed"),
             QStringLiteral("[QObject] The backup could not begin."));

    QVERIFY(b.latch().tryAcquire(WalletPromptLatch::Owner::Security));
    const quint64 busy = b.backup().start();
    CheckEnd(spies, busy, WalletBackup::Busy, QStringLiteral("[BitcoinGUI] Backup Wallet"),
             QStringLiteral("[SendCoinsDialog] Another wallet operation is in progress. Please try again when it has finished."));
    b.latch().release(WalletPromptLatch::Owner::Security);

    // Some languages put the mnemonic after the text, in brackets.
    struct GroupTranslator : QTranslator {
        QString translate(const char* context, const char* source_text, const char* /*disambiguation*/ = nullptr, int /*n*/ = -1) const override
        {
            if (QByteArray(context) != "OptionsDialog" || QByteArray(source_text) != "&Cancel") return QString();
            return QStringLiteral("CANCEL (&C)");
        }
        bool isEmpty() const override { return false; }
    } group;
    QCoreApplication::installTranslator(&group);
    qml_test::ScopeExit remove_group([&] { QCoreApplication::removeTranslator(&group); });
    for (QQuickWindow* message : BackupWindows()) message->close();
    QVERIFY(NoWindow());
    QVERIFY(OpenForm(b.backup(), spies) != 0);
    form = WaitPage("form");
    QVERIFY(form);
    QCOMPARE(Text(Child(form, "cancelButton")), QStringLiteral("CANCEL"));
}

void QmlBackupTests::formWorksWithoutFolderDialog()
{
    if (grc_test::RunningUnderWine()) QSKIP(NO_LIST_UNDER_WINE);
    qml_test::Watchdog watchdog("formWorksWithoutFolderDialog");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    // A missing file stands for a missing QtQuick.Dialogs, so no other file may
    // import that.
    const QDir module(QStringLiteral(":/qt/qml/Gridcoin/App"));
    QStringList importers;
    for (const QString& name : module.entryList({QStringLiteral("*.qml")}, QDir::Files)) {
        if (Bytes(module.filePath(name)).contains("\nimport QtQuick.Dialogs")) importers << name;
    }
    QCOMPARE(importers, QStringList{QStringLiteral("SaveFolderDialog.qml")});
    QVERIFY(host.object->setProperty("folderDialogFile", QStringLiteral("MissingFolderDialog.qml")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("BackupWindow: no folder dialog: ")));

    const quint64 id = OpenForm(b.backup(), spies);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    QVERIFY(!Visible(Child(form, "chooseFolderButton")));
    SetFields(form, b.walletDest(), b.secondDest());
    QVERIFY(Click(Child(form, "saveButton")));
    CheckEnd(spies, id, WalletBackup::Done, QStringLiteral("Backup Wallet"), SavedText(b.walletDest(), b.secondDest()));
}

void QmlBackupTests::dialogOfTheFormIsActivated()
{
    qml_test::Watchdog watchdog("dialogOfTheFormIsActivated");
    qml_test::NoQuitOnLastWindow no_quit;
    Bench b;
    b.attach();
    Spies spies(b.backup());
    Host host(b.fe);
    QVERIFY(host.object);
    QVERIFY(OpenForm(b.backup(), spies) != 0);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);

    // Plain windows stand for the ones Qt makes: a tool window and a dialog of
    // the form, and a dialog of nobody.
    QWindow tool;
    tool.setFlags(Qt::Tool);
    tool.setTransientParent(form);
    tool.resize(100, 100);
    tool.show();
    QWindow stranger;
    stranger.setFlags(Qt::Dialog);
    stranger.resize(100, 100);
    stranger.show();
    QWindow dialog;
    dialog.setFlags(Qt::Dialog);
    dialog.setTransientParent(form);
    dialog.resize(100, 100);
    dialog.create();
    // Which window is active after the call, when the tool window was before.
    const auto raised = [&]() -> QWindow* {
        tool.requestActivate();
        if (!PumpUntil([&] { return QGuiApplication::focusWindow() == &tool; }, WAIT_BOUND)) return nullptr;
        if (!b.shell().raiseModalWindow()) return nullptr;
        PumpFor(50ms);
        return QGuiApplication::focusWindow();
    };
    QVERIFY2(raised() == form, "not the form, which has no dialog open");
    dialog.show();
    QVERIFY2(raised() == &dialog, "not the form's dialog");
    dialog.hide();
    QVERIFY2(raised() == form, "not the form, whose dialog is closed");
}

void QmlBackupTests::backupStaysAboveTheMainWindow_data()
{
    QTest::addColumn<bool>("tray");
    QTest::newRow("a tray click") << true;
    QTest::newRow("an accepted URI") << false;
}

void QmlBackupTests::backupStaysAboveTheMainWindow()
{
    QFETCH(bool, tray);
    qml_test::Watchdog watchdog("backupStaysAboveTheMainWindow");
    qml_test::NoQuitOnLastWindow no_quit;
    QTemporaryDir out;
    auto script = std::make_shared<Script>();
    script->hold_begin = true;
    std::optional<GuiIpcWorker> worker(std::in_place, GuiIpcWorker::Role::Modal);
    qml_test::ModelHarness harness(std::make_unique<BackupWallet>(script));
    qml_test::ScopeExit reap(qml_test::ReapPool);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&] {
        script->release.open = true;
        fe.detachModels();
        worker.reset();
    });
    QVERIFY2(qml_test::Preamble(fe, harness), "the root did not load");
    Spies spies(fe.provider().walletBackup());
    QQuickWindow* main = qml_test::MainWindow(fe);
    QVERIFY(main);
    const auto show = [&] {
        if (!tray) {
            emit fe.provider().sendAdapter().uriAccepted();
            return;
        }
        QString error;
        qml_test::EvaluateIn(fe.rootObject(), QStringLiteral("trayIcon.activated(SystemTrayIcon.Trigger)"), error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    };
    const auto below = [&](QWindow* top) { return qml_test::ComesBackBelow(main, top, show, WAIT_BOUND); };

    QVERIFY(OpenForm(fe.provider().walletBackup(), spies) != 0);
    QQuickWindow* form = WaitPage("form");
    QVERIFY(form);
    QVERIFY2(below(form), "the main window covers the form");

    // The folder dialog, where Qt gives it a window of its own.
    QVERIFY(Click(Child(form, "chooseFolderButton")));
    QVERIFY(FolderDialog(form));
    PumpFor(100ms);
    QWindow* dialog = nullptr;
    for (QWindow* window : QGuiApplication::topLevelWindows()) {
        if (window->isVisible() && window->transientParent() == form) dialog = window;
    }
    QVERIFY2(below(dialog ? dialog : form), "the folder dialog is not above the form");
    QVERIFY2(qml_test::ActivationStays(show), "a window below the folder dialog was activated");
    const QPointer<QQuickWindow> old(form);
    QVERIFY(QMetaObject::invokeMethod(DrawnDialog(form), "reject"));
    QVERIFY(PumpUntil([&] { return old.isNull(); }, WAIT_BOUND));
    form = WaitPage("form");
    QVERIFY(form);
    QVERIFY2(below(form), "the main window covers the new form");

    SetFields(form, out.filePath(QStringLiteral("wallet.dat")), out.filePath(QStringLiteral("second.conf")));
    QVERIFY(Click(Child(form, "saveButton")));
    QQuickWindow* progress = WaitPage("progress");
    QVERIFY(progress);
    QVERIFY2(below(progress), "the main window covers the progress");
    script->release.open = true;
    QQuickWindow* message = WaitPage("message");
    QVERIFY(message);
    QVERIFY2(below(message), "the main window covers the message");
}
