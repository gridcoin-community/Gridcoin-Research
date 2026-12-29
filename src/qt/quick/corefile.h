// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_COREFILE_H
#define BITCOIN_QT_QUICK_COREFILE_H

#include <QString>

#include <string>

class ShellAdapter;

//! Opens one of the core's files in the system's handler, as
//! GUIUtil::openCoreFile does, with its message boxes replaced by
//! ShellAdapter::notifyCoreMessage, never modal. `what` is the file's translated
//! name. Returns false when the file was not opened, after a call to
//! notifyCoreMessage.
bool OpenCoreFile(ShellAdapter& shell, const std::string& core_path, bool core_other_account, const QString& what);

#endif // BITCOIN_QT_QUICK_COREFILE_H
