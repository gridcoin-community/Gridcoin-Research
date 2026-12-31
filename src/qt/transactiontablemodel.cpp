#include "transactiontablemodel.h"
#include "qt/guilog.h"
#include "guiutil.h"
#include "interfaces/wallet_tx_record.h"
#include "guiconstants.h"
#include "walletmodel.h"
#include "optionsmodel.h"
#include "addresstablemodel.h"
#include "bitcoinunits.h"
#include "util.h"

#include <QLocale>
#include <QList>
#include <QColor>
#include <QIcon>
#include <QDateTime>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

// Amount column is right-aligned it contains numbers
static int column_alignments[] = {
        Qt::AlignLeft|Qt::AlignVCenter,
        Qt::AlignLeft|Qt::AlignVCenter,
        Qt::AlignLeft|Qt::AlignVCenter,
        Qt::AlignLeft|Qt::AlignVCenter,
        Qt::AlignRight|Qt::AlignVCenter
    };

// This model holds no per-row state: it is a stateless formatter (formatRole and
// its helpers). The ordered transaction store lives producer-side in
// GRC::WalletTxStore; the windowed views (OverviewTxModel / DetailedTxModel) hold
// only the slice they display and render it through formatRole here.

TransactionTableModel::TransactionTableModel(WalletModel *parent):
        QObject(parent),
        walletModel(parent)
{
    columns << QString() << tr("Date") << tr("Type") << tr("Address") << tr("Amount");
}

TransactionTableModel::~TransactionTableModel()
{
}

int TransactionTableModel::columnCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return columns.length();
}

QVariant TransactionTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if(orientation == Qt::Horizontal)
    {
        if(role == Qt::DisplayRole)
        {
            return columns[section];
        }
        else if (role == Qt::TextAlignmentRole)
        {
            return column_alignments[section];
        } else if (role == Qt::ToolTipRole)
        {
            switch(section)
            {
            case Status:
                return tr("Transaction status. Hover over this field to show number of confirmations.");
            case Date:
                return tr("Date and time that the transaction was received.");
            case Type:
                return tr("Type of transaction.");
            case ToAddress:
                return tr("Destination address of transaction.");
            case Amount:
                return tr("Amount removed from or added to balance.");
            }
        }
    }
    return QVariant();
}

QString TransactionTableModel::formatTxStatus(const TransactionRecord *wtx) const
{
    QString status;

    // Depth and maturity progress are derived from the pushed tip height, not read from
    // the snapshot: the producer no longer re-sends a record when only those moved (#3059;
    // GRC::DisplayTxStatus). The height is WalletModel::getChainHeight(), the height PUSHED
    // to the GUI in the wallet event stream (ChainTipChangedPayload) and cached on the GUI
    // thread -- never a read of the cs_main-guarded core nBestHeight, since the render path
    // must not take a core lock (process-separation invariant). Before the first tip event
    // the cached height is 0, and an unset snapshot has cur_num_blocks -1; in both cases
    // the snapshot is shown as-is.
    const TransactionStatus shown = GRC::DisplayTxStatus(wtx->status, walletModel->getChainHeight());

    switch(shown.status)
    {
    case TransactionStatus::OpenUntilBlock:
        status = tr("Open for %n more block(s)","",shown.open_for);
        break;
    case TransactionStatus::OpenUntilDate:
        status = tr("Open until %1").arg(GUIUtil::dateTimeStr(shown.open_for));
        break;
    case TransactionStatus::Offline:
        status = tr("Offline");
        break;
    case TransactionStatus::Unconfirmed:
        status = tr("Unconfirmed");
        break;
    case TransactionStatus::Confirming:
        status = tr("Confirming (%1 of %2 recommended confirmations)<br>").arg(shown.depth).arg(TransactionRecord::RecommendedNumConfirmations);
        break;
    case TransactionStatus::Confirmed:
        // A Confirmed tx is not in the per-tip refresh set at all (PR4-fix A), so without
        // the derivation its count would freeze at the threshold.
        status = tr("Confirmed (%1 confirmations)").arg(shown.depth);
        break;
    case TransactionStatus::Conflicted:
        status = tr("Conflicted");
        break;
    case TransactionStatus::Immature:
        status = tr("Immature (%1 confirmations, will be available after %2)<br>").arg(shown.depth).arg(shown.depth + shown.matures_in);
        break;
    case TransactionStatus::MaturesWarning:
        status = tr("This block was not received by any other nodes<br> and will probably not be accepted!");
        break;
    case TransactionStatus::NotAccepted:
        status = tr("Generated but not accepted");
        break;
    }

    return status;
}

QString TransactionTableModel::formatTxDate(const TransactionRecord *wtx) const
{
    if(wtx->time)
    {
        return GUIUtil::dateTimeStr(wtx->time);
    }
    else
    {
        return QString();
    }
}

/* Return the label followed by a space when there is one, then the address
   when there is no label, the display-addresses option is set or this is a
   tooltip. The label is *record_label when one is given (a record's
   snapshot), otherwise the address book's.
 */
QString TransactionTableModel::lookupAddress(const std::string &address, bool tooltip, const std::string *record_label) const
{
    QString label = record_label
        ? QString::fromStdString(*record_label)
        : walletModel->getAddressTableModel()->labelForAddress(QString::fromStdString(address));
    QString description;
    if(!label.isEmpty())
    {
        description += label + QString(" ");
    }

	if(label.isEmpty() || walletModel->getOptionsModel()->getDisplayAddresses() || tooltip)
    {
        description += QString::fromStdString(address);
    }

    return description;
}

QString TransactionTableModel::formatTxType(const TransactionRecord *wtx)
{
    switch(wtx->type)
    {
    case TransactionRecord::RecvWithAddress:
        return tr("Received with");
    case TransactionRecord::RecvFromOther:
        return tr("Received from");
    case TransactionRecord::SendToAddress:
    case TransactionRecord::SendToOther:
        return tr("Sent to");
    case TransactionRecord::SendToSelf:
        return tr("Payment to yourself");
    case TransactionRecord::Generated:
        {
            switch (wtx->status.generated_type)
            {
            case GRC::MinedType::POS:
                return tr("Mined - PoS");
            case GRC::MinedType::POR:
                return tr("Mined - PoS+RR");
            case GRC::MinedType::ORPHANED:
                return tr("Mined - Orphaned");
            case GRC::MinedType::POS_SIDE_STAKE_RCV:
                return tr("PoS Side Stake Received");
            case GRC::MinedType::POR_SIDE_STAKE_RCV:
                return tr("PoS+RR Side Stake Received");
            case GRC::MinedType::POS_SIDE_STAKE_SEND:
                return tr("PoS Side Stake Sent");
            case GRC::MinedType::POR_SIDE_STAKE_SEND:
                return tr("PoS+RR Side Stake Sent");
            case GRC::MinedType::MRC_RCV:
                return tr("MRC Payment Received");
            case GRC::MinedType::MRC_SEND:
                return tr("MRC Payment Sent");
            case GRC::MinedType::SUPERBLOCK:
                return tr("Mined - Superblock");
            default:
                return tr("Mined - Unknown");
            }
    }
    case TransactionRecord::BeaconAdvertisement:
        return tr("Beacon Advertisement");
    case TransactionRecord::Poll:
        return tr("Poll");
    case TransactionRecord::Vote:
        return tr("Vote");
    case TransactionRecord::MRC:
        return tr("Manual Rewards Claim Request");
    case TransactionRecord::Message:
        return tr("Message");
    default:
        return QString();
    }
}


QVariant TransactionTableModel::txAddressDecoration(const TransactionRecord *wtx) const
{
    switch(wtx->type)
    {
    case TransactionRecord::Generated:
    {
        switch (wtx->status.generated_type)
        {
        case GRC::MinedType::POS:
            return QIcon(":/icons/tx_pos");
        case GRC::MinedType::POR:
            return QIcon(":/icons/tx_por");
        case GRC::MinedType::ORPHANED:
            return QIcon(":/icons/transaction_conflicted");
        case GRC::MinedType::POS_SIDE_STAKE_RCV:
            return QIcon(":/icons/tx_pos_ss");
        case GRC::MinedType::POR_SIDE_STAKE_RCV:
            return QIcon(":/icons/tx_por_ss");
        case GRC::MinedType::POS_SIDE_STAKE_SEND:
            return QIcon(":/icons/tx_pos_ss_sent");
        case GRC::MinedType::POR_SIDE_STAKE_SEND:
            return QIcon(":/icons/tx_por_ss_sent");
        case GRC::MinedType::MRC_RCV:
            return QIcon(":/icons/tx_por_ss");
        case GRC::MinedType::MRC_SEND:
            return QIcon(":/icons/tx_por_ss_sent");
        case GRC::MinedType::SUPERBLOCK:
            return QIcon(":/icons/superblock");
        default:
            return QIcon(":/icons/transaction_0");
        }
    }
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::RecvFromOther:
        return QIcon(":/icons/tx_input");
    case TransactionRecord::SendToAddress:
    case TransactionRecord::SendToOther:
        return QIcon(":/icons/tx_output");
    case TransactionRecord::BeaconAdvertisement:
        return QIcon(":/icons/tx_contract_beacon");
    case TransactionRecord::Poll:
    case TransactionRecord::Vote:
        return QIcon(":/icons/tx_contract_voting");
    case TransactionRecord::MRC:
        return QIcon(":/icons/tx_contract_mrc");
    case TransactionRecord::Message:
        return QIcon(":/icons/message");
    default:
        return QIcon(":/icons/tx_inout");
    }
    return QVariant();
}

QString TransactionTableModel::formatTxToAddress(const TransactionRecord *wtx, bool tooltip, bool record_label) const
{
    // With record_label the label is the record's snapshot, not the address book's.
    const std::string *label = record_label ? &wtx->label : nullptr;
    switch(wtx->type)
    {
    case TransactionRecord::RecvFromOther:
    case TransactionRecord::SendToOther:
        return QString::fromStdString(wtx->address);
   case TransactionRecord::RecvWithAddress:
    case TransactionRecord::SendToAddress:
    case TransactionRecord::Generated:
        return lookupAddress(wtx->address, tooltip, label);
    case TransactionRecord::SendToSelf:
    case TransactionRecord::Message:
        return lookupAddress(wtx->address, tooltip, label);
    default:
        return tr("(n/a)");
    }
}

QVariant TransactionTableModel::addressColor(const TransactionRecord *wtx) const
{
    // Show addresses without label in a less visible color
    switch(wtx->type)
    {
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::SendToAddress:
    case TransactionRecord::Generated:
        {
        QString label = walletModel->getAddressTableModel()->labelForAddress(QString::fromStdString(wtx->address));
        if(label.isEmpty())
            return COLOR_BAREADDRESS;
        } break;
    case TransactionRecord::SendToSelf:
        return COLOR_BAREADDRESS;
    default:
        break;
    }
    return QVariant();
}

QString TransactionTableModel::formatTxAmount(const TransactionRecord *wtx, bool showUnconfirmed) const
{
    QString str = BitcoinUnits::format(walletModel->getOptionsModel()->getDisplayUnit(), wtx->credit + wtx->debit);
    if(showUnconfirmed)
    {
        if(!wtx->status.countsForBalance)
        {
            str = QString("[") + str + QString("]");
        }
    }
    return QString(str);
}

QVariant TransactionTableModel::txStatusDecoration(const TransactionRecord *wtx) const
{
    // Derived progress, as in formatTxStatus (#3059).
    const TransactionStatus shown = GRC::DisplayTxStatus(wtx->status, walletModel->getChainHeight());

    switch(shown.status)
    {
    case TransactionStatus::OpenUntilBlock:
    case TransactionStatus::OpenUntilDate:
        return QColor(64,64,255);
    case TransactionStatus::Offline:
        return QColor(192,192,192);
    case TransactionStatus::Unconfirmed:
        return QIcon(":/icons/transaction_0");
    case TransactionStatus::Confirming:
        switch(shown.depth)
        {
        case 1: return QIcon(":/icons/transaction_1");
        case 2: return QIcon(":/icons/transaction_2");
        case 3: return QIcon(":/icons/transaction_3");
        case 4: return QIcon(":/icons/transaction_4");
        default: return QIcon(":/icons/transaction_5");
        };
    case TransactionStatus::Confirmed:
        return QIcon(":/icons/transaction_confirmed");
    case TransactionStatus::Conflicted:
        return QIcon(":/icons/transaction_conflicted");
    case TransactionStatus::Immature: {
        int total = shown.depth + shown.matures_in;
        int part = (shown.depth * 4 / total) + 1;
        return QIcon(QString(":/icons/transaction_%1").arg(part));
        }
    case TransactionStatus::MaturesWarning:
    case TransactionStatus::NotAccepted:
        return QIcon(":/icons/transaction_0");
    }
    return QColor(0,0,0);
}

QString TransactionTableModel::typeName(TransactionRecord::Type type)
{
    // The translated names stay GUI-side: the record itself crosses the
    // multiprocess boundary and has no Qt in it. QObject::tr keeps the strings'
    // original translation context so shipped locale files keep working.
    switch (type) {
    case TransactionRecord::Other:                 return QObject::tr("Other");
    case TransactionRecord::Generated:             return QObject::tr("Mined");
    case TransactionRecord::SendToAddress:         return QObject::tr("Sent to Address");
    case TransactionRecord::SendToOther:           return QObject::tr("Sent to Other");
    case TransactionRecord::RecvWithAddress:       return QObject::tr("Received with Address");
    case TransactionRecord::RecvFromOther:         return QObject::tr("Received from Other");
    case TransactionRecord::SendToSelf:            return QObject::tr("Self");
    case TransactionRecord::BeaconAdvertisement:   return QObject::tr("Beacon Advertisements");
    case TransactionRecord::Poll:                  return QObject::tr("Polls");
    case TransactionRecord::Vote:                  return QObject::tr("Votes");
    case TransactionRecord::Message:               return QObject::tr("Messages");
    case TransactionRecord::MRC:                   return QObject::tr("MRCs");
    }

    // Unreachable: the switch covers every Type (and has no default so
    // -Wswitch flags a new enumerator).
    return QString{};
}

int TransactionTableModel::statusStep(const TransactionRecord *rec) const
{
    const TransactionStatus shown = GRC::DisplayTxStatus(rec->status, walletModel->getChainHeight());

    int64_t step = 0;
    if (shown.status == TransactionStatus::Confirming) {
        step = std::clamp<int64_t>(shown.depth, 1, 5);
    } else if (shown.status == TransactionStatus::Immature) {
        const int64_t depth = shown.depth;
        const int64_t total = depth + shown.matures_in;
        step = total > 0 ? std::clamp<int64_t>(depth * 4 / total + 1, 1, 5) : 1;
    }
    return static_cast<int>(step);
}

QString TransactionTableModel::formatPlainStatus(const TransactionRecord *rec) const
{
    QString status = formatTxStatus(rec);
    status.replace(QStringLiteral("<br>"), QStringLiteral("\n"));
    while (status.endsWith(QLatin1Char('\n'))) {
        status.chop(1);
    }
    return status;
}

QString TransactionTableModel::formatRowSummary(const TransactionRecord *rec, bool record_label) const
{
    return tr("%1, %2 %3, amount %4, %5")
        .arg(formatTxDate(rec),
             formatTxType(rec),
             formatTxToAddress(rec, true, record_label),
             formatTxAmount(rec),
             rec->status.countsForBalance ? tr("confirmed") : tr("unconfirmed"));
}

QString TransactionTableModel::formatTooltip(const TransactionRecord *rec, bool record_label) const
{
    QString tooltip = (record_label ? formatPlainStatus(rec) : formatTxStatus(rec)) +
                      QString("\n") + formatTxType(rec);
    if(rec->type==TransactionRecord::RecvFromOther || rec->type==TransactionRecord::SendToOther ||
       rec->type==TransactionRecord::SendToAddress || rec->type==TransactionRecord::RecvWithAddress)
    {
        tooltip += QString(" ") + formatTxToAddress(rec, true, record_label);
    }

    QString explanation = formatTxTypeExplanation(rec);
    if (!explanation.isEmpty()) {
        tooltip += QString(": ") + explanation;
    }

    return tooltip;
}

QString TransactionTableModel::formatTxTypeExplanation(const TransactionRecord *rec) const
{
    if (rec->type == TransactionRecord::Generated) {
        switch (rec->status.generated_type) {
        case GRC::MinedType::POS:
            return tr("Earned by staking a block (Proof of Stake).");
        case GRC::MinedType::POR:
            return tr("Earned by staking a block with BOINC research rewards (Proof of Stake + Research Rewards).");
        case GRC::MinedType::SUPERBLOCK:
            return tr("Earned by staking a superblock.");
        case GRC::MinedType::ORPHANED:
            return tr("This staked block was orphaned and did not become part of the chain.");
        case GRC::MinedType::POS_SIDE_STAKE_RCV:
            return tr("Side stake received from another staker's Proof of Stake reward.");
        case GRC::MinedType::POR_SIDE_STAKE_RCV:
            return tr("Side stake received from another staker's research reward.");
        case GRC::MinedType::POS_SIDE_STAKE_SEND:
            return tr("Your staking reward automatically allocated this side stake; no manual send occurred.");
        case GRC::MinedType::POR_SIDE_STAKE_SEND:
            return tr("Your research staking reward automatically allocated this side stake; no manual send occurred.");
        case GRC::MinedType::MRC_RCV:
            return tr("MRC payment received from a staker who included your MRC claim.");
        case GRC::MinedType::MRC_SEND:
            return tr("Your staked block automatically paid this MRC claim; no manual send occurred.");
        default:
            return tr("Mined transaction of unknown type.");
        }
    }

    switch (rec->type) {
    case TransactionRecord::SendToAddress:
    case TransactionRecord::SendToOther:
        return tr("Funds sent to another address.");
    case TransactionRecord::RecvWithAddress:
    case TransactionRecord::RecvFromOther:
        return tr("Funds received.");
    case TransactionRecord::SendToSelf:
        return tr("Payment to yourself (e.g. change consolidation).");
    case TransactionRecord::BeaconAdvertisement:
        return tr("Beacon advertisement linking your CPID to your wallet.");
    case TransactionRecord::Poll:
        return tr("On-chain poll creation transaction.");
    case TransactionRecord::Vote:
        return tr("On-chain vote transaction.");
    case TransactionRecord::Message:
        return tr("On-chain message transaction.");
    case TransactionRecord::MRC:
        return tr("Manual Rewards Claim request submitted to the network.");
    case TransactionRecord::Other:
        return tr("Transaction with mixed inputs and outputs.");
    default:
        return QString();
    }
}

QVariant TransactionTableModel::formatRole(const TransactionRecord *rec, int columnInt, int role) const
{
    // Public helper (per-view consumers call it too): validate the column so an
    // out-of-range value cannot index column_alignments[] out of bounds or land in
    // an undefined ColumnIndex. A runtime check rather than an assert: a bad
    // column from a caller yields an empty QVariant instead of aborting the
    // process, and the guard still holds if asserts are disabled.
    if (!rec || columnInt < Status || columnInt > Amount) {
        return QVariant();
    }
    const auto column = static_cast<ColumnIndex>(columnInt);
    switch (role) {
    case Qt::DecorationRole:
        switch (column) {
        case Status:
            return txStatusDecoration(rec);
        case Date: return {};
        case Type: return {};
        case ToAddress:
            return txAddressDecoration(rec);
        case Amount: return {};
        } // no default case, so the compiler can warn about missing cases
        assert(false);
        return {};
    case Qt::DisplayRole:
        switch (column) {
        case Status: return {};
        case Date:
            return formatTxDate(rec);
        case Type:
            return formatTxType(rec);
        case ToAddress:
            return formatTxToAddress(rec, false);
        case Amount:
            return formatTxAmount(rec);
        } // no default case, so the compiler can warn about missing cases
        assert(false);
        return {};
    case Qt::EditRole:
        // Edit role is used for sorting, so return the unformatted values
        switch (column) {
        case Status:
            return QString::fromStdString(rec->status.sortKey);
        case Date:
            // qint64: int64_t is `long` on LP64, which QVariant cannot take.
            return qint64{rec->time};
        case Type:
            return formatTxType(rec);
        case ToAddress:
            return formatTxToAddress(rec, true);
        case Amount:
            return qint64{rec->credit + rec->debit};
        } // no default case, so the compiler can warn about missing cases
        assert(false);
        return {};
    case Qt::ToolTipRole:
        return formatTooltip(rec);
    case Qt::AccessibleTextRole:
        // For screen readers (issue #2604). Column 0 (Status) returns a full row
        // description so QListView consumers (e.g. OverviewPage's recent-transactions
        // list, which displays only the Status column with a custom delegate that
        // composes multiple roles visually) get a meaningful announcement instead of
        // silence. Other columns return "<header>: <value>" so QTableView consumers
        // (transaction history) get contextual per-cell navigation.
        switch (column) {
        case Status:
            return formatRowSummary(rec);
        case Date:
            return tr("Date: %1").arg(formatTxDate(rec));
        case Type:
            return tr("Type: %1").arg(formatTxType(rec));
        case ToAddress:
            return tr("Address: %1").arg(formatTxToAddress(rec, true));
        case Amount:
            return tr("Amount: %1").arg(formatTxAmount(rec));
        } // no default case, so the compiler can warn about missing cases
        assert(false);
        return {};
    case Qt::TextAlignmentRole:
        return column_alignments[columnInt];
    case Qt::ForegroundRole:
        // Non-confirmed (but not immature) as transactions are grey
        if(!rec->status.countsForBalance && rec->status.status != TransactionStatus::Immature)
        {
            return COLOR_UNCONFIRMED;
        }
        if(columnInt == Amount && (rec->credit+rec->debit) < 0)
        {
            return COLOR_NEGATIVE;
        }
        if(columnInt == ToAddress)
        {
            return addressColor(rec);
        }
        break;
    case TypeRole:
        return rec->type;
    case DateRole:
        return QDateTime::fromSecsSinceEpoch(rec->time);
    case AddressRole:
        return QString::fromStdString(rec->address);
    case LabelRole:
        return walletModel->getAddressTableModel()->labelForAddress(QString::fromStdString(rec->address));
    case AmountRole:
        return qint64{rec->credit + rec->debit};
    case TxIDRole:
        return QString::fromStdString(rec->getTxID());
    case ConfirmedRole:
        return rec->status.countsForBalance;
    case FormattedAmountRole:
        return formatTxAmount(rec, false);
    case StatusRole:
        return rec->status.status;
    case GeneratedTypeRole:
        return static_cast<int>(rec->status.generated_type);
    case RecordAddressTextRole:
        return formatTxToAddress(rec, false, true);
    case LiveStatusRole:
        return static_cast<int>(GRC::DisplayTxStatus(rec->status, walletModel->getChainHeight()).status);
    case StatusStepRole:
        return statusStep(rec);
    case StatusTextRole:
        return formatPlainStatus(rec);
    case RecordToolTipRole:
        return formatTooltip(rec, true);
    case RecordSummaryRole:
        return formatRowSummary(rec, true);
    case RecordLabelRole:
        return QString::fromStdString(rec->label);
    }
    return QVariant();
}

