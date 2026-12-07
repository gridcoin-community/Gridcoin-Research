// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/mrctabpage.h"

#include "bitcoinamountfield.h"
#include "bitcoinunits.h"
#include "interfaces/wallet_tx_filter.h"
#include "interfaces/wallet_tx_source.h"
#include "mrcmodel.h"
#include "mrchistoryrows.h"
#include "optionsmodel.h"
#include "qt/decoration.h"
#include "qt/guiutil.h"
#include "qt/guilog.h"
#include "walletmodel.h"

#include <QFont>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QStringList>
#include <QTableWidget>
#include <QVBoxLayout>

#include <iterator>
#include <memory>

QString MrcTabPage::queueFeesCaption(int field)
{
    switch (field) {
    case PayLimit:    return tr("MRC Request Pay Limit per Block");
    case QueueLength: return tr("Number of All MRC Requests in Queue");
    case HeadFee:     return tr("MRC Fee @ Head of Queue");
    case PayLimitFee: return tr("MRC Fee @ Pay Limit Position in Queue");
    case TailFee:     return tr("MRC Fee @ Tail of Queue");
    case Position:    return tr("Your Projected MRC Request Position in Queue");
    case MinimumFee:  return tr("Your MRC Calculated Minimum Fee");
    case TotalFee:    return tr("Total MRC Fee");
    case NetPayout:   return tr("Net Payout After Fee");
    default:          return QString();
    }
}

MrcTabPage::MrcTabPage(QWidget* parent)
    : QWidget(parent)
{
    QVBoxLayout* page_layout = new QVBoxLayout(this);

    // The page title. "MRC" is the owner-approved nav word, shown here in the
    // Overview-style header position.
    QLabel* title = new QLabel(tr("MRC"), this);
    QFont title_font = title->font();
    title_font.setPointSizeF(title_font.pointSizeF() * 1.3);
    title->setFont(title_font);
    page_layout->addWidget(title);

    // MrcPageSection::QueueFees -- the queue and fee figures with the submit
    // controls (MrcControl::FeeBoostField, UpdateButton, SubmitButton and
    // WarningMarker).
    QGroupBox* queue_fees = new QGroupBox(tr("Queue & fees"), this);
    QVBoxLayout* queue_fees_layout = new QVBoxLayout(queue_fees);

    QGridLayout* figures = new QGridLayout();
    for (int field = 0; field < FieldCount; ++field) {
        figures->addWidget(new QLabel(queueFeesCaption(field), queue_fees), field, 0);
        m_queue_fees_values[field] = new QLabel(tr("N/A"), queue_fees);
        m_queue_fees_values[field]->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        figures->addWidget(m_queue_fees_values[field], field, 1);
    }
    queue_fees_layout->addLayout(figures);

    // #3615 extension point (MrcPageSection::ClaimTiming): the claim-decision
    // timing rows -- "Claim cooldown status", "Fee fits next block's pay
    // slots", and the "Time until a claim pays a positive amount" vs
    // "Estimated time to stake (63% chance)" comparison -- render between the
    // figures grid and the controls row once the MRCSnapshot timing fields
    // (seconds_until_payable and friends, reserved at ordinals @18 onward)
    // reach the GUI through interfaces::MRC. This base has no timing data, so
    // no rows and no strings are added here.

    // The controls row: fee boost, Update, Submit, and the warning marker
    // (no OK/Close). Buttons and captions reuse the request dialog's strings.
    QHBoxLayout* controls = new QHBoxLayout();
    controls->addWidget(new QLabel(tr("MRC Fee Boost"), queue_fees));
    m_fee_boost = new BitcoinAmountField(queue_fees);
    controls->addWidget(m_fee_boost);
    m_update_button = new QPushButton(tr("Update"), queue_fees);
    controls->addWidget(m_update_button);
    m_submit_button = new QPushButton(tr("Submit"), queue_fees);
    m_submit_button->setEnabled(false); // until a model reports the request submittable
    controls->addWidget(m_submit_button);
    m_warning_marker = new QLabel(queue_fees);
    m_warning_marker->setPixmap(GRC::ScaleIcon(this, ":/icons/warning", 16));
    m_warning_marker->hide();
    controls->addWidget(m_warning_marker);
    controls->addStretch(1);
    queue_fees_layout->addLayout(controls);

    page_layout->addWidget(queue_fees);

    // MrcPageSection::History -- the MRC History rail. One row per claim,
    // newest first, with the per-row mrc_* component line in the trailing
    // column (the labels are the RPC field names, built by
    // BuildMrcHistoryRows). The first four column headers are the existing
    // transaction-table headers; the component line has no header.
    QGroupBox* history = new QGroupBox(tr("MRC History"), this);
    QVBoxLayout* history_layout = new QVBoxLayout(history);

    m_history_table = new QTableWidget(0, 5, history);
    QStringList headers;
    headers << QString() << tr("Date") << tr("Type") << tr("Address") << tr("Amount") << QString();
    m_history_table->setHorizontalHeaderLabels(headers);
    m_history_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_history_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_history_table->verticalHeader()->setVisible(false);
    m_history_table->horizontalHeader()->setStretchLastSection(true);
    m_history_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    history_layout->addWidget(m_history_table);

    page_layout->addWidget(history, 1);
    page_layout->addStretch(0);

    connect(m_update_button, &QPushButton::clicked, this, [this] {
        if (m_mrc_model) {
            // The model refreshes itself on every push and quote; this asks
            // the core for a push now.
            m_mrc_model->requestUpdate();
        }
        refreshQueueFees();
    });
    connect(m_fee_boost, &BitcoinAmountField::textChanged, this, [this] {
        if (!m_mrc_model) return;
        CAmount fee_boost = m_fee_boost->value();
        m_mrc_model->setMRCFeeBoost(fee_boost);
        // The model signals the change, which updates the figures.
    });
    connect(m_submit_button, &QPushButton::clicked, this, &MrcTabPage::submitMrc);
}

void MrcTabPage::setWalletModel(WalletModel* walletModel)
{
    if (m_wallet_model == walletModel) {
        return;
    }

    if (m_wallet_model) {
        QObject::disconnect(m_wallet_model, nullptr, this, nullptr);

        // Detach (GuiFrontEnd::detachModels -> detachWallet ->
        // BitcoinGUI::setWalletModel(nullptr)): drop the GRC::VIEW_MRC cursor
        // NOW, while the node-side WalletTxSource is still alive -- the
        // OverviewTxModel teardown contract.
        try {
            m_wallet_model->txSource().unregisterView(GRC::VIEW_MRC);
        } catch (const std::exception& e) {
            // Multiprocess teardown after the node connection dropped: the
            // remote cursor died with the core, so this proxy call throws.
            // Swallow -- a detach must not propagate. See OverviewTxModel.
            GUILogPrint(GUILogCategory::VERBOSE, "MrcTabPage: unregisterView skipped: %s", e.what());
        } catch (...) {
            GUILogPrint(GUILogCategory::VERBOSE, "MrcTabPage: unregisterView skipped: non-standard exception");
        }
    }

    m_wallet_model = walletModel;
    m_history_table->setRowCount(0);

    if (!m_wallet_model) {
        return;
    }

    // Register the page's server-side view: only the generated records (the
    // stake events carrying the MRC payment outputs and, on own stakes, the
    // foundation fee output) and the wallet's own claim requests, newest
    // first. Inactive (conflicted / not accepted) rows are masked.
    GRC::FilterSpec spec;
    spec.type_mask = GRC::TypeBit(TransactionRecord::Generated)
                   | GRC::TypeBit(TransactionRecord::MRC);
    spec.show_inactive = false;
    m_wallet_model->txSource().registerView(GRC::VIEW_MRC, spec, GRC::TXCOL_DATE, GRC::TXSORT_DESC);

    connect(m_wallet_model, &WalletModel::walletEventsDrained,
            this, [this] { refreshHistory(); });

    refreshHistory();
}

void MrcTabPage::setMRCModel(MRCModel* mrcModel)
{
    if (m_mrc_model == mrcModel) {
        return;
    }

    if (m_mrc_model) {
        QObject::disconnect(m_mrc_model, nullptr, this, nullptr);
    }

    m_mrc_model = mrcModel;

    if (!m_mrc_model) {
        refreshQueueFees();
        return;
    }

    connect(m_mrc_model, &MRCModel::mrcChanged, this, [this] { refreshQueueFees(); });
    connect(m_mrc_model, &MRCModel::walletStatusChangedSignal, this, [this] { refreshQueueFees(); });
    connect(m_mrc_model, &MRCModel::submitFinished, this, [this] {
        // Mirror the request dialog: a submitted claim resets the boost.
        m_fee_boost->setValue(CAmount{0});
        refreshQueueFees();
    });
    connect(m_mrc_model, &MRCModel::blockFeesResolved, this, [this] { refreshHistory(); });

    refreshQueueFees();
}

void MrcTabPage::refreshQueueFees()
{
    const QString na = tr("N/A");
    int display_unit = BitcoinUnits::BTC;
    if (m_wallet_model && m_wallet_model->getOptionsModel()) {
        display_unit = m_wallet_model->getOptionsModel()->getDisplayUnit();
    }

    if (!m_mrc_model) {
        for (int field = 0; field < FieldCount; ++field) {
            m_queue_fees_values[field]->setText(na);
        }
        m_submit_button->setEnabled(false);
        m_warning_marker->hide();
        return;
    }

    m_queue_fees_values[PayLimit]->setText(QString::number(m_mrc_model->getMRCOutputLimit()));
    m_queue_fees_values[QueueLength]->setText(QString::number(m_mrc_model->getMRCQueueLength()));

    const bool queue_nonempty = m_mrc_model->getMRCQueueLength() > 0;
    m_queue_fees_values[HeadFee]->setText(queue_nonempty
        ? BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueueHeadFee()) : na);
    m_queue_fees_values[PayLimitFee]->setText(queue_nonempty
        ? BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueuePayLimitFee()) : na);
    m_queue_fees_values[TailFee]->setText(queue_nonempty
        ? BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueueTailFee()) : na);

    // The projected position is only meaningful while a fresh claim can be
    // filed; elsewhere it is N/A, as in the request dialog's error states.
    m_queue_fees_values[Position]->setText(
        m_mrc_model->getMRCRequestStatus() == MRCRequestStatus::ELIGIBLE
            ? QString::number(m_mrc_model->getMRCPos() + 1) : na);
    m_queue_fees_values[MinimumFee]->setText(
        m_mrc_model->getMRCModelStatus() == MRCModel::VALID
            ? BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCMinimumSubmitFee()) : na);

    // The fee and net payout the request would carry: while a quote is
    // outstanding these are not yet the figures of the boost shown.
    const bool quoting = m_mrc_model->isQuoteUpdating();
    m_queue_fees_values[TotalFee]->setText(quoting
        ? tr("Updating...")
        : BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCTotalFee()));
    m_queue_fees_values[NetPayout]->setText(quoting
        ? tr("Updating...")
        : BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCNetPayout()));

    // The controls: disabled while a quote or a submit runs, as in the dialog.
    m_submit_button->setEnabled(m_mrc_model->canSubmit());
    m_fee_boost->setEnabled(!m_mrc_model->isQuoteUpdating() && !m_mrc_model->isSubmitting());

    if (m_mrc_model->isSubmitting()) {
        m_submit_button->setToolTip(tr("Submitting the MRC request..."));
    }

    // The warning marker: the message of the last refused or failed submit.
    const QString notice = m_mrc_model->getSubmitNotice();
    if (!notice.isEmpty()) {
        m_warning_marker->setToolTip(notice);
        m_warning_marker->show();
    } else {
        m_warning_marker->hide();
        m_warning_marker->setToolTip(QString());
    }
}

void MrcTabPage::refreshHistory()
{
    // Read the rail through a bounded window: the fetch pages the cursor at
    // most kHistoryMaxScan records deep, so a wallet with long MRC history
    // still rebuilds in bounded time (the cursor is date-descending, so the
    // window is the newest history).
    constexpr int kHistoryPageSize = 500;
    constexpr int kHistoryMaxScan = 5000;

    if (!m_wallet_model) {
        m_history_table->setRowCount(0);
        return;
    }

    std::vector<TransactionRecord> records;
    int first = 0;
    while (first < kHistoryMaxScan) {
        const GRC::RowsResult res = m_wallet_model->txSource().getRows(GRC::VIEW_MRC, first, kHistoryPageSize);
        if (res.records.empty()) break;
        records.insert(records.end(),
                       std::make_move_iterator(res.records.begin()),
                       std::make_move_iterator(res.records.end()));
        first += static_cast<int>(res.records.size());
        if (first >= res.total_accepted) break;
    }

    int display_unit = BitcoinUnits::BTC;
    if (m_wallet_model->getOptionsModel()) {
        display_unit = m_wallet_model->getOptionsModel()->getDisplayUnit();
    }

    // Grouping, self-paid de-duplication and the per-party attribution are
    // the widget-free view model in mrchistoryrows.{h,cpp}; the page only
    // formats. The split of each claim's fee comes from the model's cache:
    // the node-side lookup takes cs_main and reads a block from disk, so it
    // runs on a worker thread there - rows whose split has not landed yet
    // render N/A and refresh when blockFeesResolved fires.
    const MrcFeesLookup fees_for = [this](const uint256& txid, unsigned int vout)
        -> std::optional<MrcHistoryRowFees> {
        const auto fees = m_mrc_model
            ? m_mrc_model->cachedBlockFees(txid, vout)
            : std::nullopt;

        if (!fees) {
            return std::nullopt;
        }

        return MrcHistoryRowFees{
            fees->foundation_fees, fees->staker_fees, fees->net_paid_to_researchers};
    };

    const std::vector<MrcHistoryRow> rows = BuildMrcHistoryRows(records, fees_for);

    std::vector<std::pair<uint256, unsigned int>> missing;
    for (const auto& row : rows) {
        if (row.kind != MrcHistoryRowKind::ClaimRequest && !row.fees) {
            missing.emplace_back(row.txid, row.vout);
        }
    }

    if (!missing.empty() && m_mrc_model) {
        m_mrc_model->requestBlockFees(missing);
    }

    m_history_table->setRowCount(static_cast<int>(rows.size()));
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const MrcHistoryRow& row = rows[i];

        // Row wording as approved for the MRC tab (same mapping as the
        // widgets rail in PR #3618): the stake paid a researcher's claim, so
        // the send row reads "MRC Paid" rather than the transaction table's
        // "MRC Payment Sent"; the transaction table itself keeps its strings.
        QString type;
        switch (row.kind) {
        case MrcHistoryRowKind::Received:     type = tr("MRC Received"); break;
        case MrcHistoryRowKind::Paid:         type = tr("MRC Paid"); break;
        case MrcHistoryRowKind::ClaimRequest: type = tr("Manual Rewards Claim Request"); break;
        }

        // The headline is MRC money only: the payout credited on a Received
        // row; on a Paid row the staker share of this claim's fee (the payout
        // left the wallet, the fee stayed with it); the record's net on a
        // claim request. Never a stake or reward value. A Paid row whose
        // split has not resolved shows N/A, not a 0 the wallet never had.
        const QString amount = row.headline_known
            ? BitcoinUnits::format(display_unit, row.headline)
            : tr("N/A");

        // The component line: this one claim's figures - exactly getblock's
        // mrc_foundation_fees, mrc_staker_fees and mrc_net_paid_to_researchers
        // for THIS claim, never the block's aggregate over other researchers'
        // claims. Party captions follow the reviewed widgets rail; each shows
        // N/A until the split resolves.
        QString components;
        if (row.kind != MrcHistoryRowKind::ClaimRequest) {
            const QString na = tr("N/A");
            components = tr("Foundation %1 \u00b7 Staker %2 \u00b7 Researcher(s) %3")
                .arg(row.fees ? BitcoinUnits::format(display_unit, row.fees->foundation_fees) : na)
                .arg(row.fees ? BitcoinUnits::format(display_unit, row.fees->staker_fees) : na)
                .arg(row.fees ? BitcoinUnits::format(display_unit, row.fees->net_paid_to_researchers) : na);
        }

        m_history_table->setItem(i, 0, new QTableWidgetItem(GUIUtil::dateTimeStr(row.time)));
        m_history_table->setItem(i, 1, new QTableWidgetItem(type));
        m_history_table->setItem(i, 2, new QTableWidgetItem(QString::fromStdString(row.address)));
        m_history_table->setItem(i, 3, new QTableWidgetItem(amount));
        m_history_table->setItem(i, 4, new QTableWidgetItem(components));
    }
}

void MrcTabPage::submitMrc()
{
    if (!m_mrc_model || !m_wallet_model) {
        return;
    }

    // Nothing to confirm if the request cannot be submitted now; do not open
    // the unlock prompt for it.
    if (!m_mrc_model->canSubmit()) {
        return;
    }

    // The terms the user confirmed are the ones on the page at the click. The
    // unlock prompt runs a nested event loop, in which a push or a quote can
    // change the figures, so take them before it.
    const CAmount confirmed_fee = m_mrc_model->getMRCTotalFee();
    const CAmount confirmed_net = m_mrc_model->getMRCNetPayout();

    // Ask for an unlock the way the request dialog does: a Contract
    // capability for this claim, handed to the model, which releases it when
    // the submit finishes.
    auto unlock = std::make_unique<WalletModel::UnlockContext>(
        m_wallet_model->requestUnlock(CapabilityKind::Contract));

    if (!unlock->isValid()) {
        // Cancelled or wrong passphrase. Nothing was begun and nothing changed.
        m_submit_button->setToolTip(tr("The wallet must be unlocked to submit a manual "
                                       "research claim."));
        return;
    }

    // Re-sync the model's cached lock state from the live status before
    // submitting (the same race MRCRequestPage::submitMRC documents).
    m_mrc_model->walletStatusChanged(static_cast<int>(m_wallet_model->getEncryptionStatus()));

    MRCRequestStatus s;
    QString e;
    if (!m_mrc_model->submitMRC(s, e, confirmed_fee, confirmed_net, std::move(unlock))) {
        m_submit_button->setToolTip(e + " MRC request cannot be submitted.");
        m_warning_marker->setToolTip(e + " MRC request cannot be submitted.");
        m_warning_marker->show();
    }

    // On success the figures go busy until submitFinished().
}
