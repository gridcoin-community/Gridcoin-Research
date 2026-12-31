// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/corefile.h>

#include <qt/guiutil.h>
#include <qt/quick/shelladapter.h>

#include <QCoreApplication>
#include <QDesktopServices>
#include <QProcess>
#include <QStringList>
#include <QUrl>

bool OpenCoreFile(ShellAdapter& shell, const std::string& core_path, bool core_other_account, const QString& what)
{
    // GUIUtil::openCoreFile, with its message boxes replaced by the root's
    // message window, which shows plain text as they do. Not modal, so the
    // root writes the message to the GUI log.
    const QString path = QString::fromStdString(core_path);
    const QString caption = QCoreApplication::translate("QObject", "Core %1").arg(what);
    switch (GUIUtil::DecideCoreFileOpen(core_other_account, fs::path(core_path))) {
    case GUIUtil::OpenAction::ShowAdminMessage:
        shell.notifyCoreMessage(caption, GUIUtil::AdminReadMessage(what, path), false);
        return false;
    case GUIUtil::OpenAction::Missing:
        shell.notifyCoreMessage(
            caption, QCoreApplication::translate("QObject", "The file %1 does not exist yet.").arg(path), false);
        return false;
    case GUIUtil::OpenAction::OpenFile:
        break;
    }
    // Each handler is tried only when the one before it failed.
    bool opened = QDesktopServices::openUrl(QUrl::fromLocalFile(path));
#ifdef Q_OS_WIN
    if (!opened) {
        opened = QProcess::startDetached(QStringLiteral("C:\\Windows\\system32\\notepad.exe"), QStringList{path});
    }
#endif
#ifdef Q_OS_MACOS
    if (!opened) {
        opened = QProcess::startDetached(QStringLiteral("/usr/bin/open"), QStringList{QStringLiteral("-t"), path});
    }
#endif
    if (!opened) {
        shell.notifyCoreMessage(
            QCoreApplication::translate("QObject", "File Association Error"),
            QCoreApplication::translate("QObject", "Unable to open the %1. Please check your operating system file "
                                                   "associations.")
                .arg(what),
            false);
        return false;
    }
    return true;
}
