// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "mrcstatus.h"

#include "bitcoinunits.h"
#include "mrcmodel.h"

#include <QLabel>
#include <QObject>
#include <QString>

namespace GRC {

QString FormatMRCDuration(int64_t seconds)
{
    const int64_t days = seconds / 86400;
    const int64_t hours = (seconds % 86400) / 3600;
    const int64_t minutes = (seconds % 3600) / 60;

    if (days > 0) return QObject::tr("%1 d %2 h").arg(days).arg(hours);
    if (hours > 0) return QObject::tr("%1 h %2 m").arg(hours).arg(minutes);
    return QObject::tr("%1 m").arg(minutes);
}

QString MRCSubmitZoneText(interfaces::MRCSubmitZone zone)
{
    switch (zone) {
    case interfaces::MRCSubmitZone::REJECTED:
        return QObject::tr("Rejected: inside half the cooldown");
    case interfaces::MRCSubmitZone::ZERO_PAYOUT:
        return QObject::tr("Accepted, but the fee takes the whole accrual");
    case interfaces::MRCSubmitZone::PAYABLE:
        return QObject::tr("Payable");
    case interfaces::MRCSubmitZone::UNKNOWN:
        break;
    }

    return QObject::tr("Unknown");
}

void UpdateMRCStatus(MRCModel& model, const MRCStatusDisplay& display,
                     int display_unit)
{
    const auto set = [](QLabel* label, const QString& text) {
        if (label) {
            label->setText(text);
        }
    };

    set(display.output_limit, QString::number(model.getMRCOutputLimit()));
    set(display.queue_count, QString::number(model.getMRCQueueLength()));

    if (model.getMRCQueueLength() > 0) {
        set(display.head_fee,
            BitcoinUnits::formatWithUnit(display_unit, model.getMRCQueueHeadFee()));
        set(display.tail_fee,
            BitcoinUnits::formatWithUnit(display_unit, model.getMRCQueueTailFee()));
    } else {
        set(display.head_fee, QObject::tr("N/A"));
        set(display.tail_fee, QObject::tr("N/A"));
    }

    // A zero-length queue makes the >= test vacuously true against the pre-push
    // output-limit default of 0, printing the CAmount-max pay-limit sentinel as
    // a fee figure. Any push that populates the length also populates the fee.
    if (model.getMRCQueueLength() > 0 &&
        model.getMRCQueueLength() >= model.getMRCOutputLimit()) {
        set(display.pay_limit_fee,
            BitcoinUnits::formatWithUnit(display_unit, model.getMRCQueuePayLimitFee()));
    } else {
        set(display.pay_limit_fee, QObject::tr("N/A"));
    }

    // The fee and net payout the request would carry; while a quote is
    // outstanding these are not yet the boost's figures.
    if (model.isQuoteUpdating()) {
        set(display.total_fee, QObject::tr("Updating..."));
        set(display.net_payout, QObject::tr("Updating..."));
    } else {
        set(display.total_fee,
            BitcoinUnits::formatWithUnit(display_unit, model.getMRCTotalFee()));
        set(display.net_payout,
            BitcoinUnits::formatWithUnit(display_unit, model.getMRCNetPayout()));
    }

    // Claim and stake timing: consensus facts side by side, no verdicts.
    set(display.zone, MRCSubmitZoneText(model.getMRCSubmitZone()));

    const int64_t payable_in = model.getMRCSecondsUntilPayable();
    set(display.payable_in, payable_in >= 0 ? FormatMRCDuration(payable_in)
                                            : QObject::tr("N/A"));

    set(display.pay_window, model.isMRCWithinPayWindow() ? QObject::tr("Yes")
                                                         : QObject::tr("No"));

    // Not actively staking, GetEstimatedTimetoStake returns 0 by design; a
    // literal "0 m" would read as "about to stake now". Say what it means, as
    // the tray's "not available" does.
    const double etts_seconds = model.hasEstimatedTimeToStake()
                                    ? model.getEstimatedTimeToStakeSeconds()
                                    : 0.0;
    set(display.stake_eta, etts_seconds > 0
                               ? FormatMRCDuration(static_cast<int64_t>(etts_seconds))
                               : QObject::tr("No estimate"));
}

} // namespace GRC
