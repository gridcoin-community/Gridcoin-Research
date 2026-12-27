// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_QT_MRCSTATUS_H
#define GRIDCOIN_QT_MRCSTATUS_H

#include "interfaces/mrc.h"

#include <QString>

class QLabel;
class MRCModel;

namespace GRC {

//! The labeled readouts both MRC surfaces render — the tab (MRCPage) and the
//! dialog (MRCRequestPage). Filling them from one function keeps the tab and
//! the dialog from drifting apart as the model's figures change; a surface
//! that has no widget for one of them passes nullptr, and each keeps its own
//! extras (the dialog's fee-boost controls and per-status switch, the tab's
//! history rail) in its own code.
struct MRCStatusDisplay
{
    QLabel* output_limit = nullptr;
    QLabel* queue_count = nullptr;
    QLabel* head_fee = nullptr;
    QLabel* tail_fee = nullptr;
    QLabel* pay_limit_fee = nullptr;
    QLabel* total_fee = nullptr;
    QLabel* net_payout = nullptr;
    QLabel* zone = nullptr;
    QLabel* payable_in = nullptr;
    QLabel* pay_window = nullptr;
    QLabel* stake_eta = nullptr;
};

//! Fills the display labels from the model's current figures.
//! \p display_unit is a BitcoinUnits::Unit. Pure pass-through of the model's
//! push/quote state: takes no locks and runs no core read.
void UpdateMRCStatus(MRCModel& model, const MRCStatusDisplay& display,
                     int display_unit);

//! A duration as both surfaces say it: "13 d 19 h", "4 h 12 m", "7 m".
QString FormatMRCDuration(int64_t seconds);

//! The caption for what submitting now would do, consensus-wise. The zone is
//! the shared interfaces::MRCSubmitZone; the wording is unchanged from the
//! dialog's, so nothing leaves the translation catalogue.
QString MRCSubmitZoneText(interfaces::MRCSubmitZone zone);

} // namespace GRC

#endif // GRIDCOIN_QT_MRCSTATUS_H
