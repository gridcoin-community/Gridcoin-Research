// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TRANSACTIONICONS_H
#define BITCOIN_QT_QUICK_TRANSACTIONICONS_H

#include <QString>

//! The icon for a record's type and mined type: the table of Ziggy Schulz's
//! GetIconForTransaction, with its default mined case pointing at the help
//! icon the carried tree has.
QString TransactionTypeIcon(int type, int mined_type);

//! The icon for a transaction's live status (TransactionStatus::Status) and
//! progress step (TransactionTableModel::StatusStepRole).
QString TransactionStatusIcon(int status, int step);

#endif // BITCOIN_QT_QUICK_TRANSACTIONICONS_H
