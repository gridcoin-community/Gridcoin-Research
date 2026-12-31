// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/walletbackup.h>

#include <interfaces/file_transfer.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <qt/filetransferdialog.h>
#include <qt/guiipcinfo.h>
#include <qt/guiipcworker.h>
#include <qt/guilog.h>
#include <qt/guiutil.h>
#include <qt/quick/modalanswer.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <util.h>
#include <util/transfer_file.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJSEngine>
#include <QMetaObject>
#include <QStandardPaths>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <utility>

namespace {

//! How often the GUI thread looks at a running copy.
constexpr std::chrono::milliseconds PROGRESS_POLL{50};

QString BackupTitle()
{
    return QCoreApplication::translate("BitcoinGUI", "Backup Wallet");
}

QString FailedTitle()
{
    return QCoreApplication::translate("BitcoinGUI", "Backup Failed");
}

QString BusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

//! A field's text without the space around it and without one pair of quotes,
//! which Windows' "Copy as path" adds.
QString Clean(const QString& text)
{
    const QString path = text.trimmed();
    const bool quoted = path.size() >= 2 && path.startsWith(QLatin1Char('"')) && path.endsWith(QLatin1Char('"'));
    return quoted ? path.mid(1, path.size() - 2) : path;
}

//! Something has this name; a link to a missing file counts.
bool NameTaken(const QString& path)
{
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}

//! `name` in `folder`, numbered ("wallet-2.dat") while the name is taken.
QString FreePath(const QString& folder, const QString& name)
{
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    // A name that only starts with a dot has no ending.
    const QString stem = dot > 0 ? name.left(dot) : name;
    const QString ending = dot > 0 ? name.mid(dot) : QString();
    QString path = QDir(folder).filePath(name);
    for (int n = 2; NameTaken(path); ++n) {
        path = QDir(folder).filePath(stem + QLatin1Char('-') + QString::number(n) + ending);
    }
    return QDir::toNativeSeparators(path);
}

} // namespace

//! What a running copy shares with the adapter. The atomics are the progress;
//! the job writes the rest before it delivers.
struct WalletBackup::Answer : ModalAnswer<WalletBackup> {
    using ModalAnswer<WalletBackup>::ModalAnswer;

    //! Set when the first file's download begins; which file, and how much of it
    //! has arrived.
    std::atomic<bool> reported{false};
    std::atomic<std::size_t> entry{0};
    std::atomic<uint64_t> done{0};
    std::atomic<int64_t> total{-1};

    //! Empty when the core gave no files; `text` then says why, if known.
    //! Otherwise `text` is the core's error, if one ended the copy.
    std::vector<interfaces::BackupEntryResult> results;
    std::string text;
    //! The connection to the core was lost, as `text` says.
    bool lost{false};
};

WalletBackup::WalletBackup(int marker, ShellAdapter& shell, WalletOpGate& ops)
    : QObject(nullptr), m_marker(marker), m_shell(shell), m_ops(ops)
{
    m_progress_timer.setInterval(PROGRESS_POLL);
    connect(&m_progress_timer, &QTimer::timeout, this, &WalletBackup::readProgress);
}

WalletBackup::~WalletBackup()
{
    detach();
}

WalletBackup* WalletBackup::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("WalletBackup::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->walletBackup(), QJSEngine::CppOwnership);
    return &provider->walletBackup();
}

void WalletBackup::attach(interfaces::Node& node, std::shared_ptr<interfaces::Wallet> wallet, QmlCallRunner& runner,
                          const WalletPromptLatch& latch, std::function<bool(const std::string&)> is_disconnect,
                          bool folder_only)
{
    m_node = &node;
    m_wallet = std::move(wallet);
    m_runner = &runner;
    m_latch = &latch;
    m_is_disconnect = std::move(is_disconnect);
    m_folder_only = folder_only;
}

void WalletBackup::detach()
{
    // Not waited for: in the split build a call blocked in the core does not
    // see the flag, and ends when the connection is dropped, which comes later.
    if (m_answer) {
        m_answer->cancel = true;
        m_answer->Disown();
        m_answer.reset();
    }
    m_progress_timer.stop();
    m_open_id.reset();
    m_wallet.reset();
}

quint64 WalletBackup::start()
{
    const quint64 id = ++m_next_id;
    Result refusal = NotReady;
    if (m_wallet) {
        // Any holder of the latch: nobody should fill in a form for nothing.
        // It is not held while the form is open.
        if (m_open_id || m_latch->busy()) {
            refusal = Busy;
        } else {
            auto paths = std::make_shared<interfaces::CorePaths>();
            if (m_runner->postSerial([node = m_node, paths] { *paths = node->getCorePaths(); },
                                     [this, paths] { deliverPaths(*paths); })) {
                m_open_id = id;
                m_phase = Phase::Reading;
                return id;
            }
        }
    }
    QMetaObject::invokeMethod(
        this, [this, id, refusal] { emit finished(id, refusal, BackupTitle(), refusal == Busy ? BusyText() : QString()); },
        Qt::QueuedConnection);
    return id;
}

void WalletBackup::Field::moveTo(const QString& folder, const QString& text)
{
    // An untouched suggestion is made again from its own name, so a number it
    // needed in one folder does not follow it to the next.
    if (text != suggested) {
        const QFileInfo info(Clean(text));
        name = info.isDir() || info.fileName().isEmpty() ? core_name : info.fileName();
    }
    path = suggested = FreePath(folder, name);
}

void WalletBackup::deliverPaths(const interfaces::CorePaths& paths)
{
    // Detached while this delivery was queued.
    if (!m_open_id) return;
    m_core_files = BackupGuardFiles(paths);
    m_core_datadir = fs::path(paths.datadir);
    // The configuration file is then the administrator's, holds the RPC
    // password, and the core will not send it.
    m_settings_instead = m_shell.ipcInfo().core_other_account;

    // Only the name of the core's file: its folder is never suggested.
    const auto field = [](const std::string& core_path, const char* fallback) {
        const QString name = GUIUtil::boostPathToQString(core_path.empty() ? fs::path(fallback) : fs::path(core_path).filename());
        return Field{name, name, QString(), QString()};
    };
    m_wallet_file = field(paths.wallet_file, "wallet.dat");
    m_second_file = m_settings_instead ? field(paths.settings_file, GRIDCOIN_SETTINGS_FILENAME)
                                       : field(paths.config_file, GRIDCOIN_CONF_FILENAME);
    if (!m_folder_only) {
        const QString documents = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        const QString folder = QFileInfo(documents).isDir() ? documents : QDir::homePath();
        m_wallet_file.moveTo(folder, QString());
        m_second_file.moveTo(folder, QString());
    }
    m_problem.clear();
    m_phase = Phase::Form;
    emit formChanged();
    emit formRequested(*m_open_id);
}

QUrl WalletBackup::startFolder(const QString& path) const
{
    const QFileInfo info(Clean(path));
    const bool usable = info.isAbsolute() && QFileInfo(info.absolutePath()).isDir();
    return QUrl::fromLocalFile(usable ? info.absolutePath() : QDir::homePath());
}

QString WalletBackup::localFolder(const QUrl& url) const
{
    const QString folder = url.toLocalFile();
    return QFileInfo(folder).isDir() ? QDir::toNativeSeparators(QDir::cleanPath(folder)) : QString();
}

bool WalletBackup::setFolder(quint64 id, const QUrl& folder, const QString& wallet, const QString& second)
{
    if (!atForm(id)) return false;
    const QString local = localFolder(folder);
    if (local.isEmpty()) {
        m_wallet_file.path = wallet;
        m_second_file.path = second;
        m_problem = tr("That is not a folder on this computer. Choose another one.");
    } else {
        m_wallet_file.moveTo(local, wallet);
        m_second_file.moveTo(local, second);
        m_problem.clear();
    }
    emit formChanged();
    return !local.isEmpty();
}

bool WalletBackup::checkPath(const QString& text, const fs::path* first, fs::path& dest)
{
    const QFileInfo info(Clean(text));
    if (!info.isAbsolute()) {
        m_problem = tr("Enter a full path: the folder and the file name.");
        return false;
    }
    if (!QFileInfo(info.absolutePath()).isDir()) {
        m_problem = tr("The folder %1 does not exist.").arg(QDir::toNativeSeparators(info.absolutePath()));
        return false;
    }
    const QString path = QDir::toNativeSeparators(info.filePath());
    dest = GUIUtil::qstringToBoostPath(path);
    std::string error;
    if (!interfaces::CheckDestination(dest, m_core_files, m_core_datadir, error)) {
        m_problem = QObject::tr("The backup cannot be saved there: %1").arg(QString::fromStdString(error));
        return false;
    }
    // This sees through a link in a folder that exists, but takes two new
    // names that differ only in case for two files, also where the disk does
    // not; the copy then refuses the second. Its text speaks of the core's
    // files, so it is not shown.
    if (first && !interfaces::CheckDestination(dest, {*first}, {}, error)) {
        m_problem = QObject::tr("%1 is already chosen for another file of this backup.").arg(path);
        return false;
    }
    if (NameTaken(path)) {
        m_problem = tr("%1 already exists. Choose another name.").arg(path);
        return false;
    }
    return true;
}

bool WalletBackup::submit(quint64 id, const QString& wallet, const QString& second)
{
    if (!atForm(id)) return false;
    m_wallet_file.path = wallet;
    m_second_file.path = second;
    m_problem.clear();
    m_dests.assign(2, fs::path());
    const bool accepted = checkPath(wallet, nullptr, m_dests[0]) && checkPath(second, &m_dests[0], m_dests[1]);
    emit formChanged();
    if (!accepted) return false;

    m_phase = Phase::Unlocking;
    m_gate_id = m_ops.begin(
        CapabilityKind::Backup, [this](quint64) { startCopy(); },
        [this](quint64, WalletOpGate::Result) { finish(Cancelled); });
    // The latch was taken while the form was open, or the runner is closed.
    if (m_gate_id == 0) finish(Busy, BackupTitle(), BusyText());
    return true;
}

bool WalletBackup::cancelling() const
{
    return m_answer && m_answer->cancel;
}

bool WalletBackup::cancel(quint64 id)
{
    if (atForm(id)) {
        finish(Cancelled);
        return true;
    }
    if (m_open_id != id || !m_answer) return false;
    m_answer->cancel = true;
    m_status_text = QObject::tr("Cancelling...");
    m_progress = -1;
    emit progressChanged();
    return true;
}

void WalletBackup::startCopy()
{
    const auto answer = std::make_shared<Answer>(*this);
    const uint8_t items = static_cast<uint8_t>(interfaces::BackupItem::Wallet) |
                          static_cast<uint8_t>(m_settings_instead ? interfaces::BackupItem::Settings
                                                                  : interfaces::BackupItem::Config);

    const auto download = [answer](interfaces::FileSource& src, uint32_t entry, const interfaces::FileEntryInfo& info,
                                   const fs::path& dest) {
        answer->entry = entry;
        answer->done = 0;
        answer->total = info.size;
        answer->reported = true;
        const interfaces::ProgressFn progress = [&answer](uint64_t done, int64_t) { answer->done = done; };
        try {
            return interfaces::DownloadEntry(src, entry, dest, progress, answer->cancel,
                                             interfaces::FILE_TRANSFER_CHUNK_BYTES,
                                             util::TransferTempFile::Replace::Never);
        } catch (...) {
            // An outcome like any other, so that the files saved before it are
            // still named.
            interfaces::TransferOutcome failed;
            failed.message = "the transfer failed";
            return failed;
        }
    };

    // The job reaches this object only through the answer, so it can outlive
    // the detach and the object itself.
    auto job = [wallet = m_wallet, answer, items, dests = m_dests, download, is_disconnect = m_is_disconnect] {
        try {
            // The source goes on this thread: the core then deletes its copies.
            const std::unique_ptr<interfaces::FileSource> source = wallet->beginBackup(items, answer->text);
            if (source) answer->results = interfaces::DownloadBackupEntries(*source, dests, download);
        } catch (const std::exception& e) {
            answer->text = e.what();
        } catch (...) {
            answer->text = "the transfer failed";
        }
        // Logged here, because after a lost connection or at quit nobody is
        // told.
        std::string saved;
        for (const interfaces::BackupEntryResult& result : answer->results) {
            if (result.skipped) continue;
            if (result.outcome.status == interfaces::TransferStatus::Ok) {
                saved += (saved.empty() ? "" : ", ") + result.dest.string();
            } else if (result.outcome.status == interfaces::TransferStatus::SourceError) {
                answer->text = result.outcome.message;
            }
        }
        answer->lost = is_disconnect(answer->text);
        GUILogPrintf("WalletBackup: the copy ended%s; saved: %s", answer->lost ? " with a lost connection" : "",
                     saved.empty() ? "nothing" : saved);
        answer->Deliver([](WalletBackup& backup) { backup.deliverCopy(); });
    };

    GuiIpcWorker* const worker = GuiIpcWorker::Current(GuiIpcWorker::Role::Modal);
    if (!worker || !worker->Post(std::move(job)).valid()) {
        GUILogPrintf("WalletBackup: no thread is running to make the copy");
        finish(Failed, FailedTitle(), QObject::tr("The backup could not begin."));
        return;
    }
    m_answer = answer;
    m_phase = Phase::Copying;
    m_status_text = QObject::tr("Preparing the backup...");
    m_progress = -1;
    m_progress_timer.start();
    emit progressChanged();
    emit copyStarted(*m_open_id);
}

void WalletBackup::readProgress()
{
    if (m_answer->cancel || !m_answer->reported) return;
    const std::size_t entry = m_answer->entry;
    const uint64_t done = m_answer->done;
    const int64_t total = m_answer->total;

    const QString count = QString::number(static_cast<qulonglong>(done));
    m_status_text = QObject::tr("Saving %1 (%2 of %3)")
                        .arg(GUIUtil::boostPathToQString(m_dests[entry]), QString::number(static_cast<qulonglong>(entry + 1)),
                             QString::number(static_cast<qulonglong>(m_dests.size()))) +
                    QLatin1Char('\n') +
                    (total < 0 ? QObject::tr("%1 bytes").arg(count)
                               : QObject::tr("%1 of %2 bytes").arg(count, QString::number(static_cast<qlonglong>(total))));
    m_progress = total > 0 ? std::min(1.0, static_cast<double>(done) / static_cast<double>(total)) : -1;
    emit progressChanged();
}

void WalletBackup::deliverCopy()
{
    // Detached while this delivery was queued.
    if (!m_answer) return;
    m_progress_timer.stop();
    const std::shared_ptr<Answer> answer = std::exchange(m_answer, nullptr);

    if (answer->lost) {
        // Thrown again on the serial lane, so that the runner's one policy
        // sees it and quits. The backup stays open until the detach. A refused
        // post means the module is already going.
        (void)m_runner->postSerial([text = answer->text] { throw std::runtime_error(text); }, {});
        return;
    }
    if (answer->results.empty()) {
        finish(Failed, FailedTitle(),
               answer->text.empty() ? QObject::tr("The backup could not begin.") : QString::fromStdString(answer->text));
        return;
    }
    bool failed = false;
    const QString text = BackupResultText(answer->results, failed);
    // A cancel ends the copy, so only the last result can be one.
    const bool cancelled = answer->results.back().outcome.status == interfaces::TransferStatus::Cancelled;
    finish(failed ? Failed : cancelled ? Cancelled : Done, failed ? FailedTitle() : BackupTitle(), text);
}

void WalletBackup::finish(Result result, const QString& title, const QString& text)
{
    const quint64 id = *m_open_id;
    m_open_id.reset();
    // Does nothing for 0, or for a request the gate has ended itself.
    m_ops.end(std::exchange(m_gate_id, 0));
    emit finished(id, result, title, text);
}
