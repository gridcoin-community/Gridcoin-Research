// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2014-2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_WARNINGS_H
#define BITCOIN_WARNINGS_H

#include <string>

//! The warning for the status bar and the RPC "errors" field. A miscellaneous
//! warning (a failed disk write, research claims paused) comes first, else a
//! wrong clock, and an RPC bind conflict is appended to either. \p strFor must
//! be "statusbar".
std::string GetWarnings(std::string strFor);

#endif // BITCOIN_WARNINGS_H
