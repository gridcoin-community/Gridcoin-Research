// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "mrcpage.h"

#include "bitcoinamountfield.h"
#include "bitcoinunits.h"
#include "guiutil.h"
#include "interfaces/wallet.h" // For CapabilityKind.
#include "interfaces/wallet_tx_source.h"
#include "mrcmodel.h"
#include "optionsmodel.h"
#include "qt/decoration.h"
#include "walletmodel.h"

#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayout>
#include <QPushButton>
#include <QScrollArea>
#include <QStringList>
#include <QTimer>
#include <QVBoxLayout>

#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace {

// Every text label on this page is mouse-selectable so values (addresses,
// fees, durations) can be copied. Captions included: partial selection
// within one label works, which is the QLabel granularity offered.
QLabel* selectable_label(const QString& text = QString())
{
    QLabel* label = new QLabel(text);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return label;
}

} // namespace


namespace {

//! Rows read from the VIEW_MRC cursor per getRows call while rebuilding the
//! history rail. The cursor carries every stake output and claim request, so
//! MRC rows are sparse in it; the page reads newest-first and stops at the
//! scan budget below rather than pulling a heavy staker's whole history on
//! every rebuild.
constexpr int kHistoryPageSize = 500;

//! Upper bound on the records one history rebuild reads from the cursor.
constexpr int kHistoryMaxScan = 5000;

//! Debounce between a drained batch touching this page's cursor and the
//! rebuild, so a burst of events (a catch-up) costs one rebuild.
constexpr int kHistoryDebounceMs = 1000;

//! Absolute value of a signed record amount, written to avoid the llabs
//! portability dance (std::abs on int64_t via <cstdlib> would do too).
CAmount Magnitude(CAmount amount)
{
    return amount < 0 ? -amount : amount;
}

} // anonymous namespace

MRCPage::MRCPage(QWidget* parent)
    : QWidget(parent)
    , m_mrc_model(nullptr)
    , m_wallet_model(nullptr)
    , m_tx_source(nullptr)
    , m_view_registered(false)
{
    QHBoxLayout* root = new QHBoxLayout(this);

    // ---- Left panel: Queue & fees ----------------------------------------

    QVBoxLayout* left = new QVBoxLayout();
    root->addLayout(left, 3);

    QGroupBox* queue_box = new QGroupBox(tr("Queue & fees"));
    QVBoxLayout* queue_outer = new QVBoxLayout(queue_box);

    QGridLayout* rows = new QGridLayout();
    queue_outer->addLayout(rows);

    int row = 0;
    auto add_row = [&rows, &row](const QString& caption, QLabel*& value_label) {
        rows->addWidget(selectable_label(caption), row, 0);
        value_label = selectable_label();
        value_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        value_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        rows->addWidget(value_label, row, 1);
        ++row;
    };

    add_row(tr("MRC Request Pay Limit per Block"), m_pay_limit_value);
    add_row(tr("Number of All MRC Requests in Queue"), m_queue_count_value);
    add_row(tr("MRC Fee @ Head of Queue"), m_head_fee_value);
    add_row(tr("MRC Fee @ Pay Limit Position in Queue"), m_pay_limit_fee_value);
    add_row(tr("MRC Fee @ Tail of Queue"), m_tail_fee_value);
    // The position row keeps its caption label around (m_position_caption):
    // the caption text itself changes with the request state, as in the dialog.
    m_position_caption = selectable_label(tr("Your Projected MRC Request Position in Queue"));
    rows->addWidget(m_position_caption, row, 0);
    m_position_value = selectable_label();
    m_position_value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    rows->addWidget(m_position_value, row, 1);
    ++row;
    add_row(tr("Your MRC Calculated Minimum Fee"), m_min_fee_value);
    add_row(tr("Total MRC Fee"), m_total_fee_value);
    add_row(tr("Net Payout After Fee"), m_net_payout_value);
    add_row(tr("Claim cooldown status"), m_zone_value);
    add_row(tr("Fee fits next block's pay slots"), m_pay_window_value);

    // The pay-vs-stake comparison: the two time figures from #3614 side by
    // side, no verdict — the claim countdown against the wallet's own stake
    // estimate. The captions are the same strings the dialog uses for those
    // rows, so nothing new enters the catalogue.
    QHBoxLayout* compare = new QHBoxLayout();
    compare->setContentsMargins(0, 8, 0, 0);

    QVBoxLayout* claim_column = new QVBoxLayout();
    claim_column->addWidget(selectable_label(tr("Time until a claim pays a positive amount")));
    m_payable_value = selectable_label(tr("N/A"));
    {
        QFont big = m_payable_value->font();
        big.setPointSizeF(big.pointSizeF() * 1.4);
        big.setBold(true);
        m_payable_value->setFont(big);
    }
    claim_column->addWidget(m_payable_value);
    compare->addLayout(claim_column);

    QFrame* divider = new QFrame;
    divider->setFrameShape(QFrame::VLine);
    divider->setFrameShadow(QFrame::Sunken);
    compare->addWidget(divider);

    QVBoxLayout* stake_column = new QVBoxLayout();
    stake_column->addWidget(selectable_label(tr("Estimated time to stake (63% chance)")));
    m_stake_eta_value = selectable_label(tr("No estimate"));
    {
        QFont big = m_stake_eta_value->font();
        big.setPointSizeF(big.pointSizeF() * 1.4);
        big.setBold(true);
        m_stake_eta_value->setFont(big);
    }
    stake_column->addWidget(m_stake_eta_value);
    compare->addLayout(stake_column);

    queue_outer->addLayout(compare);

    // ---- Button row -------------------------------------------------------

    QHBoxLayout* buttons = new QHBoxLayout();
    buttons->setContentsMargins(0, 8, 0, 0);
    buttons->addWidget(selectable_label(tr("MRC Fee Boost")));

    m_fee_boost_field = new BitcoinAmountField;
    m_fee_boost_field->setValue(0);
    buttons->addWidget(m_fee_boost_field);

    m_update_button = new QPushButton(tr("Update"));
    buttons->addWidget(m_update_button);

    m_submit_button = new QPushButton(tr("Submit"));
    m_submit_button->setEnabled(false);
    buttons->addWidget(m_submit_button);

    // The blocking-condition marker, mirroring the dialog's ErrorIconLabel:
    // visible while the model reports an error or a refused submit left a
    // notice, with the reason as the tooltip.
    m_warning_icon = selectable_label();
    m_warning_icon->setPixmap(GRC::ScaleIcon(this, ":/icons/warning", 16));
    m_warning_icon->hide();
    buttons->addWidget(m_warning_icon);

    buttons->addStretch(1);
    queue_outer->addLayout(buttons);

    left->addWidget(queue_box);
    left->addStretch(1);

    // ---- Right rail: MRC History ------------------------------------------

    QGroupBox* history_box = new QGroupBox(tr("MRC History"));
    QVBoxLayout* history_outer = new QVBoxLayout(history_box);

    m_history_scroll = new QScrollArea;
    m_history_scroll->setWidgetResizable(true);
    m_history_scroll->setFrameShape(QFrame::NoFrame);
    m_history_container = new QWidget;
    m_history_layout = new QVBoxLayout(m_history_container);
    m_history_layout->setContentsMargins(0, 0, 0, 0);
    m_history_layout->addStretch(1);
    m_history_scroll->setWidget(m_history_container);

    history_outer->addWidget(m_history_scroll);
    root->addWidget(history_box, 2);

    // ---- Connections -------------------------------------------------------

    connect(m_update_button, &QPushButton::clicked, this, &MRCPage::updateFromCore);
    connect(m_submit_button, &QPushButton::clicked, this, &MRCPage::submitMRC);
    connect(m_fee_boost_field, &BitcoinAmountField::textChanged, this, &MRCPage::setMRCFeeBoost);

    m_history_timer = new QTimer(this);
    m_history_timer->setSingleShot(true);
    m_history_timer->setInterval(kHistoryDebounceMs);
    connect(m_history_timer, &QTimer::timeout, this, &MRCPage::rebuildHistory);

    updateStatus();
}

void MRCPage::setMRCModel(MRCModel* mrc_model)
{
    m_mrc_model = mrc_model;

    if (!mrc_model) {
        return;
    }

    // Qt::UniqueConnection: a re-attach must not stack a second copy of the
    // same slot. (The model is destroyed at teardown, which severs these on
    // its own; the nullptr detach above still clears our copy so no slot ever
    // calls into a freed model.)
    connect(mrc_model, &MRCModel::mrcChanged, this, &MRCPage::updateStatus, Qt::UniqueConnection);
    connect(mrc_model, &MRCModel::walletStatusChangedSignal, this, &MRCPage::updateStatus, Qt::UniqueConnection);
    connect(mrc_model, &MRCModel::submitFinished, this, &MRCPage::submitFinished, Qt::UniqueConnection);

    updateStatus();

    // The fee components read the snapshot's foundation address, so take a
    // fresh look at the rail once the model is in hand.
    if (m_wallet_model) {
        rebuildHistory();
    }
}

void MRCPage::setWalletModel(WalletModel* wallet_model)
{
    if (m_wallet_model) {
        // Sever any connection made to the previous model (and to its options
        // model) before switching or tearing down; a wallet switch without an
        // intervening nullptr call must not leave a slot on the old model.
        disconnect(m_wallet_model, nullptr, this, nullptr);
        if (m_wallet_model->getOptionsModel()) {
            disconnect(m_wallet_model->getOptionsModel(), nullptr, this, nullptr);
        }
    }

    m_wallet_model = wallet_model;

    if (!wallet_model) {
        // Teardown: drop the cursor now, while the previous model's source is
        // still alive (bitcoin.cpp destroys the source right after this call;
        // unregisterView is idempotent).
        if (m_view_registered && m_tx_source) {
            m_tx_source->unregisterView(GRC::VIEW_MRC);
            m_view_registered = false;
        }
        m_tx_source = nullptr;
        return;
    }

    // Stake outputs (which carry the MRC payments and the foundation side
    // stake) and claim requests, newest first. The cursor filter cannot name
    // generated sub-types, so the MRC rows are picked out of the Generated
    // set in rebuildHistory().
    GRC::FilterSpec spec;
    spec.type_mask = GRC::TypeBit(TransactionRecord::Generated)
                   | GRC::TypeBit(TransactionRecord::MRC);

    m_tx_source = &wallet_model->txSource();
    m_tx_source->registerView(GRC::VIEW_MRC, std::move(spec), GRC::TXCOL_DATE, GRC::TXSORT_DESC);
    m_view_registered = true;

    connect(wallet_model, &WalletModel::walletEventsDrained,
            this, &MRCPage::onWalletEvents, Qt::UniqueConnection);

    if (wallet_model->getOptionsModel()) {
        connect(wallet_model->getOptionsModel(), &OptionsModel::displayUnitChanged,
                this, &MRCPage::displayUnitChanged, Qt::UniqueConnection);
    }

    // registerView builds the cursor synchronously, so the first read already
    // has content; drained events keep it current after this.
    rebuildHistory();
}

void MRCPage::displayUnitChanged(int)
{
    updateStatus();
    rebuildHistory();
}

void MRCPage::updateStatus()
{
    if (!m_mrc_model) {
        m_submit_button->setEnabled(false);
        return;
    }

    int display_unit = BitcoinUnits::BTC;
    if (m_wallet_model && m_wallet_model->getOptionsModel()) {
        display_unit = m_wallet_model->getOptionsModel()->getDisplayUnit();
    }

    m_pay_limit_value->setText(QString::number(m_mrc_model->getMRCOutputLimit()));
    m_queue_count_value->setText(QString::number(m_mrc_model->getMRCQueueLength()));

    if (m_mrc_model->getMRCQueueLength() > 0) {
        m_head_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueueHeadFee()));
        m_tail_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueueTailFee()));
    } else {
        m_head_fee_value->setText(tr("N/A"));
        m_tail_fee_value->setText(tr("N/A"));
    }

    if (m_mrc_model->getMRCQueueLength() >= m_mrc_model->getMRCOutputLimit()) {
        m_pay_limit_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueuePayLimitFee()));
    } else {
        m_pay_limit_fee_value->setText(tr("N/A"));
    }

    // The position row follows the dialog: a pending or cancelling request
    // has a real queue position; anything else is the projected one, and the
    // caption says which.
    MRCRequestStatus s;
    QString e;
    QString message;

    if (m_mrc_model->isMRCError(s, e)) {
        m_submit_button->setEnabled(false);
        message = e + " MRC request cannot be submitted.";

        if (s == MRCRequestStatus::PENDING || s == MRCRequestStatus::PENDING_CANCEL
            || s == MRCRequestStatus::STALE_CANCEL) {
            m_position_caption->setText(tr("Your Submitted MRC Request Position in Queue"));
            m_position_value->setText(QString::number(m_mrc_model->getMRCPos() + 1));
        } else {
            m_position_caption->setText(tr("Your Projected MRC Request Position in Queue"));
            m_position_value->setText(tr("N/A"));
        }

        // The minimum fee only carries meaning while the request could still
        // be lifted into a full queue by the boost (the dialog's condition).
        if (s == MRCRequestStatus::QUEUE_FULL) {
            m_min_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCMinimumSubmitFee()));
        } else {
            m_min_fee_value->setText(tr("N/A"));
        }

        m_submit_button->setToolTip(message);
    } else {
        message = "Submits the MRC request.";

        m_position_caption->setText(tr("Your Projected MRC Request Position in Queue"));
        m_position_value->setText(QString::number(m_mrc_model->getMRCPos() + 1));
        m_min_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCMinimumSubmitFee()));

        m_submit_button->setEnabled(true);
        m_submit_button->setToolTip(message);
    }

    // The fee and net payout the request would carry; while a quote is
    // outstanding these are not yet the boost's figures.
    if (m_mrc_model->isQuoteUpdating()) {
        m_total_fee_value->setText(tr("Updating..."));
        m_net_payout_value->setText(tr("Updating..."));
    } else {
        m_total_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCTotalFee()));
        m_net_payout_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCNetPayout()));
    }

    // Claim and stake timing (#3614): consensus facts side by side, no
    // verdicts. The zone encodings mirror GRC::MRCSubmitZone across the
    // interfaces seam, as in the dialog.
    static constexpr int8_t kZoneRejected = 1;
    static constexpr int8_t kZoneZeroPayout = 2;
    static constexpr int8_t kZonePayable = 3;

    QString zone_text = tr("Unknown");
    switch (m_mrc_model->getMRCSubmitZone()) {
    case kZoneRejected:   zone_text = tr("Rejected: inside half the cooldown"); break;
    case kZoneZeroPayout: zone_text = tr("Accepted, but the fee takes the whole accrual"); break;
    case kZonePayable:    zone_text = tr("Payable"); break;
    default: break;
    }
    m_zone_value->setText(zone_text);

    const int64_t payable_in = m_mrc_model->getMRCSecondsUntilPayable();
    m_payable_value->setText(payable_in >= 0 ? formatDuration(payable_in) : tr("N/A"));

    m_pay_window_value->setText(m_mrc_model->isMRCWithinPayWindow() ? tr("Yes") : tr("No"));

    m_stake_eta_value->setText(m_mrc_model->hasEstimatedTimeToStake()
                                   ? formatDuration(static_cast<int64_t>(m_mrc_model->getEstimatedTimeToStakeSeconds()))
                                   : tr("No estimate"));

    // The warning icon marks a blocking condition: the classification above,
    // or a submit the core refused on changed terms (the notice stands until
    // the next submit or boost edit, as in the dialog).
    const QString notice = m_mrc_model->getSubmitNotice();

    if (notice.isEmpty()) {
        m_warning_icon->setVisible(m_mrc_model->isMRCError(s, e));
        m_warning_icon->setToolTip(message);
    } else {
        m_warning_icon->setVisible(true);
        m_warning_icon->setToolTip(notice);
        m_submit_button->setToolTip(notice);
    }

    // The figures are not final while a quote is out, and nothing more can be
    // sent while a submit runs.
    if (m_mrc_model->isQuoteUpdating() || m_mrc_model->isSubmitting()) {
        m_submit_button->setEnabled(false);

        if (m_mrc_model->isSubmitting()) {
            m_submit_button->setToolTip(tr("Submitting the MRC request..."));
        }
    }
    m_fee_boost_field->setEnabled(!m_mrc_model->isSubmitting());
}

QString MRCPage::formatDuration(int64_t seconds)
{
    const int64_t days = seconds / 86400;
    const int64_t hours = (seconds % 86400) / 3600;
    const int64_t minutes = (seconds % 3600) / 60;

    if (days > 0) return tr("%1 d %2 h").arg(days).arg(hours);
    if (hours > 0) return tr("%1 h %2 m").arg(hours).arg(minutes);
    return tr("%1 m").arg(minutes);
}

void MRCPage::updateFromCore()
{
    if (!m_mrc_model) return;

    // The model refreshes itself on every push and quote; this asks the core
    // for a push now.
    m_mrc_model->requestUpdate();

    updateStatus();
}

void MRCPage::setMRCFeeBoost()
{
    if (!m_mrc_model) return;

    CAmount fee_boost = m_fee_boost_field->value();

    m_mrc_model->setMRCFeeBoost(fee_boost);

    // The model signals the change, which updates the page.
}

void MRCPage::submitMRC()
{
    MRCRequestStatus s;
    QString e;
    QString message;

    if (!m_mrc_model || !m_wallet_model) return;

    // Nothing to confirm if the request cannot be submitted now; do not open
    // the unlock prompt for it.
    if (!m_mrc_model->canSubmit()) return;

    // The terms the user confirmed are the ones on the page at the click. The
    // unlock prompt runs a nested event loop, in which a push or a quote can
    // change the figures, so take them before it.
    const CAmount confirmed_fee = m_mrc_model->getMRCTotalFee();
    const CAmount confirmed_net = m_mrc_model->getMRCNetPayout();

    // Ask for an unlock the way the dialog and every other contract surface
    // does; the model owns the context from the submit call onward (the page
    // may be gone by the time it is released).
    auto unlock = std::make_unique<WalletModel::UnlockContext>(m_wallet_model->requestUnlock(CapabilityKind::Contract));

    if (!unlock->isValid()) {
        // Cancelled or wrong passphrase. Nothing was begun and nothing
        // changed; the fee boost is left alone so a retry keeps it.
        m_submit_button->setToolTip(tr("The wallet must be unlocked to submit a manual "
                                       "research claim."));
        return;
    }

    // Re-sync before submitting: the cached lock state is whatever the
    // nested-loop race left, and walletStatusChanged is its only writer (as
    // in the dialog).
    m_mrc_model->walletStatusChanged(static_cast<int>(m_wallet_model->getEncryptionStatus()));

    if (!m_mrc_model->submitMRC(s, e, confirmed_fee, confirmed_net, std::move(unlock))) {
        message = e + " MRC request cannot be submitted.";

        m_submit_button->setToolTip(message);
    }

    // On success the page is busy until submitFinished().
}

void MRCPage::submitFinished(bool success)
{
    if (success && m_mrc_model) {
        // Since MRC was successfully submitted, reset the fee boost to zero.
        CAmount fee_boost = 0;

        m_fee_boost_field->setValue(fee_boost);
        m_mrc_model->setMRCFeeBoost(fee_boost);
    }

    updateStatus();
}

void MRCPage::onWalletEvents(const std::vector<GRC::WalletEvent>& events)
{
    // Rebuild only when a payload names this page's cursor. registerView and
    // every store mutation that touches the MRC view emit VIEW_MRC deltas;
    // everything else (including the tip ticks, which change no history
    // column this page renders) is none of our business.
    for (const auto& event : events) {
        int view_id = -1;
        if (const auto* inserted = std::get_if<GRC::RowsInsertedPayload>(&event.payload)) {
            view_id = inserted->viewId;
        } else if (const auto* removed = std::get_if<GRC::RowsRemovedPayload>(&event.payload)) {
            view_id = removed->viewId;
        } else if (const auto* reset = std::get_if<GRC::RowsResetPayload>(&event.payload)) {
            view_id = reset->viewId;
        } else if (const auto* count = std::get_if<GRC::RowCountChangedPayload>(&event.payload)) {
            view_id = count->viewId;
        } else if (const auto* changed = std::get_if<GRC::RowsChangedPayload>(&event.payload)) {
            view_id = changed->viewId;
        } // ChainTipChangedPayload carries no view: not ours.

        if (view_id == GRC::VIEW_MRC) {
            m_history_timer->start();
            return;
        }
    }
}

void MRCPage::clearHistoryRows()
{
    // Leave the trailing stretch in place: take it off, drop the row widgets
    // (deleteLater, because a rebuild can run while an entry's signal is on
    // the stack), then re-add it.
    QLayoutItem* stretch = m_history_layout->takeAt(m_history_layout->count() - 1);

    QLayoutItem* item = nullptr;
    while ((item = m_history_layout->takeAt(0)) != nullptr) {
        if (QWidget* widget = item->widget()) {
            widget->deleteLater();
        }
        delete item;
    }

    if (stretch) {
        m_history_layout->addItem(stretch);
    }
}

void MRCPage::addHistoryRow(const QString& type, const QString& date,
                            const QString& address, const QString& amount,
                            const QString& components)
{
    QWidget* entry = new QWidget;
    QVBoxLayout* box = new QVBoxLayout(entry);
    box->setContentsMargins(6, 4, 6, 4);

    QHBoxLayout* line = new QHBoxLayout();
    QLabel* type_label = selectable_label(type);
    line->addWidget(type_label);
    line->addStretch(1);
    QLabel* amount_label = selectable_label(amount);
    amount_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    line->addWidget(amount_label);
    box->addLayout(line);

    QString when = date;
    if (!address.isEmpty()) {
        when += QString(" \u00b7 ") + address;
    }
    QLabel* when_label = selectable_label(when);
    when_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    when_label->setWordWrap(true);
    box->addWidget(when_label);

    if (!components.isEmpty()) {
        QLabel* components_label = selectable_label(components);
        components_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        components_label->setWordWrap(true);
        box->addWidget(components_label);
    }

    // Insert above the trailing stretch so the newest entry stays on top.
    m_history_layout->insertWidget(m_history_layout->count() - 1, entry);
}

void MRCPage::rebuildHistory()
{
    clearHistoryRows();

    if (!m_wallet_model) return;

    // Pull the newest kHistoryMaxScan rows of the cursor. The view order is
    // the requested date-descending sort, so the rows arrive newest first.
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

    const int display_unit = (m_wallet_model->getOptionsModel())
        ? m_wallet_model->getOptionsModel()->getDisplayUnit()
        : BitcoinUnits::BTC;

    // The foundation address is a snapshot constant; without a model or a
    // snapshot yet there is nothing to match, and the components show N/A.
    const QString foundation = m_mrc_model ? m_mrc_model->getFoundationAddress() : QString();

    // Index the rows by tx hash so each payment row can find its siblings:
    // the foundation side stake and the other MRC payments of the same coin
    // stake. (The cursor's Generated set carries all of them.)
    std::map<std::string, std::vector<std::size_t>> by_tx;
    for (std::size_t i = 0; i < records.size(); ++i) {
        by_tx[records[i].hash.GetHex()].push_back(i);
    }

    for (const auto& record : records) {
        QString type;
        bool payment = false;

        if (record.type == TransactionRecord::Generated) {
            if (record.status.generated_type == GRC::MinedType::MRC_RCV) {
                type = tr("MRC Payment Received");
                payment = true;
            } else if (record.status.generated_type == GRC::MinedType::MRC_SEND) {
                type = tr("MRC Payment Sent");
                payment = true;
            } else {
                continue; // an ordinary stake output: not MRC history
            }
        } else if (record.type == TransactionRecord::MRC) {
            type = tr("Manual Rewards Claim Request");
        } else {
            continue;
        }

        QString address = QString::fromStdString(record.address);
        if (address.isEmpty()) {
            address = tr("(n/a)");
        }

        QString components;

        if (payment) {
            // The fee split of this row's own transaction, from the wallet's
            // records alone:
            //   - the foundation component is the sibling output paying the
            //     foundation address (recorded on a stake of this wallet as a
            //     PoS/PoR side stake SEND record — the address comparison is
            //     what separates it from any other side stake);
            //   - with exactly ONE MRC payment output, the total fee is the
            //     integer f whose foundation share floors to F (floor(4f/5) == F,
            //     FoundationSideStakeAllocation() = 4/5); the smallest such f,
            //     ceil(5F/4), is the fee whenever F is not a multiple of 4, and
            //     this inverse matches the true fee to the satoshi on the
            //     mainnet stakes checked (F = 26.11607813 -> f = 32.64509767,
            //     staker 6.52901954; F = 1354.13096324 -> f = 1692.66370405,
            //     staker 338.53274081). The staker component is f - F;
            //   - with more than one payment output the same inverse spans the
            //     block's total fee, not this row's, so the staker component is
            //     omitted and the two shown figures are block aggregates (the
            //     foundation output and every payment of the stake).
            FeeSplit split;
            split.net = Magnitude(record.credit + record.debit);

            const auto group = by_tx.find(record.hash.GetHex());
            if (group != by_tx.end()) {
                std::map<unsigned int, CAmount> payments_by_vout;

                for (std::size_t index : group->second) {
                    const TransactionRecord& sibling = records[index];
                    const GRC::MinedType mined = sibling.status.generated_type;

                    if (mined == GRC::MinedType::MRC_RCV || mined == GRC::MinedType::MRC_SEND) {
                        // Distinct outputs only: a self-paid claim appears as
                        // both a send and a receive record of one output.
                        payments_by_vout.emplace(sibling.vout, Magnitude(sibling.credit + sibling.debit));
                    } else if (!foundation.isEmpty()
                               && (mined == GRC::MinedType::POS_SIDE_STAKE_SEND
                                   || mined == GRC::MinedType::POR_SIDE_STAKE_SEND)
                               && QString::fromStdString(sibling.address) == foundation) {
                        split.foundation = Magnitude(sibling.credit + sibling.debit);
                        split.has_foundation = true;
                    }
                }

                if (payments_by_vout.size() >= 2) {
                    split.aggregated = true;
                    for (const auto& payment_vout : payments_by_vout) {
                        split.net += payment_vout.second;
                    }
                } else if (payments_by_vout.size() == 1 && split.has_foundation) {
                    // ceil(5F / 4) in integer arithmetic; the magnitudes here
                    // are far below any overflow risk (5 * 2^48 satoshis is
                    // still under 2^63).
                    const CAmount total_fee = (5 * split.foundation + 3) / 4;
                    split.has_staker = true;
                    split.staker = total_fee - split.foundation;
                }
            }

            // The labels are the RPC field names from getblock's MRC output
            // (src/rpc/blockchain.cpp), as mandated, joined by " · ".
            QStringList parts;
            if (!split.aggregated) {
                parts << QString("mrc_staker_fees %1").arg(
                    split.has_staker ? BitcoinUnits::format(display_unit, split.staker) : tr("N/A"));
            }
            parts << QString("mrc_foundation_fees %1").arg(
                split.has_foundation ? BitcoinUnits::format(display_unit, split.foundation) : tr("N/A"));
            parts << QString("mrc_net_paid_to_researchers %1").arg(
                BitcoinUnits::format(display_unit, split.net));
            components = parts.join(QString(" \u00b7 "));
        }

        addHistoryRow(type,
                      GUIUtil::dateTimeStr(record.time),
                      address,
                      BitcoinUnits::format(display_unit, record.credit + record.debit),
                      components);
    }
}
