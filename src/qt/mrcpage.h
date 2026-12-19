// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_QT_MRCPAGE_H
#define GRIDCOIN_QT_MRCPAGE_H

#include "amount.h"
#include "interfaces/wallet_tx_channel.h"
#include "mrchistoryrows.h"
#include "uint256.h"

#include <QHash>
#include <QStringList>
#include <QPoint>
#include <QWidget>

#include <vector>

class BitcoinAmountField;
class QLabel;
class MRCModel;
class QPushButton;
class QScrollArea;
class QTimer;
class QVBoxLayout;
class WalletModel;
namespace interfaces { class WalletTxSource; }

//!
//! \brief The MRC tab: queue and fee status on the left, the wallet's own MRC
//! payment history on the right.
//!
//! Additive to the MRC request dialog (MRCRequestPage), which keeps working as
//! the overview page's entry point. The left panel shows the same MRCModel
//! figures the dialog shows, the four claim-timing rows from #3614/#3615, and
//! the pay-vs-stake comparison; the button row drives the same model paths
//! (requestUpdate, setMRCFeeBoost, submitMRC, submitFinished). There is no OK
//! or Close control because this is a tab, not a dialog.
//!
//! The right rail registers its own GRC::VIEW_MRC cursor on the wallet
//! transaction source (stake outputs and claim requests only, newest first)
//! and re-reads it on the cursor's drained events. Rows are grouped by the
//! widget-free view model in mrchistoryrows.{h,cpp}; payment rows carry the
//! claim's fee split — Foundation, Staker, and Researcher(s), one line each
//! — resolved node-side per (txid, vout) from the block's MRC contracts
//! (interfaces::MRC::getBlockMrcFees) through MRCModel's cache and worker,
//! so the figures match getblock for any MRC-paying block, not only stakes
//! whose outputs this wallet tracks, and no core lock is taken on the GUI
//! thread.
//!
class MRCPage : public QWidget
{
    Q_OBJECT

public:
    explicit MRCPage(QWidget* parent = nullptr);

    //! Attach or detach the MRC model (BitcoinGUI::setMRCModel propagates the
    //! nullptr teardown as-is; connections die with the model regardless).
    void setMRCModel(MRCModel* mrc_model);

    //! Attach or detach the wallet model. Registration of the page's
    //! VIEW_MRC cursor happens on attach and its unregistration on detach,
    //! while the previous model's source is still alive (the teardown-ordering
    //! contract in bitcoin.cpp).
    void setWalletModel(WalletModel* wallet_model);

public slots:
    //! Export the rows the rail last showed to a CSV file, in the rail's
    //! order. CSV is the format the other pages' exports use. Wired both to
    //! the rail's Export button and to the window's per-tab Export menu
    //! action, like the other pages' exportClicked.
    void exportHistory();

private slots:
    //! Re-read the MRCModel figures into the left panel (mirrors the
    //! dialog's updateMRCStatus on the rows this page shows).
    void updateStatus();

    //! The Update button: asks the core to push its state now.
    void updateFromCore();

    //! The fee boost field changed: hand it to the model, which quotes and
    //! signals back through mrcChanged.
    void setMRCFeeBoost();

    //! The Submit button: the dialog's confirm-terms-then-submit path.
    void submitMRC();

    //! A submit ended; reset the boost on success, as the dialog does.
    void submitFinished(bool success);

    //! A drained wallet-event batch touched this page's cursor: rebuild the
    //! history rail (debounced through m_history_timer).
    void onWalletEvents(const std::vector<GRC::WalletEvent>& events);

    //! Rebuild the history rail from the VIEW_MRC cursor's rows.
    void rebuildHistory();

    //! The display unit changed: the money figures render through it.
    void displayUnitChanged(int unit);

signals:
    //! Mirrors OverviewPage::transactionClicked: clicking a history row (a
    //! press and release with no drag between) asks the main window to show
    //! the history tab and focus that transaction's row, exactly as a click
    //! on the overview's Recent Transactions does.
    void transactionClicked(const uint256& hash);

protected:
    //! Watches the history rows' widgets for click-without-drag, which emits
    //! transactionClicked. Text selection (press-drag-release) is deliberately
    //! not a click.
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    //! Press positions per watched object (the row entry and its labels), to
    //! tell a click from a selection drag; entries live only between press
    //! and release. Keyed as QObject because that is what eventFilter names.
    QHash<const QObject*, QPoint> m_press_positions;

    void clearHistoryRows();
    void addHistoryRow(const QString& header, const QString& address,
                       const QStringList& fee_lines, const uint256& txid);

    MRCModel* m_mrc_model;

    //! The wallet model and its transaction source, retained so a detach
    //! (nullptr) can unregister this page's cursor while the source lives.
    WalletModel* m_wallet_model;
    interfaces::WalletTxSource* m_tx_source;
    bool m_view_registered;

    // Queue & fees value labels (the captions mirror the dialog's strings).
    QLabel* m_pay_limit_value;
    QLabel* m_queue_count_value;
    QLabel* m_head_fee_value;
    QLabel* m_pay_limit_fee_value;
    QLabel* m_tail_fee_value;
    QLabel* m_position_caption;
    QLabel* m_position_value;
    QLabel* m_min_fee_value;
    QLabel* m_total_fee_value;
    QLabel* m_net_payout_value;
    QLabel* m_zone_value;
    QLabel* m_pay_window_value;
    QLabel* m_payable_value;
    QLabel* m_stake_eta_value;

    BitcoinAmountField* m_fee_boost_field;
    QPushButton* m_update_button;
    QPushButton* m_submit_button;
    QLabel* m_warning_icon;

    // MRC History rail
    QScrollArea* m_history_scroll;
    QWidget* m_history_container;
    QVBoxLayout* m_history_layout;

    //! Debounce for history rebuilds driven by drained event batches.
    QTimer* m_history_timer;

    //! The rows the rail was last built from, kept so the export writes
    //! what the user saw; refreshed by every rebuildHistory().
    std::vector<MrcHistoryRow> m_history_rows;
};

#endif // GRIDCOIN_QT_MRCPAGE_H
