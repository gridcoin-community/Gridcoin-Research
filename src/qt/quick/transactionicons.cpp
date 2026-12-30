// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/transactionicons.h>

#include <interfaces/wallet_tx_record.h>

#include <algorithm>

QString TransactionTypeIcon(int type, int mined_type)
{
    switch (type) {
    case TransactionRecord::Generated:
        switch (mined_type) {
        case GRC::MinedType::POS: return QStringLiteral("qrc:/icons/events/ic_event_yellow.svg");
        case GRC::MinedType::POR: return QStringLiteral("qrc:/icons/events/ic_event_purple.svg");
        case GRC::MinedType::ORPHANED: return QStringLiteral("qrc:/icons/generic/ic_alert.svg");
        case GRC::MinedType::POS_SIDE_STAKE_RCV: return QStringLiteral("qrc:/icons/events/ic_event_yellow_green.svg");
        case GRC::MinedType::POR_SIDE_STAKE_RCV: return QStringLiteral("qrc:/icons/events/ic_event_purple_green.svg");
        case GRC::MinedType::POS_SIDE_STAKE_SEND: return QStringLiteral("qrc:/icons/events/ic_event_yellow_red.svg");
        case GRC::MinedType::POR_SIDE_STAKE_SEND: return QStringLiteral("qrc:/icons/events/ic_event_purple_red.svg");
        case GRC::MinedType::MRC_RCV: return QStringLiteral("qrc:/icons/events/ic_event_purple_green.svg");
        case GRC::MinedType::MRC_SEND: return QStringLiteral("qrc:/icons/events/ic_event_purple_red.svg");
        case GRC::MinedType::SUPERBLOCK: return QStringLiteral("qrc:/icons/events/superblock.svg");
        default: return QStringLiteral("qrc:/icons/generic/ic_help.svg");
        }
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::RecvFromOther:
        return QStringLiteral("qrc:/icons/events/ic_event_green.svg");
    case TransactionRecord::SendToAddress:
    case TransactionRecord::SendToOther:
        return QStringLiteral("qrc:/icons/events/ic_event_red.svg");
    case TransactionRecord::BeaconAdvertisement:
        return QStringLiteral("qrc:/icons/events/ic_event_beacon.svg");
    case TransactionRecord::Poll:
    case TransactionRecord::Vote:
        return QStringLiteral("qrc:/icons/events/ic_event_voting.svg");
    case TransactionRecord::MRC:
        return QStringLiteral("qrc:/icons/events/ic_event_mrc.svg");
    case TransactionRecord::Message:
        return QStringLiteral("qrc:/icons/events/ic_event_message.svg");
    default:
        return QStringLiteral("qrc:/icons/events/ic_event_green_red.svg");
    }
}

QString TransactionStatusIcon(int status, int step)
{
    // No default case, so the compiler reports a new status.
    int level = 0;
    switch (static_cast<TransactionStatus::Status>(status)) {
    case TransactionStatus::OpenUntilDate:
    case TransactionStatus::OpenUntilBlock:
    case TransactionStatus::Offline:
    case TransactionStatus::Unconfirmed:
    case TransactionStatus::MaturesWarning:
        level = 1;
        break;
    case TransactionStatus::Confirming:
    case TransactionStatus::Immature:
        level = std::clamp(step + 1, 2, 5);
        break;
    case TransactionStatus::Confirmed:
        level = 6;
        break;
    case TransactionStatus::Conflicted:
    case TransactionStatus::NotAccepted:
        return QStringLiteral("qrc:/icons/generic/ic_alert.svg");
    }
    // Zero only for a number that is no status.
    if (level == 0) return QString();
    return QStringLiteral("qrc:/icons/transactionlevels/ic_tran_lv%1.svg").arg(level);
}
