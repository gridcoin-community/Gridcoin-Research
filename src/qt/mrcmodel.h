// Copyright (c) 2014-2022 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_QT_MRCMODEL_H
#define GRIDCOIN_QT_MRCMODEL_H

#include <QFutureWatcher>
#include <QObject>
#include <QString>
#include <QTimer>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "amount.h"
#include "interfaces/mrc.h"
#include "qt/notificationlifetime.h"
#include "qt/walletmodel.h"

class ClientModel;
class ResearcherModel;
class MRCRequestPage;
class GuiStateCache;

namespace interfaces {
class GuiState;
class Handler;
class MRC;
} // namespace interfaces

//!
//! \brief The MRCRequestStatus enum describes the status of the MRC request
//!
enum class MRCRequestStatus
{
    NONE,
    ELIGIBLE,
    NOT_VALID_RESEARCHER,
    CREATE_ERROR,
    PENDING,
    QUEUE_FULL,
    PENDING_CANCEL,
    STALE_CANCEL,
    ZERO_PAYOUT,
    EXCESSIVE_FEE,
    WALLET_LOCKED,
    SUBMIT_ERROR,
    INSUFFICIENT_MATURE_FUNDS
};

//!
//! \brief The MRCModel class provides a GUI model of the state of the MRC queue and the researcher's MRC status
//!
//! Note that the MRC queue is "synthetic". It is filtered from the transactions in the memory pool and consists
//! of the transactions that have a valid MRC contract.
//!
//! The model takes no core lock and makes no core read on the GUI thread. It
//! classifies from the MRC part of the state the core pushes (GuiStateCache),
//! asks the core for a quote when the fee boost is not zero, and submits through
//! interfaces::MRC::submitConfirmed on a worker thread.
class MRCModel : public QObject
{
    Q_OBJECT

public:
    explicit MRCModel(interfaces::MRC& mrc,
                      interfaces::GuiState& gui_state,
                      WalletModel* wallet_model,
                      ClientModel* client_model,
                      ResearcherModel* researcher_model,
                      QObject* parent = nullptr);
    ~MRCModel();

    //!
    //! \brief The ModelStatus enum describes the overall status of the MRC model.
    //!
    //! The MRC request widgets are only shown in the MRCRequestPage if the model is VALID.
    //!
    enum ModelStatus {
        VALID,
        NOT_VALID_RESEARCHER,
        INVALID_BLOCK_VERSION,
        OUT_OF_SYNC,
        NO_BLOCK_UPDATE_FROM_INIT,
        INSUFFICIENT_MATURE_FUNDS
    };

    WalletModel* getWalletModel();

    void showMRCDialog();
    void setMRCFeeBoost(CAmount& fee);
    int getMRCFeeBoost();
    int getMRCQueueLength();
    int getMRCPos();
    CAmount getMRCQueueTailFee();
    CAmount getMRCQueuePayLimitFee();
    CAmount getMRCQueueHeadFee();
    CAmount getMRCMinimumSubmitFee();
    CAmount getMRCReward();
    int getMRCOutputLimit();
    ModelStatus getMRCModelStatus();

    //! Seconds until a new claim pays a positive amount; -1 when no estimate
    //! is possible. Pass-through of the snapshot's seconds_until_payable, so
    //! it costs no core read.
    int64_t getMRCSecondsUntilPayable() const { return m_snap.seconds_until_payable; }

    //! What submitting now would do, consensus-wise: the snapshot's
    //! interfaces::MRCSubmitZone value. Pass-through, so it costs no core
    //! read.
    interfaces::MRCSubmitZone getMRCSubmitZone() const { return m_snap.submit_zone; }

    //! Whether the current fee fits the next block's pay slots; a raw-fee
    //! approximation of what stakers decide by fee rate. Pass-through, so it
    //! costs no core read.
    bool isMRCWithinPayWindow() const { return m_snap.within_pay_window; }

    //! The wallet's own estimated time to stake (63.2 % confidence), from the
    //! pushed GuiStateSnapshot; false with no estimate (miner not staking or
    //! weight too small). Pairs with the MRC countdown for the claim page's
    //! wait comparison. Pass-through, so it costs no core read.
    bool hasEstimatedTimeToStake() const { return m_has_etts; }

    //! The network's foundation side-stake address (encoded), from the
    //! snapshot: the address that receives the foundation share of every MRC
    //! fee, used by the MRC page's history rail to pick the foundation output
    //! among the wallet's own records. Pass-through, so it costs no core read.
    QString getFoundationAddress() const { return QString::fromStdString(m_snap.foundation_address); }

    //! The resolved fee split of one claim's payout output (the split of the
    //! claim in block \p txid paid from output \p vout), or empty while the
    //! worker has not delivered it. Served from a cache that survives the
    //! history rebuilds: a confirmed block's split is immutable.
    std::optional<interfaces::MRCBlockFees> cachedBlockFees(const uint256& txid,
                                                            unsigned int vout) const;

    //! Ask for the fee splits the page still lacks. Cheap on the GUI thread
    //! by construction: already-cached and already-queued keys are dropped,
    //! and the lookups - each of which takes cs_main and reads a block from
    //! disk inside the node - run on a worker thread through the seam.
    //! blockFeesResolved fires when a batch lands; if keys arrive during a
    //! batch, the next batch starts right after.
    void requestBlockFees(const std::vector<std::pair<uint256, unsigned int>>& keys);

    //! \\brief getEstimatedTimeToStakeSeconds: valid only when
    //! hasEstimatedTimeToStake().
    double getEstimatedTimeToStakeSeconds() const { return m_etts_seconds; }
    bool isMRCError(MRCRequestStatus& s, QString& e);
    MRCRequestStatus getMRCRequestStatus() const { return m_mrc_status; }

    //! The total fee the request pays: the boosted fee when a boost is set, else
    //! the minimum fee. Shows the fresh figure after a submit refused on changed
    //! terms.
    CAmount getMRCTotalFee() const;
    //! The reward less the total fee.
    CAmount getMRCNetPayout() const;

    //! A quote for the current fee boost is outstanding; the figures shown are
    //! not yet those of the boost.
    bool isQuoteUpdating() const { return m_quote_updating; }
    //! A submit is running on its worker thread.
    bool isSubmitting() const { return m_submitting; }
    //! The message of the last refused or failed submit (empty if none), kept
    //! until the next submit or fee boost edit.
    QString getSubmitNotice() const { return m_submit_notice; }

    //! Starts the submit. \p confirmed_fee and \p confirmed_net are the terms
    //! the user confirmed at the click (the figures then shown); the core holds
    //! the send to them, whatever the figures have become since. Returns false,
    //! with \p e set, if the request cannot be submitted now; true once the
    //! submit runs. The outcome arrives as submitFinished().
    //!
    //! \p unlock is the unlock the caller took for this submit (it may be null).
    //! The model owns it from here: it is released when the submit finishes,
    //! before submitFinished() is emitted, or when the model is destroyed, and at
    //! once if the submit does not start. The page may be gone by then, so it
    //! cannot be the owner.
    bool submitMRC(MRCRequestStatus& s, QString& e, CAmount confirmed_fee, CAmount confirmed_net,
                   std::unique_ptr<WalletModel::UnlockContext> unlock);
    //! The request can be submitted now: eligible, no quote outstanding, no
    //! submit running.
    bool canSubmit() const
    {
        return m_mrc_status == MRCRequestStatus::ELIGIBLE && !m_quote_updating && !m_submitting;
    }
    bool isWalletLocked();

    //! Asks the core to push its state now (the page's update button).
    void requestUpdate();

private:
    void subscribeToQuotes();
    void unsubscribeFromQuotes();

    //! Takes the pushed state into the figures, and quotes again if a fee boost
    //! is set. Called when the cache changes and once at attach.
    void applyPushedState();
    //! applyPushedState's body. \p force takes the pushed figures although the
    //! MRC part is as the last push's, as when a fee boost is cleared.
    void takePushedState(bool force);
    //! Applies an answered quote when it is the latest request's.
    void applyQuote(uint64_t request_id, const interfaces::MRCSnapshot& quote);
    void issueQuote();
    void finishSubmit();
    void waitForSubmit();

    //! The node-side MRC boundary, used only for submitConfirmed on a worker
    //! thread. Owned by bitcoin.cpp and outlives this model.
    interfaces::MRC& m_mrc;
    interfaces::GuiState& m_gui_state;

    //! The pushed state (ClientModel::guiState()). Null only without a client
    //! model.
    GuiStateCache* m_cache;

    //! Retained quote subscription, severed on teardown (issue #3129).
    std::unique_ptr<interfaces::Handler> m_quote_handler;

    //! Closes the destruction race that disconnecting alone leaves open.
    //! See qt/notificationlifetime.h.
    NotificationLifetime m_notify_lifetime;

    WalletModel* m_wallet_model;
    ClientModel* m_client_model;
    ResearcherModel* m_researcher_model;
    MRCRequestPage* m_mrc_request;

    //! The figures being classified: the pushed ones, or the latest quote's.
    interfaces::MRCSnapshot m_snap;

    //! Carried from the pushed GuiStateSnapshot beside the MRC part: the
    //! wallet's stake estimate for the claim page's wait comparison.
    bool m_has_etts = false;
    double m_etts_seconds = 0;
    //! False while the core has pushed no MRC state (out of sync, or not yet).
    bool m_snap_present;

    //! Research subsidy of the last submitted MRC (empty if none pending) --
    //! retained to detect a stale/unbound MRC without a further core read.
    std::optional<CAmount> m_submitted_research_subsidy;
    MRCRequestStatus m_mrc_status;
    CAmount m_reward;
    CAmount m_mrc_min_fee;
    CAmount m_mrc_fee;
    CAmount m_mrc_fee_boost;
    int m_mrc_queue_length;
    int m_mrc_pos;
    CAmount m_mrc_queue_tail_fee;
    CAmount m_mrc_queue_pay_limit_fee;
    CAmount m_mrc_queue_head_fee;
    int m_mrc_output_limit;

    bool m_mrc_error;
    QString m_mrc_error_desc;
    bool m_wallet_locked;

    //! The version gate from the figures (block-driven).
    bool m_block_version_valid;

    int m_init_block_height;
    int m_block_height;
    int m_submitted_height;

    //! The id of the latest quote request; an answer for any other is ignored.
    //! Every fee boost edit takes a new one, so an answer for an earlier boost
    //! can never be applied, even before the debounced request is sent.
    uint64_t m_quote_id;
    bool m_quote_updating;
    QTimer m_quote_timer;

    bool m_submitting;
    QFutureWatcher<interfaces::MRCSubmitResult> m_submit_watcher;

    //! Resolved per-claim fee splits, keyed by MrcFeesCacheKey (txid:vout).
    //! Immutable per key once found; kept across history rebuilds.
    std::map<std::string, interfaces::MRCBlockFees> m_fees_cache;

    //! Keys queued for or in flight on the fee worker (dedup guard).
    std::set<std::string> m_fees_queued;
    std::vector<std::pair<uint256, unsigned int>> m_fees_keys;
    bool m_fees_running{false};

    //! Set by the destructor before joining: no relaunch, no new requests.
    //! Atomic because the worker loop reads it too: an in-flight batch stops
    //! after the lookup running when shutdown begins, bounding the join to
    //! one lookup.
    std::atomic<bool> m_fees_shutdown{false};

    QFutureWatcher<std::vector<std::pair<std::string, interfaces::MRCBlockFees>>>
        m_fees_watcher;

    //! Runs the queued fee lookups on a worker thread.
    void startFeesBatch();

    //! Worker finished: merges the batch into the cache and signals pages.
    void collectFees();
    //! The unlock held for the submit in flight.
    std::unique_ptr<WalletModel::UnlockContext> m_submit_unlock;
    //! Fee and reward the core returned for a submit refused on changed terms.
    std::optional<std::pair<CAmount, CAmount>> m_fresh_terms;
    QString m_submit_notice;

    //! The MRC part of the last push that changed it, to tell an unchanged one.
    bool m_last_pushed_has_mrc = false;
    interfaces::MRCSnapshot m_last_pushed_mrc;

    //! The message of the latest quote, if it failed to compute.
    std::optional<QString> m_quote_failure;

signals:
    void mrcChanged();
    void walletStatusChangedSignal();
    //! A submit ended; \p success is true if the request was sent.
    void submitFinished(bool success);
    //! A batch of history fee splits landed in the cache; pages rebuild.
    void blockFeesResolved();

public slots:
    //!
    //! \brief refresh does the brunt of the work in the MRCModel.
    //!
    //! It classifies the MRC figures the core pushed (or quoted) and provides the necessary information for the
    //! MRCRequestPage to control the MRC submission by the user. It calls no core method.
    //!
    //! It provides structured status and error states of the MRC request(s).
    //!
    void refresh();
    void walletStatusChanged(int encryption_status);
};

#endif // GRIDCOIN_QT_MRCMODEL_H
