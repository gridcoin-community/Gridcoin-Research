// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_HISTORYEXPORT_H
#define BITCOIN_QT_QUICK_HISTORYEXPORT_H

#include <interfaces/wallet_tx_record.h>

#include <QString>

#include <vector>

//! Writes `records` to the file `path` as the Widgets page's export does: the
//! same columns, texts and quoting, with the amounts in `display_unit`. The label
//! is the record's snapshot. Any thread: it reads no model and calls no
//! interface.
//!
//! The file appears, or replaces an older one, only when all of it was written.
//! False otherwise, and an older file is as it was: also when `replace` is false
//! and a file is there by the end.
bool WriteHistoryCsv(const QString& path, const std::vector<TransactionRecord>& records, int display_unit, bool replace);

#endif // BITCOIN_QT_QUICK_HISTORYEXPORT_H
