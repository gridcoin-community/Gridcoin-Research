// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_MRCTABPAGE_H
#define BITCOIN_QT_MRCTABPAGE_H

#include "qt/mrcpage.h"

#include <QWidget>

#include <array>
#include <memory>
#include <string>
#include <vector>

class BitcoinAmountField;
class QLabel;
class MRCModel;
class QPushButton;
class QTableWidget;
class WalletModel;

//!
//! \brief The Widgets implementation of the MRC tab page.
//!
//! Presents the front-end-agnostic MrcPage definition (qt/mrcpage.h): the
//! Queue & fees panel with the fee-boost / Update / Submit controls and the
//! warning marker, and the MRC History rail fed by BuildMrcHistoryRows over
//! the wallet's own GRC::VIEW_MRC transaction view. All figures come from
//! MRCModel (queue, fees, terms) and the wallet transaction source (history);
//! the page holds no core state and makes no core read of its own, so the
//! same composition drives a QML page when the timing fields land.
//!
//! The ClaimTiming section of the definition is not rendered here: its data
//! (the MRCSnapshot timing fields) arrives with PR #3615 and the extension
//! point is marked in the layout below.
//!
class MrcTabPage : public QWidget
{
    Q_OBJECT

public:
    explicit MrcTabPage(QWidget* parent = nullptr);

    //! Attach or detach the wallet model. Attaching registers the page's
    //! GRC::VIEW_MRC windowed view (MRC-typed records, newest first) and
    //! keeps the rail live off WalletModel::walletEventsDrained. Detaching
    //! (nullptr, through GuiFrontEnd::detachModels()) unregisters the view
    //! NOW, while the source is still alive — the OverviewTxModel teardown
    //! contract.
    void setWalletModel(WalletModel* walletModel);

    //! Attach or detach the MRC model (propagated unconditionally, including
    //! the nullptr detach: MRCModel is a stack object in StartGridcoinQt).
    void setMRCModel(MRCModel* mrcModel);

private:
    //! The Queue & fees caption for one value label. Every caption is the
    //! existing string of the MRC request dialog (forms/mrcrequestpage.ui),
    //! verbatim; \p field is a QueueFeesField below.
    static QString queueFeesCaption(int field);

    //! Redraws the Queue & fees figures and the controls from the MRC model.
    void refreshQueueFees();

    //! Refetches GRC::VIEW_MRC and rebuilds the history rail through
    //! BuildMrcHistoryRows.
    void refreshHistory();

    //! Mirrors MRCRequestPage::submitMRC: confirms the on-page terms, asks
    //! for the Contract unlock, and hands both to MRCModel::submitMRC.
    void submitMrc();

    //! The Queue & fees value labels, indexed by the row order below.
    enum QueueFeesField {
        PayLimit,
        QueueLength,
        HeadFee,
        PayLimitFee,
        TailFee,
        Position,
        MinimumFee,
        TotalFee,
        NetPayout,
        FieldCount
    };

    WalletModel* m_wallet_model = nullptr;
    MRCModel* m_mrc_model = nullptr;

    //! The Foundation side-stake address the history builder matches the
    //! foundation output on, read once from interfaces::MRC per attach (an
    //! empty string on failure disables the match; the rail then simply
    //! carries no component lines).
    std::string m_foundation_address;

    std::array<QLabel*, FieldCount> m_queue_fees_values{};

    BitcoinAmountField* m_fee_boost = nullptr;
    QPushButton* m_update_button = nullptr;
    QPushButton* m_submit_button = nullptr;
    QLabel* m_warning_marker = nullptr;

    QTableWidget* m_history_table = nullptr;
};

#endif // BITCOIN_QT_MRCTABPAGE_H
