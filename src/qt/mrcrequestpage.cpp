// Copyright (c) 2014-2022 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qspinbox.h"
#include "mrcrequestpage.h"
#include "forms/ui_mrcrequestpage.h"
#include "walletmodel.h"
#include "optionsmodel.h"
#include "qt/decoration.h"
#include "bitcoinunits.h"

MRCRequestPage::MRCRequestPage(
    QWidget *parent,
    MRCModel* mrc_model)
    : QDialog(parent)
    , ui(new Ui::MRCRequestPage)
    , m_mrc_model(mrc_model)
    , m_wallet_model(nullptr)
{
    if (m_mrc_model) {
        m_wallet_model = m_mrc_model->getWalletModel();
    }

    ui->setupUi(this);

    resize(GRC::ScaleSize(this, width(), height()));

    ui->SubmittedIconLabel->setPixmap(GRC::ScaleIcon(this, ":/icons/round_green_check", 32));
    ui->ErrorIconLabel->setPixmap(GRC::ScaleIcon(this, ":/icons/warning", 32));
    ui->waitForBlockUpdate->setPixmap(GRC::ScaleIcon(this, ":/icons/no_result", 32));

    connect(m_mrc_model, &MRCModel::mrcChanged, this, &MRCRequestPage::updateMRCStatus);
    connect(m_mrc_model, &MRCModel::walletStatusChangedSignal, this, &MRCRequestPage::updateMRCStatus);

    connect(ui->mrcRequestButtonBox, &QDialogButtonBox::clicked, this, &MRCRequestPage::buttonBoxClicked);
    connect(ui->mrcUpdateButton, &QAbstractButton::clicked, this, &MRCRequestPage::updateFromCore);
    connect(ui->mrcFeeBoostSpinBox, &BitcoinAmountField::textChanged, this, &MRCRequestPage::setMRCFeeBoost);
    connect(ui->mrcSubmitButton, &QAbstractButton::clicked, this, &MRCRequestPage::submitMRC);
    connect(m_mrc_model, &MRCModel::submitFinished, this, &MRCRequestPage::submitFinished);
    connect(ui->mrcFeeBoostRaiseToMinimumButton, &QAbstractButton::clicked,
            this, &MRCRequestPage::setMRCFeeBoostToSubmitMinimum);

    ui->mrcFeeBoostRaiseToMinimumButton->hide();

    ui->mrcFeeBoostSpinBox->setValue(m_mrc_model->getMRCFeeBoost());

    ui->ErrorIconLabel->hide();
    ui->SubmittedIconLabel->hide();

    updateMRCStatus();
}

MRCRequestPage::~MRCRequestPage()
{
    delete ui;
}

void MRCRequestPage::updateFromCore()
{
    if (!m_mrc_model) return;

    // The model refreshes itself on every push and quote; this asks the core
    // for a push now.
    m_mrc_model->requestUpdate();

    updateMRCStatus();
}

void MRCRequestPage::setMRCFeeBoost()
{
    if (!m_mrc_model) return;

    CAmount fee_boost = ui->mrcFeeBoostSpinBox->value();

    m_mrc_model->setMRCFeeBoost(fee_boost);

    // The model signals the change, which updates the page.
}

void MRCRequestPage::setMRCFeeBoostToSubmitMinimum()
{
    // Note that the button must be enabled for this function to be called, because it is connected to the button press
    // and is a private slot, so therefore we are already in the situation where
    // m_mrc_model->getMRCQueueLength() >= m_mrc_model->getMRCOutputLimit().

    // This condition should not happen because of the checks in updateMRCStatus, but protect against it anyway.
    if (m_mrc_model->getMRCReward() <= m_mrc_model->getMRCQueuePayLimitFee()) return;

    // Set the boost to the pay limit plus 1 Halford minus the mrc minimum fee to submit calculated from the MRC trail run.
    CAmount minimum_boost_needed = m_mrc_model->getMRCQueuePayLimitFee() + 1 - m_mrc_model->getMRCMinimumSubmitFee();

    ui->mrcFeeBoostSpinBox->setValue(minimum_boost_needed);
    m_mrc_model->setMRCFeeBoost(minimum_boost_needed);
}

void MRCRequestPage::buttonBoxClicked(QAbstractButton* button)
{
    if (ui->mrcRequestButtonBox->buttonRole(button) == QDialogButtonBox::AcceptRole) {
        done(QDialog::Accepted);
    } else {
        done(QDialog::Rejected);
    }
}

void MRCRequestPage::updateMRCStatus()
{
    if (!m_mrc_model) return;

    int display_unit = BitcoinUnits::BTC;
    if (m_wallet_model && m_wallet_model->getOptionsModel()) {
        display_unit = m_wallet_model->getOptionsModel()->getDisplayUnit();
    }

    ui->mrcQueueLimit->setText(QString::number(m_mrc_model->getMRCOutputLimit()));
    ui->numMRCInQueue->setText(QString::number(m_mrc_model->getMRCQueueLength()));

    if (m_mrc_model->getMRCQueueLength() > 0) {
        ui->mrcQueueHeadFee->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueueHeadFee()));
    } else {
        ui->mrcQueueHeadFee->setText(tr("N/A"));
    }

    if (m_mrc_model->getMRCQueueLength() >= m_mrc_model->getMRCOutputLimit()) {
        ui->mrcQueuePayLimitFee->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueuePayLimitFee()));
    } else {
        ui->mrcQueuePayLimitFee->setText(tr("N/A"));
    }

    if (m_mrc_model->getMRCQueueLength() > 0) {
        ui->mrcQueueTailFee->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCQueueTailFee()));
    } else {
        ui->mrcQueueTailFee->setText(tr("N/A"));
    }

    MRCRequestStatus s;
    QString e;
    QString message;

    // Note MRCError treats the PENDING status as an error from a handling point of view, because it blocks the
    // submission of a new MRC while there is one already in progress.
    if (m_mrc_model->isMRCError(s, e)) {
        ui->mrcSubmitButton->setEnabled(false);

        switch (s) {
        case MRCRequestStatus::PENDING:
            message = e + " MRC request cannot be submitted.";

            ui->mrcQueuePosition->setText(QString::number(m_mrc_model->getMRCPos() + 1));
            ui->mrcQueuePositionLabel->setText(tr("Your Submitted MRC Request Position in Queue"));

            ui->mrcMinimumSubmitFee->setText(tr("N/A"));

            ui->mrcFeeBoostLabel->hide();
            ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
            ui->mrcFeeBoostRaiseToMinimumButton->hide();
            ui->mrcFeeBoostSpinBox->setEnabled(false);
            ui->mrcFeeBoostSpinBox->hide();

            ui->SubmittedIconLabel->show();
            ui->ErrorIconLabel->hide();
            ui->ErrorIconLabel->setToolTip("");

            break;
        case MRCRequestStatus::PENDING_CANCEL:
            message = e;

            ui->mrcQueuePosition->setText(QString::number(m_mrc_model->getMRCPos() + 1));
            ui->mrcQueuePositionLabel->setText(tr("Your Submitted MRC Request Position in Queue"));

            ui->mrcMinimumSubmitFee->setText(tr("N/A"));

            ui->mrcFeeBoostLabel->hide();
            ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
            ui->mrcFeeBoostRaiseToMinimumButton->hide();
            ui->mrcFeeBoostSpinBox->setEnabled(false);
            ui->mrcFeeBoostSpinBox->hide();

            ui->SubmittedIconLabel->hide();
            ui->ErrorIconLabel->show();
            ui->ErrorIconLabel->setToolTip(message);

            break;
        case MRCRequestStatus::STALE_CANCEL:
            message = e;

            ui->mrcQueuePosition->setText(QString::number(m_mrc_model->getMRCPos() + 1));
            ui->mrcQueuePositionLabel->setText(tr("Your Submitted MRC Request Position in Queue"));

            ui->mrcMinimumSubmitFee->setText(tr("N/A"));

            ui->mrcFeeBoostLabel->hide();
            ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
            ui->mrcFeeBoostRaiseToMinimumButton->hide();
            ui->mrcFeeBoostSpinBox->setEnabled(false);
            ui->mrcFeeBoostSpinBox->hide();

            ui->SubmittedIconLabel->hide();
            ui->ErrorIconLabel->show();
            ui->ErrorIconLabel->setToolTip(message);

            break;
        case MRCRequestStatus::QUEUE_FULL:
            message = e + " MRC request cannot be submitted.";

            ui->mrcQueuePosition->setText(tr("N/A"));
            ui->mrcQueuePositionLabel->setText(tr("Your Projected MRC Request Position in Queue"));

            ui->mrcMinimumSubmitFee->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCMinimumSubmitFee()));

            if (m_mrc_model->getMRCReward() > m_mrc_model->getMRCQueuePayLimitFee()) {
                ui->mrcFeeBoostLabel->show();
                ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(true);
                ui->mrcFeeBoostRaiseToMinimumButton->show();
                ui->mrcFeeBoostSpinBox->setEnabled(true);
                ui->mrcFeeBoostSpinBox->show();
            } else {
                ui->mrcFeeBoostLabel->hide();
                ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
                ui->mrcFeeBoostRaiseToMinimumButton->hide();
                ui->mrcFeeBoostSpinBox->setEnabled(false);
                ui->mrcFeeBoostSpinBox->hide();
            }

            ui->SubmittedIconLabel->hide();
            ui->ErrorIconLabel->show();
            ui->ErrorIconLabel->setToolTip(message);

            break;
        default:
            message = e + " MRC request cannot be submitted.";

            ui->mrcQueuePosition->setText(tr("N/A"));
            ui->mrcQueuePositionLabel->setText(tr("Your Projected MRC Request Position in Queue"));

            ui->mrcMinimumSubmitFee->setText(tr("N/A"));

            ui->mrcFeeBoostLabel->hide();
            ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
            ui->mrcFeeBoostRaiseToMinimumButton->hide();
            ui->mrcFeeBoostSpinBox->setEnabled(false);
            ui->mrcFeeBoostSpinBox->hide();

            ui->SubmittedIconLabel->hide();
            ui->ErrorIconLabel->show();
            ui->ErrorIconLabel->setToolTip(message);
        } // switch for error conditions

        ui->mrcSubmitButton->setToolTip(message);
    } else {
        message = "Submits the MRC request.";

        ui->mrcQueuePosition->setText(QString::number(m_mrc_model->getMRCPos() + 1));
        ui->mrcQueuePositionLabel->setText(tr("Your Projected MRC Request Position in Queue"));

        ui->mrcMinimumSubmitFee->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCMinimumSubmitFee()));

        ui->mrcFeeBoostLabel->hide();
        ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
        ui->mrcFeeBoostRaiseToMinimumButton->hide();
        ui->mrcFeeBoostSpinBox->setEnabled(false);
        ui->mrcFeeBoostSpinBox->hide();

        ui->mrcSubmitButton->setEnabled(true);
        ui->mrcSubmitButton->setToolTip(message);
        ui->SubmittedIconLabel->hide();
        ui->ErrorIconLabel->hide();
        ui->ErrorIconLabel->setToolTip("");
    }

    // The fee and net payout the request would carry: the quote while one is
    // outstanding is not yet those of the boost shown.
    if (m_mrc_model->isQuoteUpdating()) {
        ui->mrcTotalFee->setText(tr("Updating..."));
        ui->mrcNetPayout->setText(tr("Updating..."));
    } else {
        ui->mrcTotalFee->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCTotalFee()));
        ui->mrcNetPayout->setText(BitcoinUnits::formatWithUnit(display_unit, m_mrc_model->getMRCNetPayout()));
    }

    // Claim and stake timing (#3614): consensus facts side by side, no
    // verdicts. The zone encodings mirror GRC::MRCSubmitZone across the
    // interfaces seam; src/test/gridcoin/mrc_tests.cpp pins the core side and
    // src/qt/test/mrcmodeltests.cpp pins the pass-through.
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
    ui->mrcSubmitZone->setText(zone_text);

    const int64_t payable_in = m_mrc_model->getMRCSecondsUntilPayable();
    ui->mrcPayableIn->setText(payable_in >= 0 ? formatDuration(payable_in) : tr("N/A"));

    ui->mrcPayWindow->setText(m_mrc_model->isMRCWithinPayWindow() ? tr("Yes") : tr("No"));

    ui->mrcStakeEta->setText(m_mrc_model->hasEstimatedTimeToStake()
                                 ? formatDuration(static_cast<int64_t>(m_mrc_model->getEstimatedTimeToStakeSeconds()))
                                 : tr("No estimate"));

    const QString notice = m_mrc_model->getSubmitNotice();

    if (!notice.isEmpty()) {
        ui->ErrorIconLabel->show();
        ui->ErrorIconLabel->setToolTip(notice);
        ui->mrcSubmitButton->setToolTip(notice);
    }

    // The figures are not final while a quote is out, and nothing more can be
    // sent while a submit runs.
    if (m_mrc_model->isQuoteUpdating() || m_mrc_model->isSubmitting()) {
        ui->mrcSubmitButton->setEnabled(false);

        if (m_mrc_model->isSubmitting()) {
            ui->mrcSubmitButton->setToolTip(tr("Submitting the MRC request..."));
        }
    }
    if (m_mrc_model->isSubmitting()) {
        ui->mrcFeeBoostSpinBox->setEnabled(false);
        ui->mrcFeeBoostRaiseToMinimumButton->setEnabled(false);
    }

    showMRCStatus(m_mrc_model->getMRCModelStatus());
}

void MRCRequestPage::showMRCStatus(const MRCModel::ModelStatus& status) {
    switch (status) {
    case MRCModel::ModelStatus::NOT_VALID_RESEARCHER:
        ui->waitForBlockUpdateLabel->setText(tr("You must have an active beacon and the wallet must be in solo mode to "
                                                "submit MRCs."));
        ui->waitForNextBlockUpdateFrame->show();
        ui->mrcStatusSubmitFrame->hide();
        return;
    case MRCModel::ModelStatus::INVALID_BLOCK_VERSION:
        ui->waitForBlockUpdateLabel->setText(tr("The block version must be v12 or higher to submit MRCs."));
        ui->waitForNextBlockUpdateFrame->show();
        ui->mrcStatusSubmitFrame->hide();
        return;
    case MRCModel::ModelStatus::OUT_OF_SYNC:
        ui->waitForBlockUpdateLabel->setText(tr("The wallet must be in sync to submit MRCs."));
        ui->waitForNextBlockUpdateFrame->show();
        ui->mrcStatusSubmitFrame->hide();
        return;
    case MRCModel::ModelStatus::NO_BLOCK_UPDATE_FROM_INIT:
        ui->waitForBlockUpdateLabel->setText(tr("A block update must have occurred after wallet start or sync to submit "
                                                "MRCs."));
        ui->waitForNextBlockUpdateFrame->show();
        ui->mrcStatusSubmitFrame->hide();
        return;
    case MRCModel::ModelStatus::INSUFFICIENT_MATURE_FUNDS:
        ui->waitForBlockUpdateLabel->setText(tr("You must have a mature balance of at least 1 GRC to submit an MRC."));
        ui->waitForNextBlockUpdateFrame->show();
        ui->mrcStatusSubmitFrame->hide();
        return;
    case MRCModel::ModelStatus::VALID:
        ui->waitForBlockUpdateLabel->setText("");
        ui->waitForNextBlockUpdateFrame->hide();
        ui->mrcStatusSubmitFrame->show();
        return;
    }
    assert(false);
}

QString MRCRequestPage::formatDuration(int64_t seconds)
{
    const int64_t days = seconds / 86400;
    const int64_t hours = (seconds % 86400) / 3600;
    const int64_t minutes = (seconds % 3600) / 60;

    if (days > 0) return tr("%1 d %2 h").arg(days).arg(hours);
    if (hours > 0) return tr("%1 h %2 m").arg(hours).arg(minutes);
    return tr("%1 m").arg(minutes);
}

void MRCRequestPage::submitMRC()
{
    MRCRequestStatus s;
    QString e;
    QString message;

    if (!m_mrc_model) return;

    // Nothing to confirm if the request cannot be submitted now; do not open
    // the unlock prompt for it.
    if (!m_mrc_model->canSubmit()) return;

    // The terms the user confirmed are the ones on the page at the click. The
    // unlock prompt runs a nested event loop, in which a push or a quote can
    // change the figures, so take them before it.
    const CAmount confirmed_fee = m_mrc_model->getMRCTotalFee();
    const CAmount confirmed_net = m_mrc_model->getMRCNetPayout();

    // Ask for an unlock, the same way the send dialog and every other contract
    // surface does. This page was the one that did not, which mattered once the
    // builder began refusing a staking-only wallet: the claim simply failed and
    // the only sign was a tooltip.
    //
    // A researcher who unlocked for staking is exactly who files these, so
    // refusing outright would be hostile. The context begins a Contract
    // capability for this claim and widens nothing, so the node keeps staking
    // throughout. The submit runs on a worker thread, so the context is handed
    // to the model, which releases it when the submit ends or when the model is
    // destroyed, even if this page never hears of it.
    //
    // MRCModel dereferences its wallet model in its own constructor, so a
    // constructed model always has one.
    auto unlock = std::make_unique<WalletModel::UnlockContext>(m_wallet_model->requestUnlock(CapabilityKind::Contract));

    if (!unlock->isValid()) {
        // Cancelled or wrong passphrase. Nothing was begun and nothing
        // changed, so a wallet that was staking is still staking. The fee
        // boost is left alone so a retry keeps it.

        ui->mrcSubmitButton->setToolTip(tr("The wallet must be unlocked to submit a manual "
                                           "research claim."));
        return;
    }

    // Re-sync before submitting. A capability begun on a locked wallet unlocks
    // it for staking only, and that status change arrives as a queued event,
    // which the dialog's own nested event loop may have drained or not, so the
    // model's cached lock state is whatever that race left.
    //
    // Hand it the live status rather than calling refresh(): refresh() READS
    // the cached flag and never writes it. This is the only writer.
    m_mrc_model->walletStatusChanged(static_cast<int>(m_wallet_model->getEncryptionStatus()));

    if (!m_mrc_model->submitMRC(s, e, confirmed_fee, confirmed_net, std::move(unlock))) {
        message = e + " MRC request cannot be submitted.";

        ui->mrcSubmitButton->setToolTip(message);
    }

    // On success the page is busy until submitFinished().
}

void MRCRequestPage::submitFinished(bool success)
{
    if (success) {
        // Since MRC was successfully submitted, reset the fee boost to zero.
        CAmount fee_boost = 0;

        ui->mrcFeeBoostSpinBox->setValue(fee_boost);
        m_mrc_model->setMRCFeeBoost(fee_boost);
    }

    updateMRCStatus();
}
