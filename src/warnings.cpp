// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2014-2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "warnings.h"

#include <rpc/bind_policy.h>
#include "util.h"
#include <util/check.h>

std::string GetWarnings(std::string strFor)
{
    // Every caller asks for the status bar's text.
    Assert(strFor == "statusbar");

    std::string strStatusBar;

    // Misc warnings like out of disk space and clock is wrong
    if (strMiscWarning != "")
    {
        strStatusBar = strMiscWarning;
    }
    else if (const std::string clock_warning = GetCurrentClockWarning(); !clock_warning.empty())
    {
        strStatusBar = clock_warning;
    }

    // RPC bind conflicts are shown alongside whatever else is being reported.
    if (const std::string rpc_warning = GetRPCBindWarning(); !rpc_warning.empty()) {
        strStatusBar = strStatusBar.empty() ? rpc_warning : strStatusBar + "; " + rpc_warning;
    }

    return strStatusBar;
}
