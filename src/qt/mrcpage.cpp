// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "mrcpage.h"

#include "bitcoinamountfield.h"
#include "bitcoinunits.h"
#include "csvmodelwriter.h"
#include "guiutil.h"
#include "interfaces/wallet.h" // For CapabilityKind.
#include "interfaces/wallet_tx_source.h"
#include "mrcmodel.h"
#include "mrchistoryrows.h"
#include "mrcstatus.h"
#include "optionsmodel.h"
#include "qt/decoration.h"
#include "walletmodel.h"

#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayout>
#include <QPushButton>
#include <QEvent>
#include <QMouseEvent>
#include <QScrollArea>
#include <QStringList>
#include <QVariant>
#include <QTimer>
#include <QAbstractTableModel>
#include <QDateTime>
#include <QMessageBox>
#include <QVBoxLayout>

#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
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

//! Table adapter for CSVModelWriter over the rail's rows. The rail itself is
//! a widget list, so the export hands the writer the same rows the page last
//! built, with machine-parseable values - ISO dates, raw satoshi decimals,
//! stable English type names - instead of the display formatting.
class ExportMrcHistoryModel : public QAbstractTableModel
{
public:
    enum Column { Date = 0, Type, Transaction, Address, Amount, Foundation,
                  Staker, Researcher, N_COLUMNS };

    explicit ExportMrcHistoryModel(const std::vector<MrcHistoryRow>& rows)
        : m_rows(rows)
    {
    }

    int rowCount(const QModelIndex& parent = QModelIndex()) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
    }

    int columnCount(const QModelIndex& parent = QModelIndex()) const override
    {
        return parent.isValid() ? 0 : N_COLUMNS;
    }

    QVariant data(const QModelIndex& index, int role) const override
    {
        if (role != Qt::EditRole || !index.isValid()
            || index.row() < 0 || index.row() >= static_cast<int>(m_rows.size())) {
            return QVariant();
        }

        const MrcHistoryRow& row = m_rows[static_cast<size_t>(index.row())];

        switch (index.column()) {
        case Date:
            return QDateTime::fromSecsSinceEpoch(row.time).toString(Qt::ISODate);

        case Type:
            switch (row.kind) {
            case MrcHistoryRowKind::Received:     return QStringLiteral("MRC Received");
            case MrcHistoryRowKind::Paid:         return QStringLiteral("MRC Paid");
            case MrcHistoryRowKind::ClaimRequest: return QStringLiteral("Manual Rewards Claim Request");
            }
            break;

        case Transaction: return QString::fromStdString(row.txid.GetHex());
        case Address:     return QString::fromStdString(row.address);

        case Amount:
            return row.headline_known
                ? QString::fromStdString(FormatMoney(row.headline)) : QString();

        case Foundation:
            return row.fees
                ? QString::fromStdString(FormatMoney(row.fees->foundation_fees)) : QString();

        case Staker:
            return row.fees
                ? QString::fromStdString(FormatMoney(row.fees->staker_fees)) : QString();

        case Researcher:
            return row.fees
                ? QString::fromStdString(FormatMoney(row.fees->net_paid_to_researchers)) : QString();
        }

        return QVariant();
    }

private:
    const std::vector<MrcHistoryRow>& m_rows;
};

} // anonymous namespace

MRCPage::MRCPage(QWidget* parent)
    : QWidget(parent)
    , m_mrc_model(nullptr)
    , m_wallet_model(nullptr)
    , m_tx_source(nullptr)
    , m_view_registered(false)
{
    QHBoxLayout* root = new QHBoxLayout(this);

    // Section headers follow the overview's Recent Transactions treatment
    // (overviewpage.ui / overviewpage.cpp): a plain label scaled to 11 points
    // ruled off by a horizontal line, not a group-box notch title.
    const auto section_title = [](const QString& text) {
        QLabel* title = new QLabel(text);
        GRC::ScaleFontPointSize(title, 11);
        return title;
    };
    const auto header_line = [] {
        QFrame* line = new QFrame;
        line->setFrameShape(QFrame::HLine);
        line->setFrameShadow(QFrame::Sunken);
        return line;
    };

    // ---- Left panel: Queue & fees ----------------------------------------

    QVBoxLayout* left = new QVBoxLayout();
    root->addLayout(left, 3);

    QWidget* queue_panel = new QWidget;
    QVBoxLayout* queue_outer = new QVBoxLayout(queue_panel);
    queue_outer->setContentsMargins(0, 0, 0, 0);
    queue_outer->addWidget(section_title(tr("Queue & fees")));
    queue_outer->addWidget(header_line());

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

    left->addWidget(queue_panel);
    left->addStretch(1);

    // ---- Right rail: MRC History ------------------------------------------

    QWidget* history_panel = new QWidget;
    QVBoxLayout* history_outer = new QVBoxLayout(history_panel);
    history_outer->setContentsMargins(0, 0, 0, 0);
    QWidget* history_title_row = new QWidget;
    QHBoxLayout* history_title_line = new QHBoxLayout(history_title_row);
    history_title_line->setContentsMargins(0, 0, 0, 0);
    QLabel* history_title = section_title(tr("MRC History"));
    history_title_line->addWidget(history_title);
    history_title_line->addStretch(1);
    QPushButton* export_button = new QPushButton(tr("Export"));
    // A push button's own height is a few pixels past the 11-point title's,
    // and in this row it would drag the whole history rail below the left
    // rail's grid. Clamped to the title's line height the two rails' titles,
    // rules and rows stay on one grid; the text still fits the button.
    export_button->setMaximumHeight(history_title->sizeHint().height());
    history_title_line->addWidget(export_button);
    history_outer->addWidget(history_title_row);
    history_outer->addWidget(header_line());

    m_history_scroll = new QScrollArea;
    m_history_scroll->setWidgetResizable(true);
    m_history_scroll->setFrameShape(QFrame::NoFrame);
    m_history_container = new QWidget;
    m_history_layout = new QVBoxLayout(m_history_container);
    m_history_layout->setContentsMargins(0, 0, 0, 0);
    m_history_layout->addStretch(1);
    m_history_scroll->setWidget(m_history_container);

    history_outer->addWidget(m_history_scroll);
    root->addWidget(history_panel, 2);

    // ---- Connections -------------------------------------------------------

    connect(m_update_button, &QPushButton::clicked, this, &MRCPage::updateFromCore);
    connect(m_submit_button, &QPushButton::clicked, this, &MRCPage::submitMRC);
    connect(m_fee_boost_field, &BitcoinAmountField::textChanged, this, &MRCPage::setMRCFeeBoost);

    m_history_timer = new QTimer(this);
    m_history_timer->setSingleShot(true);
    m_history_timer->setInterval(kHistoryDebounceMs);
    connect(m_history_timer, &QTimer::timeout, this, &MRCPage::rebuildHistory);
    connect(export_button, &QPushButton::clicked, this, &MRCPage::exportHistory);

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
    connect(mrc_model, &MRCModel::blockFeesResolved, this, &MRCPage::rebuildHistory, Qt::UniqueConnection);

    updateStatus();

    // The rows come from the wallet but each claim's fee split resolves
    // node-side, off-thread; take a fresh look at the rail once the model
    // is in hand so the lookups start.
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

    // The labeled queue, fee and timing figures, filled exactly as the
    // dialog fills them - one shared helper so the two surfaces cannot
    // drift (the position, minimum-fee and submit rows keep their own
    // per-status logic below).
    GRC::MRCStatusDisplay display;
    display.output_limit = m_pay_limit_value;
    display.queue_count = m_queue_count_value;
    display.head_fee = m_head_fee_value;
    display.tail_fee = m_tail_fee_value;
    display.pay_limit_fee = m_pay_limit_fee_value;
    display.total_fee = m_total_fee_value;
    display.net_payout = m_net_payout_value;
    display.zone = m_zone_value;
    display.payable_in = m_payable_value;
    display.pay_window = m_pay_window_value;
    display.stake_eta = m_stake_eta_value;

    GRC::UpdateMRCStatus(*m_mrc_model, display, display_unit);

    // The position row follows the dialog: a pending or cancelling request
    // has a real queue position; anything else is the projected one, and the
    // caption says which.
    MRCRequestStatus s;
    QString e;
    QString message;

    if (m_mrc_model->isMRCError(s, e)) {
        m_submit_button->setEnabled(false);
        message = e + " " + tr("MRC request cannot be submitted.");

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
        message = tr("Submits the MRC request.");

        m_position_caption->setText(tr("Your Projected MRC Request Position in Queue"));
        m_position_value->setText(QString::number(m_mrc_model->getMRCPos() + 1));
        m_min_fee_value->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCMinimumSubmitFee()));

        m_submit_button->setEnabled(true);
        m_submit_button->setToolTip(message);
    }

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
    // the unlock prompt for it. Re-render first so the page explains why
    // (out of sync, no quote yet) instead of silently swallowing the click.
    if (!m_mrc_model->canSubmit()) {
        updateStatus();
        return;
    }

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
        message = e + " " + tr("MRC request cannot be submitted.");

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
    // A row deleted between press and release would leave its key behind -
    // a freed object's address - and a later widget built at that address
    // could inherit the stale press position. The map means nothing for
    // widgets that are gone: clear it with them.
    m_press_positions.clear();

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

void MRCPage::addHistoryRow(const QString& header, const QString& address,
                            const QStringList& fee_lines, const uint256& txid)
{
    QWidget* entry = new QWidget;
    QVBoxLayout* box = new QVBoxLayout(entry);
    box->setContentsMargins(6, 4, 6, 4);

    // The row carries its txid; a click anywhere on the row (the entry or one
    // of its labels — labels with TextSelectableByMouse do not propagate
    // mouse events, so each gets its own filter) jumps the history tab to it.
    entry->setProperty("mrc_txid", QString::fromStdString(txid.GetHex()));
    entry->installEventFilter(this);
    const auto watch = [this](QWidget* w) { w->installEventFilter(this); };

    // Header: "MRC Received <date>: <amount>" (or the Paid / Request
    // variants), one flow, then the address, then one line per fee party.
    QLabel* header_label = selectable_label(header);
    header_label->setWordWrap(true);
    box->addWidget(header_label);
    watch(header_label);

    if (!address.isEmpty()) {
        QLabel* address_label = selectable_label(address);
        address_label->setWordWrap(true);
        box->addWidget(address_label);
        watch(address_label);
    }

    for (const QString& fee_line : fee_lines) {
        QLabel* line_label = selectable_label(fee_line);
        line_label->setWordWrap(true);
        box->addWidget(line_label);
        watch(line_label);
    }

    // Insert above the trailing stretch so the newest entry stays on top.
    m_history_layout->insertWidget(m_history_layout->count() - 1, entry);
}

bool MRCPage::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::MouseButtonPress) {
        if (auto* mouse = dynamic_cast<QMouseEvent*>(event)) {
            m_press_positions[watched] = mouse->pos();
        }
    } else if (event->type() == QEvent::MouseButtonRelease) {
        auto* mouse = dynamic_cast<QMouseEvent*>(event);
        const bool was_pressed = m_press_positions.contains(watched);
        const QPoint press = m_press_positions.take(watched);

        if (mouse && was_pressed && (mouse->pos() - press).manhattanLength() <= 4) {
            // Climb to the row widget carrying the txid.
            for (QWidget* w = qobject_cast<QWidget*>(watched); w; w = w->parentWidget()) {
                const QVariant txid = w->property("mrc_txid");
                if (txid.isValid()) {
                    emit transactionClicked(uint256S(txid.toString().toStdString()));
                    break;
                }
            }
        }
    }

    return QWidget::eventFilter(watched, event);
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

    // Grouping, self-paid de-duplication and the per-party attribution are
    // the widget-free view model in mrchistoryrows.{h,cpp}; the page only
    // formats. The split of each claim's fee comes from the model's cache:
    // the node-side lookup takes cs_main and reads a block from disk, so it
    // runs on a worker thread there - rows whose split has not landed yet
    // render N/A fee lines and refresh when blockFeesResolved fires.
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

    m_history_rows = rows;

    std::vector<std::pair<uint256, unsigned int>> missing;
    for (const auto& row : rows) {
        if (row.kind != MrcHistoryRowKind::ClaimRequest && !row.fees) {
            missing.emplace_back(row.txid, row.vout);
        }
    }

    if (!missing.empty() && m_mrc_model) {
        m_mrc_model->requestBlockFees(missing);
    }

    for (const auto& row : rows) {
        QString type;

        switch (row.kind) {
        case MrcHistoryRowKind::Received:     type = tr("MRC Received"); break;
        case MrcHistoryRowKind::Paid:         type = tr("MRC Paid"); break;
        case MrcHistoryRowKind::ClaimRequest: type = tr("Manual Rewards Claim Request"); break;
        }

        QString address = QString::fromStdString(row.address);
        if (address.isEmpty()) {
            address = tr("(n/a)");
        }

        // One line per party the claim's MRC money divides between: the
        // Foundation side-stake share, the staker's remainder, and the net
        // paid to the researchers - exactly getblock's mrc_foundation_fees,
        // mrc_staker_fees and mrc_net_paid_to_researchers for THIS claim,
        // never the block's aggregate over other researchers' claims.
        QStringList fee_lines;
        if (row.kind != MrcHistoryRowKind::ClaimRequest) {
            const auto figure = [display_unit, &row](CAmount value) {
                return row.fees ? BitcoinUnits::format(display_unit, value) : tr("N/A");
            };

            fee_lines << tr("Foundation %1").arg(figure(row.fees ? row.fees->foundation_fees : 0))
                      << tr("Staker %1").arg(figure(row.fees ? row.fees->staker_fees : 0))
                      << tr("Researcher(s) %1").arg(figure(row.fees ? row.fees->net_paid_to_researchers : 0));
        }

        // The headline is MRC money only: the payout credited on a Received
        // row; on a Paid row the staker share of this claim's fee (the
        // payout left the wallet, the fee stayed with it); the record's net
        // on a claim-request row. Never a stake or reward value. A Paid row
        // whose split has not resolved shows N/A like the fee lines, not a
        // 0 the wallet never had.
        const QString header = type + QString(" ") + GUIUtil::dateTimeStr(row.time)
                             + QString(": ")
                             + (row.headline_known
                                    ? BitcoinUnits::format(display_unit, row.headline)
                                    : tr("N/A"));

        addHistoryRow(header, address, fee_lines, row.txid);
    }
}
void MRCPage::exportHistory()
{
    // CSV, as on the other pages' export buttons. Unresolved fee figures
    // (the rows the N/A lines mark) export as empty cells rather than
    // writing a zero the wallet never confirmed.
    QString filename = GUIUtil::getSaveFileName(
            this,
            tr("Export MRC History Data"), QString(),
            tr("Comma separated file", "Name of CSV file format") + QLatin1String(" (*.csv)"), nullptr);

    if (filename.isNull()) return;

    CSVModelWriter writer(filename);
    ExportMrcHistoryModel model(m_history_rows);
    writer.setModel(&model);
    writer.addColumn("Date", ExportMrcHistoryModel::Date, Qt::EditRole);
    writer.addColumn("Type", ExportMrcHistoryModel::Type, Qt::EditRole);
    writer.addColumn("Transaction", ExportMrcHistoryModel::Transaction, Qt::EditRole);
    writer.addColumn("Address", ExportMrcHistoryModel::Address, Qt::EditRole);
    writer.addColumn("Amount (GRC)", ExportMrcHistoryModel::Amount, Qt::EditRole);
    writer.addColumn("Foundation (GRC)", ExportMrcHistoryModel::Foundation, Qt::EditRole);
    writer.addColumn("Staker (GRC)", ExportMrcHistoryModel::Staker, Qt::EditRole);
    writer.addColumn("Researcher(s) (GRC)", ExportMrcHistoryModel::Researcher, Qt::EditRole);

    if (!writer.write())
    {
        QMessageBox::critical(this, tr("Error exporting"), tr("Could not write to file %1.").arg(filename),
                              QMessageBox::Abort, QMessageBox::Abort);
    }
}
