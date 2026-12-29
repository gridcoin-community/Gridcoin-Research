// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_WALLETBACKUP_H
#define BITCOIN_QT_QUICK_WALLETBACKUP_H

#include <fs.h>

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QtGlobal>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class ShellAdapter;
class WalletOpGate;
class WalletPromptLatch;

namespace interfaces {
class Node;
class Wallet;
struct CorePaths;
} // namespace interfaces

//! The QML singleton `WalletBackup`: saves the wallet file and the
//! configuration file, or the settings file when the core runs as another
//! account, as BitcoinGUI::backupWallet does. QmlProvider owns it.
//!
//! The core's paths are read on the call runner's serial lane. The copy runs
//! on the modal GuiIpcWorker, because the core first copies the wallet, which
//! takes as long as the wallet is large; it may still run when detach()
//! returns. A backup never holds a quit, and never replaces a file.
class WalletBackup : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(WalletBackup)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QString walletPath READ walletPath NOTIFY formChanged)
    Q_PROPERTY(QString secondPath READ secondPath NOTIFY formChanged)
    Q_PROPERTY(bool settingsInstead READ settingsInstead NOTIFY formChanged)
    Q_PROPERTY(bool folderOnly READ folderOnly NOTIFY formChanged)
    Q_PROPERTY(QString problem READ problem NOTIFY formChanged)
    Q_PROPERTY(bool cancelling READ cancelling NOTIFY progressChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY progressChanged)
    Q_PROPERTY(double progress READ progress NOTIFY progressChanged)

public:
    enum Result {
        NotReady,  //!< Unattached, or the runner refused the call.
        Busy,      //!< A backup, wallet operation or passphrase prompt is open,
                   //!< or the runner refused the read before the passphrase.
        Cancelled, //!< At the form, at the passphrase or during the copy.
        Failed,    //!< The copy did not begin, or a file was not saved.
        Done
    };
    Q_ENUM(Result)

    //! `shell` and `ops` must outlive this object.
    WalletBackup(int marker, ShellAdapter& shell, WalletOpGate& ops);
    ~WalletBackup() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static WalletBackup* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! The node, the runner and the latch, which is only read, must outlive
    //! the matching detach(). The wallet is shared: a copy still running after
    //! the detach keeps it. `is_disconnect` recognises a lost connection by an
    //! exception's text. `folder_only`: a typed path could lead into the
    //! sandbox the application runs in, so the form only offers the dialog.
    void attach(interfaces::Node& node, std::shared_ptr<interfaces::Wallet> wallet, QmlCallRunner& runner,
                const WalletPromptLatch& latch, std::function<bool(const std::string&)> is_disconnect,
                bool folder_only);
    //! Drops the open backup and the wallet without a signal. A copy still
    //! running is cancelled and not waited for. Called after the runner was
    //! drained. Safe on an adapter that was never attached.
    void detach();

    //! Starts a backup and returns its id. finished(id, ...) comes later, from
    //! the event loop, but not for a backup that detach() drops, nor after an
    //! error that goes to the runner's policy: a lost connection, or any
    //! exception from reading the core's paths or while WalletOps asks for the
    //! passphrase. The backup then stays open until detach().
    Q_INVOKABLE quint64 start();
    //! Moves the form's two paths, given as they are in its fields, to
    //! `folder`. False, with `problem` set, when it is no local folder.
    Q_INVOKABLE bool setFolder(quint64 id, const QUrl& folder, const QString& wallet, const QString& second);
    //! Checks both paths and goes on. False, with `problem` set and nothing
    //! written, when one is refused.
    Q_INVOKABLE bool submit(quint64 id, const QString& wallet, const QString& second);
    //! Ends the backup at its form, or asks its copy to stop: the backup then
    //! finishes when the copy has returned, unless the connection was lost.
    //! False, and nothing done, at any other time; the two above do nothing
    //! unless the backup is at its form.
    Q_INVOKABLE bool cancel(quint64 id);
    //! Where a folder dialog starts for a field that holds `path`.
    Q_INVOKABLE QUrl startFolder(const QString& path) const;
    //! The local folder `url` names, or an empty string.
    Q_INVOKABLE QString localFolder(const QUrl& url) const;

    int marker() const { return m_marker; }
    //! A backup is open. C++ only.
    bool busy() const { return m_open_id.has_value(); }
    QString walletPath() const { return m_wallet_file.path; }
    QString secondPath() const { return m_second_file.path; }
    bool settingsInstead() const { return m_settings_instead; }
    bool folderOnly() const { return m_folder_only; }
    QString problem() const { return m_problem; }
    bool cancelling() const;
    QString statusText() const { return m_status_text; }
    //! The part of the current file that has arrived, or -1 when not known.
    double progress() const { return m_progress; }

signals:
    void formChanged();
    void progressChanged();
    void formRequested(quint64 id);
    void copyStarted(quint64 id);
    //! `text` is plain text, and empty when there is nothing to tell.
    void finished(quint64 id, WalletBackup::Result result, const QString& title, const QString& text);

private:
    struct Answer;
    enum class Phase { Reading, Form, Unlocking, Copying };

    //! One file's field on the form.
    struct Field {
        QString core_name;
        //! The name `suggested` was made from, before it was numbered.
        QString name;
        QString suggested;
        QString path;

        //! Suggests a free name in `folder` for the field's text: the name the
        //! user typed, or the core's when the text names no file.
        void moveTo(const QString& folder, const QString& text);
    };

    bool atForm(quint64 id) const { return m_open_id == id && m_phase == Phase::Form; }
    void deliverPaths(const interfaces::CorePaths& paths);
    //! Reads a field's text into `dest`. `first` is null, or the other file's
    //! path. False with `m_problem` set.
    bool checkPath(const QString& text, const fs::path* first, fs::path& dest);
    void startCopy();
    void readProgress();
    void deliverCopy();
    void finish(Result result, const QString& title = QString(), const QString& text = QString());

    const int m_marker;
    ShellAdapter& m_shell;
    WalletOpGate& m_ops;
    interfaces::Node* m_node{nullptr};
    std::shared_ptr<interfaces::Wallet> m_wallet;
    QmlCallRunner* m_runner{nullptr};
    const WalletPromptLatch* m_latch{nullptr};
    std::function<bool(const std::string&)> m_is_disconnect;
    bool m_folder_only{false};
    quint64 m_next_id{0};

    std::optional<quint64> m_open_id;
    Phase m_phase{Phase::Reading};
    quint64 m_gate_id{0};
    //! The core's own files and its data directory, where no backup may go.
    std::vector<fs::path> m_core_files;
    fs::path m_core_datadir;
    bool m_settings_instead{false};
    Field m_wallet_file;
    Field m_second_file;
    QString m_problem;
    std::vector<fs::path> m_dests;
    //! What the running copy shares with this object; null when none runs.
    std::shared_ptr<Answer> m_answer;
    QString m_status_text;
    double m_progress{-1};
    QTimer m_progress_timer;
};

static_assert(!std::is_default_constructible_v<WalletBackup>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_WALLETBACKUP_H
