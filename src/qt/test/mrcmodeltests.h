// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_MRCMODELTESTS_H
#define BITCOIN_QT_TEST_MRCMODELTESTS_H

#include <QObject>
#include <QTest>

//! The MRC model classifies from the state the core pushes, takes fee-boost
//! quotes from the core on request, and submits on the terms the user saw.
class MRCModelTests : public QObject
{
    Q_OBJECT

private slots:
    void mrc_model_takes_no_core_call_on_a_push();
    void mrc_model_shows_out_of_sync_while_absent();
    void the_timing_getters_carry_the_pushed_data();
    void the_timing_rows_render_on_the_page();
    void fee_boost_quote_latest_answer_wins();
    void a_push_with_an_unchanged_mrc_part_does_not_requote();
    void fresh_terms_survive_an_unchanged_push();
    void a_failed_quote_is_a_create_error_not_a_balance_error();
    void a_late_quote_does_not_undo_an_out_of_sync_push();
    void submit_sends_the_confirmed_terms();
    void the_submit_unlock_is_released_when_the_submit_finishes();
    void the_submit_unlock_is_released_when_the_model_is_destroyed_mid_submit();
    void submit_sends_the_terms_given_at_the_click();
    void submit_refused_on_changed_terms_shows_fresh_figures();
    void submit_error_shows_the_error_and_requotes();
    void mrc_page_follows_lock_state_and_refuses_when_locked();
    void history_fee_splits_resolve_once_per_key_through_the_worker();
    void the_pay_limit_fee_row_waits_for_queue_entries();
};

#endif // BITCOIN_QT_TEST_MRCMODELTESTS_H
