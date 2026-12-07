// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/mrcpage.h"

std::vector<MrcPageSection> MrcPageSections()
{
    return {MrcPageSection::QueueFees,
            MrcPageSection::ClaimTiming,
            MrcPageSection::Controls,
            MrcPageSection::History};
}
