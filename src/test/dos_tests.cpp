//
// Unit tests for denial-of-service detection/prevention code
//
#include <algorithm>

#include <boost/date_time/posix_time/posix_time_types.hpp>
#include <boost/test/unit_test.hpp>

#include "test/state_guard.h"

#include "wallet/wallet.h"
#include "net.h"
#include "util.h"
#include "random.h"
#include "banman.h"

#include <test/test_gridcoin.h>

#include <consensus/consensus.h>
#include <net_processing.h>
#include <primitives/sigsection.h>
#include <primitives/transaction.h>
#include <sigscheme.h>
#include <stdexcept>
#include <stdint.h>

// Tests this internal-to-main.cpp method:
extern bool AddOrphanTx(const CTransaction& tx) EXCLUSIVE_LOCKS_REQUIRED(cs_main);
extern unsigned int LimitOrphanTxSize(unsigned int nMaxOrphans) EXCLUSIVE_LOCKS_REQUIRED(cs_main);
extern std::map<uint256, COrphanTx> mapOrphanTransactions GUARDED_BY(cs_main);
extern unsigned int ExpireOrphanTransactions(const int64_t now);
extern std::map<uint256, std::set<uint256> > mapOrphanTransactionsByPrev GUARDED_BY(cs_main);
extern uint64_t nOrphanTransactionsSize GUARDED_BY(cs_main);

// The orphan-tx tests below are single-threaded and drive
// AddOrphanTx / LimitOrphanTxSize / mapOrphanTransactions directly. All
// three are GUARDED_BY / EXCLUSIVE_LOCKS_REQUIRED(cs_main) in main.cpp;
// suppress the analyzer for this file rather than take a lock the tests
// do not need.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wthread-safety-analysis"
#endif

CService ip(uint32_t i)
{
    struct in_addr s;
    s.s_addr = i;
    return CService(CNetAddr(s), Params().GetDefaultPort());
}

BOOST_AUTO_TEST_SUITE(DoS_tests)

BOOST_AUTO_TEST_CASE(DoS_banning)
{
    g_banman->ClearBanned();
    CAddress addr1(ip(0xa0b0c001));
    CNode dummyNode1(INVALID_SOCKET, addr1, "", true);
    dummyNode1.Misbehaving(100); // Should get banned
    BOOST_CHECK(g_banman->IsBanned(addr1));
    BOOST_CHECK(!g_banman->IsBanned(ip(0xa0b0c001|0x0000ff00))); // Different IP, not banned

    CAddress addr2(ip(0xa0b0c002));
    CNode dummyNode2(INVALID_SOCKET, addr2, "", true);
    dummyNode2.Misbehaving(50);
    BOOST_CHECK(!g_banman->IsBanned(addr2)); // 2 not banned yet...
    BOOST_CHECK(g_banman->IsBanned(addr1));  // ... but 1 still should be
    dummyNode2.Misbehaving(50);
    BOOST_CHECK(g_banman->IsBanned(addr2));
}

BOOST_AUTO_TEST_CASE(DoS_banscore)
{
    grc_test::StateGuard guard; // -banscore back to absent, not to "100"

    CNodeStats nodestats;
    g_banman->ClearBanned();
    gArgs.ForceSetArg("-banscore", "111"); // because 11 is my favorite number
    CAddress addr1(ip(0xa0b0c001));
    CNode dummyNode1(INVALID_SOCKET, addr1, "", true);
    dummyNode1.Misbehaving(100);
    BOOST_CHECK(!g_banman->IsBanned(addr1));
    dummyNode1.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 100); // nMisbehavior should be 100.
    dummyNode1.Misbehaving(10);
    BOOST_CHECK(!g_banman->IsBanned(addr1));
    dummyNode1.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 110); // nMisbehavior should be 110.
    dummyNode1.Misbehaving(1);
    BOOST_CHECK(g_banman->IsBanned(addr1));
}

BOOST_AUTO_TEST_CASE(DoS_ban_then_clear_lock_order)
{
    // Misbehaving() reaches BanMan::m_cs_banned through Ban(); ClearBanned()
    // reaches m_misbehavior_cs the other way, through the misbehavior-clear
    // callback. If Misbehaving() bans while still holding m_misbehavior_cs the
    // two orders form an AB-BA, and the pair below is enough to record both
    // edges in one thread -- no concurrency needed to show it.
    //
    // Structured like sync_tests' potential_deadlock_detected: the detector only
    // exists in a DEBUG_LOCKORDER build, so ask it to throw rather than warn
    // there, and let the case degenerate to a plain ban/unban check elsewhere.
    // Setup clear runs BEFORE the throw flag and the table reset: with
    // leftover bans from earlier cases it drives the clear-callback leg,
    // and on the old nesting a conflict here (or in Misbehaving below)
    // would throw OUTSIDE the try/catch and fail the case as an uncaught
    // exception instead of through the assertion it exists for.
    g_banman->ClearBanned();

#ifdef DEBUG_LOCKORDER
    const bool prev_lockorder_abort = GetLockOrderDebugAbort();
    const bool prev_lockorder_throw_exception = GetLockOrderDebugThrowException();

    SetLockOrderDebugAbort(false);
    SetLockOrderDebugThrowException(true);

    // The detector registers each ordered pair once and short-circuits on
    // repeats -- and the earlier DoS cases have already driven both legs
    // non-fatally, so without a reset this case can never observe the
    // conflict and would pass on the unfixed code too (verified by building
    // the old Misbehaving() against this test). Clear the table HERE, after
    // the setup clear: Misbehaving below then makes the pair's first
    // registration (the old nesting's A leg), and the ClearBanned inside the
    // try/catch is what first drives the reverse order -- so the
    // discriminating throw lands exactly where the catch is waiting.
    ResetLockOrderTracking();
#endif

    CAddress addr(ip(0xa0b0c004));
    CNode dummyNode(INVALID_SOCKET, addr, "", true);

    dummyNode.Misbehaving(1000); // over -banscore whatever an earlier case left it at
    BOOST_CHECK(g_banman->IsBanned(addr));

    bool error_thrown = false;
    try {
        g_banman->ClearBanned();
    } catch (const std::logic_error&) {
        error_thrown = true;
    }

    BOOST_CHECK(!error_thrown);
    BOOST_CHECK(!g_banman->IsBanned(addr));

#ifdef DEBUG_LOCKORDER
    SetLockOrderDebugAbort(prev_lockorder_abort);
    SetLockOrderDebugThrowException(prev_lockorder_throw_exception);
#endif
}

BOOST_AUTO_TEST_CASE(DoS_bantime)
{
    grc_test::StateGuard guard; // mock time back to 0 on exit

    CNodeStats nodestats;
    g_banman->ClearBanned();
    int64_t nStartTime = GetTime();
    SetMockTime(nStartTime); // Overrides future calls to GetTime()

    CAddress addr(ip(0xa0b0c001));
    CNode dummyNode(INVALID_SOCKET, addr, "", true);

    dummyNode.Misbehaving(100);
    BOOST_CHECK(g_banman->IsBanned(addr));

    SetMockTime(nStartTime+60*60);
    BOOST_CHECK(g_banman->IsBanned(addr));

    SetMockTime(nStartTime+60*60*24+1);
    BOOST_CHECK(!g_banman->IsBanned(addr));
    dummyNode.copyStats(nodestats);
    BOOST_CHECK(!nodestats.nMisbehavior); // nMisbehavior should be back to zero.
}

BOOST_AUTO_TEST_CASE(DoS_misbehavior_decay)
{
    grc_test::StateGuard guard; // mock time back to 0 on exit

    CNodeStats nodestats;
    g_banman->ClearBanned();
    int64_t nStartTime = GetTime();
    SetMockTime(nStartTime); // Overrides future calls to GetTime()

    CAddress addr(ip(0xa0b0c001));
    CNode dummyNode(INVALID_SOCKET, addr, "", true);
    dummyNode.Misbehaving(50);
    dummyNode.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 50); // nMisbehavior should be 50.

    SetMockTime(nStartTime + 431); // Advance time 431 seconds.
    dummyNode.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 50); // nMisbehavior should still be 50.

    SetMockTime(nStartTime + 432); // Advance time 431 seconds.
    dummyNode.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 49); // nMisbehavior should still be 49.

    SetMockTime(nStartTime + 6*60*60); // Advance time 6 hours.
    dummyNode.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 25); // nMisbehavior should be 25.

    SetMockTime(nStartTime + 12*60*60); // Advance time 12 hours.
    dummyNode.copyStats(nodestats);
    BOOST_CHECK(nodestats.nMisbehavior == 0); // nMisbehavior should be 0.
}

CTransaction RandomOrphan() NO_THREAD_SAFETY_ANALYSIS
{
    auto it = mapOrphanTransactions.lower_bound(InsecureRand256());
    if (it == mapOrphanTransactions.end())
        it = mapOrphanTransactions.begin();
    return it->second.tx;
}

BOOST_AUTO_TEST_CASE(DoS_mapOrphans)
{
    CKey key;
    key.MakeNewKey(true);
    CBasicKeyStore keystore;
    BOOST_CHECK(keystore.AddKey(key));

    // 50 orphan transactions:
    for (int i = 0; i < 50; i++)
    {
        CMutableTransaction mtx;
        mtx.vin.resize(1);
        mtx.vin[0].prevout.n = 0;
        mtx.vin[0].prevout.hash = InsecureRand256();
        mtx.vin[0].scriptSig << OP_1;
        mtx.vout.resize(1);
        mtx.vout[0].nValue = 1*CENT;
        mtx.vout[0].scriptPubKey.SetDestination(key.GetPubKey().GetID());
        AddOrphanTx(CTransaction(mtx));
    }

    // ... and 50 that depend on other orphans:
    for (int i = 0; i < 50; i++)
    {
        CTransaction txPrev = RandomOrphan();

        CMutableTransaction mtx;
        mtx.vin.resize(1);
        mtx.vin[0].prevout.n = 0;
        mtx.vin[0].prevout.hash = txPrev.GetHash();
        mtx.vout.resize(1);
        mtx.vout[0].nValue = 1*CENT;
        mtx.vout[0].scriptPubKey.SetDestination(key.GetPubKey().GetID());
        BOOST_CHECK(SignSignature(keystore, txPrev, mtx, 0));
        AddOrphanTx(CTransaction(mtx));
    }

    // This really-big orphan should be ignored:
    for (int i = 0; i < 10; i++)
    {
        CTransaction txPrev = RandomOrphan();

        CMutableTransaction mtx;
        mtx.vout.resize(1);
        mtx.vout[0].nValue = 1*CENT;
        mtx.vout[0].scriptPubKey.SetDestination(key.GetPubKey().GetID());
        mtx.vin.resize(500);
        for (unsigned int j = 0; j < mtx.vin.size(); j++)
        {
            mtx.vin[j].prevout.n = j;
            mtx.vin[j].prevout.hash = txPrev.GetHash();
        }
        BOOST_CHECK(SignSignature(keystore, txPrev, mtx, 0));
        // Reuse same signature for other inputs
        // (they don't have to be valid for this test)
        for (unsigned int j = 1; j < mtx.vin.size(); j++)
            mtx.vin[j].scriptSig = mtx.vin[0].scriptSig;

        BOOST_CHECK(!AddOrphanTx(CTransaction(mtx)));
    }

    // Test LimitOrphanTxSize() function:
    LimitOrphanTxSize(40);
    BOOST_CHECK(mapOrphanTransactions.size() <= 40);
    LimitOrphanTxSize(10);
    BOOST_CHECK(mapOrphanTransactions.size() <= 10);
    LimitOrphanTxSize(0);
    BOOST_CHECK(mapOrphanTransactions.empty());
    BOOST_CHECK(mapOrphanTransactionsByPrev.empty());
}

//! An orphan past ORPHAN_TX_EXPIRE_SECONDS is swept. The count limit alone does
//! not reclaim it: LimitOrphanTxSize only runs when something new is inserted,
//! and EraseOrphanTx only fires when a parent arrives, so a peer that fills the
//! pool and then falls silent leaves it full. Boundary checked from both sides,
//! matching the orphan-block and PSGT-pool expiry tests.
BOOST_AUTO_TEST_CASE(DoS_orphan_tx_expiry) NO_THREAD_SAFETY_ANALYSIS
{
    LimitOrphanTxSize(0);
    BOOST_REQUIRE(mapOrphanTransactions.empty());

    constexpr int64_t received_at = 1700003000;

    SetMockTime(received_at);

    CKey key;
    key.MakeNewKey(true);
    CBasicKeyStore keystore;
    keystore.AddKey(key);

    CMutableTransaction mtx;
    mtx.vin.resize(1);
    mtx.vin[0].prevout.n = 0;
    mtx.vin[0].prevout.hash = InsecureRand256();     // parent we will never see
    mtx.vin[0].scriptSig << OP_1;
    mtx.vout.resize(1);
    mtx.vout[0].nValue = 1 * CENT;
    mtx.vout[0].scriptPubKey.SetDestination(key.GetPubKey().GetID());

    BOOST_REQUIRE(AddOrphanTx(CTransaction(mtx)));
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), 1u);

    // Exactly at the TTL: kept.
    BOOST_CHECK_EQUAL(ExpireOrphanTransactions(received_at + ORPHAN_TX_EXPIRE_SECONDS), 0u);
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), 1u);

    // One second past: swept, and the by-prev index goes with it.
    BOOST_CHECK_EQUAL(ExpireOrphanTransactions(received_at + ORPHAN_TX_EXPIRE_SECONDS + 1), 1u);
    BOOST_CHECK(mapOrphanTransactions.empty());
    BOOST_CHECK(mapOrphanTransactionsByPrev.empty());

    SetMockTime(0);
}

namespace {
//! The bytes a transaction is written in for the network.
unsigned int WholeSize(const CTransaction& tx)
{
    return GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION);
}

//! A transaction that waits for a parent this node will never see, with one output whose script is
//! `script_size` bytes. With `entries` above zero it is version 3 and holds a signature section of that
//! many entries of the hash-based algorithm's lengths. Holding a transaction asks nothing of it but
//! its form, so nothing here is signed.
CTransaction WaitingTransaction(const size_t script_size, const unsigned int entries)
{
    CMutableTransaction mtx;
    mtx.vin.resize(1);
    mtx.vin[0].prevout.n = 0;
    mtx.vin[0].prevout.hash = InsecureRand256();
    mtx.vout.resize(1);
    mtx.vout[0].nValue = 1 * CENT;

    const std::vector<unsigned char> script_bytes(script_size, OP_NOP);
    mtx.vout[0].scriptPubKey = CScript(script_bytes.begin(), script_bytes.end());

    if (entries > 0) {
        const sigscheme::Algorithm algorithm = sigscheme::Algorithm::SLH_DSA_SHA2_128S;
        const sigscheme::Form& form = sigscheme::GetForm(algorithm);

        mtx.nVersion = 3;
        mtx.sig_section.emplace();

        for (unsigned int i = 0; i < entries; ++i) {
            TxSignatureEntry entry;
            entry.algorithm = algorithm;
            entry.public_key.assign(form.public_key_size, static_cast<unsigned char>(i));
            entry.inputs = {0};
            entry.signature.assign(form.signature_size, static_cast<unsigned char>(i));

            mtx.sig_section->entries.push_back(std::move(entry));
        }
    }

    return CTransaction(mtx);
}

//! The sum of the sizes of the transactions held, worked out from the transactions themselves.
uint64_t HeldBytes() NO_THREAD_SAFETY_ANALYSIS
{
    uint64_t total = 0;

    for (const auto& held : mapOrphanTransactions) {
        total += WholeSize(held.second.tx);
    }

    return total;
}
} // namespace

//! A transaction is held for its parent when its base part is 5,000 bytes or less. For a transaction
//! with no signature section that is the whole of it, as it always was. A section is not measured
//! there: it is held with its transaction, and counted in the bytes of all held.
BOOST_AUTO_TEST_CASE(DoS_orphan_tx_is_held_by_the_size_of_its_base_part) NO_THREAD_SAFETY_ANALYSIS
{
    LimitOrphanTxSize(0);
    BOOST_REQUIRE(mapOrphanTransactions.empty());
    BOOST_REQUIRE_EQUAL(nOrphanTransactionsSize, 0u);

    BOOST_CHECK_EQUAL(MAX_ORPHAN_TX_BASE_SIZE, 5000u);

    // A script of 300 bytes or more is written with a length of three bytes, so the script's size moves
    // the transaction's size byte for byte.
    const size_t script_at_bound = 4000 + (MAX_ORPHAN_TX_BASE_SIZE - WholeSize(WaitingTransaction(4000, 0)));

    const CTransaction plain_at_bound = WaitingTransaction(script_at_bound, 0);
    const CTransaction plain_over = WaitingTransaction(script_at_bound + 1, 0);

    BOOST_REQUIRE_EQUAL(WholeSize(plain_at_bound), 5000u);
    BOOST_REQUIRE_EQUAL(WholeSize(plain_over), 5001u);

    BOOST_CHECK(AddOrphanTx(plain_at_bound));
    BOOST_CHECK(!AddOrphanTx(plain_over));
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), 1u);
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, 5000u);

    // With a section: the base part alone is measured against the 5,000.
    const size_t v3_script_at_bound = 4000 + (MAX_ORPHAN_TX_BASE_SIZE
        - (WholeSize(WaitingTransaction(4000, 2)) - GetSigSectionSize(WaitingTransaction(4000, 2))));

    const CTransaction section_at_bound = WaitingTransaction(v3_script_at_bound, 2);
    const CTransaction section_over = WaitingTransaction(v3_script_at_bound + 1, 2);

    BOOST_REQUIRE_EQUAL(WholeSize(section_at_bound) - GetSigSectionSize(section_at_bound), 5000u);
    BOOST_REQUIRE_EQUAL(WholeSize(section_over) - GetSigSectionSize(section_over), 5001u);
    BOOST_REQUIRE_GT(WholeSize(section_at_bound), 20000u);

    BOOST_CHECK(AddOrphanTx(section_at_bound));
    BOOST_CHECK(!AddOrphanTx(section_over));
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), 2u);
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, 5000u + WholeSize(section_at_bound));
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, HeldBytes());

    // The same transaction is not held, or counted, twice.
    BOOST_CHECK(!AddOrphanTx(section_at_bound));
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, HeldBytes());

    // What leaves is taken off the count, whichever way it leaves.
    BOOST_CHECK_EQUAL(LimitOrphanTxSize(1), 1u);
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), 1u);
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, HeldBytes());

    BOOST_CHECK_EQUAL(ExpireOrphanTransactions(GetAdjustedTime() + ORPHAN_TX_EXPIRE_SECONDS + 1), 1u);
    BOOST_CHECK(mapOrphanTransactions.empty());
    BOOST_CHECK(mapOrphanTransactionsByPrev.empty());
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, 0u);
}

//! The bytes of all transactions held are bounded together at 50,000,000: what 10,000 transactions of
//! 5,000 bytes come to, so transactions with no section are bounded by their count before they reach it,
//! as they always were. Transactions that bring a section reach it sooner, and then some are let go
//! until the rest fit.
BOOST_AUTO_TEST_CASE(DoS_orphan_tx_bytes_are_bounded_together) NO_THREAD_SAFETY_ANALYSIS
{
    LimitOrphanTxSize(0);
    BOOST_REQUIRE(mapOrphanTransactions.empty());
    BOOST_REQUIRE_EQUAL(nOrphanTransactionsSize, 0u);

    BOOST_CHECK_EQUAL(MAX_ORPHAN_TRANSACTIONS, 10000u);
    BOOST_CHECK_EQUAL(MAX_ORPHAN_TRANSACTIONS_SIZE, 50000000u);

    // Twenty hash-based entries: the largest section relay passes, near enough.
    const unsigned int each = WholeSize(WaitingTransaction(100, 20));
    BOOST_REQUIRE_GT(each, 150000u);
    BOOST_REQUIRE_LT(each, 165000u);

    const unsigned int fit = MAX_ORPHAN_TRANSACTIONS_SIZE / each;

    for (unsigned int i = 0; i < fit; ++i) {
        BOOST_REQUIRE(AddOrphanTx(WaitingTransaction(100, 20)));
    }

    BOOST_REQUIRE_EQUAL(nOrphanTransactionsSize, uint64_t{fit} * each);
    BOOST_REQUIRE_LE(nOrphanTransactionsSize, MAX_ORPHAN_TRANSACTIONS_SIZE);

    // Within the bound, and far under the count: nothing is let go.
    BOOST_CHECK_EQUAL(LimitOrphanTxSize(MAX_ORPHAN_TRANSACTIONS), 0u);
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), fit);

    // Three more take the bytes past the bound: three are let go, whichever they are, and the rest fit.
    for (unsigned int i = 0; i < 3; ++i) {
        BOOST_REQUIRE(AddOrphanTx(WaitingTransaction(100, 20)));
    }

    BOOST_REQUIRE_GT(nOrphanTransactionsSize, MAX_ORPHAN_TRANSACTIONS_SIZE);

    BOOST_CHECK_EQUAL(LimitOrphanTxSize(MAX_ORPHAN_TRANSACTIONS), 3u);
    BOOST_CHECK_EQUAL(mapOrphanTransactions.size(), fit);
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, uint64_t{fit} * each);
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, HeldBytes());

    LimitOrphanTxSize(0);
    BOOST_CHECK(mapOrphanTransactions.empty());
    BOOST_CHECK(mapOrphanTransactionsByPrev.empty());
    BOOST_CHECK_EQUAL(nOrphanTransactionsSize, 0u);
}

BOOST_AUTO_TEST_CASE(DoS_validation_state)
{
    // --- Part 1: CValidationState unit behavior ---

    // Fresh state is valid, DoS = 0
    {
        CValidationState state;
        BOOST_CHECK(state.IsValid());
        BOOST_CHECK(!state.IsInvalid());
        BOOST_CHECK(!state.IsError());
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
        int nDoS = -1;
        BOOST_CHECK(!state.IsInvalid(nDoS));
        BOOST_CHECK_EQUAL(nDoS, -1); // unchanged when valid
    }

    // DoS() sets INVALID mode and accumulates score
    {
        CValidationState state;
        state.DoS(10, false, "reason1");
        BOOST_CHECK(!state.IsValid());
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 10);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "reason1");

        // Accumulates
        state.DoS(25, false, "reason2");
        BOOST_CHECK_EQUAL(state.GetDoS(), 35);

        // IsInvalid(nDoS) extracts accumulated score
        int nDoS = 0;
        BOOST_CHECK(state.IsInvalid(nDoS));
        BOOST_CHECK_EQUAL(nDoS, 35);
    }

    // Invalid() sets INVALID with DoS = 0
    {
        CValidationState state;
        state.Invalid(false, "soft-invalid");
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 0);
    }

    // Error() sets ERROR mode (not INVALID)
    {
        CValidationState state;
        state.Error("runtime-error");
        BOOST_CHECK(state.IsError());
        BOOST_CHECK(!state.IsInvalid());
        BOOST_CHECK(!state.IsValid());
        int nDoS = -1;
        BOOST_CHECK(!state.IsInvalid(nDoS));
        BOOST_CHECK_EQUAL(nDoS, -1);
    }

    // --- Part 2: CheckTransaction sets DoS via state ---

    // Empty vin → DoS 10
    {
        CMutableTransaction mtx;
        mtx.vout.resize(1);
        mtx.vout[0].nValue = 1 * CENT;
        CValidationState state;
        BOOST_CHECK(!CheckTransaction(CTransaction(mtx), state));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 10);
    }

    // Empty vout → DoS 10
    {
        CMutableTransaction mtx;
        mtx.vin.resize(1);
        mtx.vin[0].prevout.hash = InsecureRand256();
        mtx.vin[0].prevout.n = 0;
        CValidationState state;
        BOOST_CHECK(!CheckTransaction(CTransaction(mtx), state));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 10);
    }

    // Negative output value → DoS 100
    {
        CMutableTransaction mtx;
        mtx.vin.resize(1);
        mtx.vin[0].prevout.hash = InsecureRand256();
        mtx.vin[0].prevout.n = 0;
        mtx.vout.resize(1);
        mtx.vout[0].nValue = -1;
        CValidationState state;
        BOOST_CHECK(!CheckTransaction(CTransaction(mtx), state));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    // --- Part 3: P2P glue pattern works ---
    // Simulates the exact code path from main.cpp ProcessMessage("tx"/BLOCK)
    {
        CTransaction tx; // empty vin+vout
        CValidationState state;
        CheckTransaction(tx, state);

        int nDoS = 0;
        if (state.IsInvalid(nDoS) && nDoS > 0)
        {
            // This would call pfrom->Misbehaving(nDoS) in production
            BOOST_CHECK(nDoS > 0);
        }
        else
        {
            BOOST_ERROR("Expected IsInvalid with nDoS > 0 for empty transaction");
        }
    }
}

// Helper: create a minimal block that passes CheckBlock structural checks.
// Uses height=0 (≤ nGrandfather) and disables PoW/merkle/sig checks.
// The block has a single coinbase tx with a valid scriptSig.
static CBlock CreateMinimalBlock()
{
    CBlock block;
    block.nVersion = 10; // pre-contract version avoids claim contract checks
    block.hashPrevBlock = uint256S("0x1"); // non-null to skip genesis bypass
    block.nTime = GetAdjustedTime();
    block.nBits = 0x1d00ffff;

    CMutableTransaction mtxCoinbase;
    mtxCoinbase.vin.resize(1);
    mtxCoinbase.vin[0].prevout.SetNull();
    mtxCoinbase.vin[0].scriptSig = CScript() << 0 << 0;
    mtxCoinbase.vout.resize(1);
    mtxCoinbase.vout[0].nValue = 0;
    block.vtx.push_back(CTransaction(std::move(mtxCoinbase)));

    return block;
}

BOOST_AUTO_TEST_CASE(DoS_checkblock_validation_state)
{
    // All tests use height=0 and disable PoW/merkle/sig to isolate structural checks.
    // CheckBlock requires cs_main.

    // Baseline: minimal block passes
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        CValidationState state;
        BOOST_CHECK_MESSAGE(
            CheckBlock(block, state, 0, false, false, false),
            "Minimal valid block should pass CheckBlock");
    }

    // Empty vtx → DoS 100 (size limits)
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        block.vtx.clear();
        CValidationState state;
        BOOST_CHECK(!CheckBlock(block, state, 0, false, false, false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    // First tx not coinbase → DoS 100
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        // Replace coinbase with a regular tx (non-null prevout)
        CMutableTransaction mtxReplace(block.vtx[0]);
        mtxReplace.vin[0].prevout.hash = uint256S("0xdead");
        mtxReplace.vin[0].prevout.n = 0;
        block.vtx[0] = CTransaction(std::move(mtxReplace));
        CValidationState state;
        BOOST_CHECK(!CheckBlock(block, state, 0, false, false, false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    // Multiple coinbases → DoS 100
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        block.vtx.push_back(block.vtx[0]); // duplicate coinbase
        CValidationState state;
        BOOST_CHECK(!CheckBlock(block, state, 0, false, false, false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    // Duplicate transactions → DoS 100
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        // Add a regular tx, then duplicate it
        CMutableTransaction mtxDup;
        mtxDup.vin.resize(1);
        mtxDup.vin[0].prevout.hash = uint256S("0xbeef");
        mtxDup.vin[0].prevout.n = 0;
        mtxDup.vout.resize(1);
        mtxDup.vout[0].nValue = 1 * CENT;
        CTransaction tx(mtxDup);
        block.vtx.push_back(tx);
        block.vtx.push_back(tx); // same hash → duplicate
        CValidationState state;
        BOOST_CHECK(!CheckBlock(block, state, 0, false, false, false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    // Merkle root mismatch → DoS 100 (enable fCheckMerkleRoot)
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        block.hashMerkleRoot = uint256S("0xbad"); // wrong merkle root
        CValidationState state;
        BOOST_CHECK(!CheckBlock(block, state, 0, false, /*fCheckMerkleRoot=*/true, false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }

    // Block with invalid transaction propagates DoS from CheckTransaction
    {
        LOCK(cs_main);
        CBlock block = CreateMinimalBlock();
        // Add a tx with negative output value → CheckTransaction assigns DoS 100
        CMutableTransaction mtxBad;
        mtxBad.vin.resize(1);
        mtxBad.vin[0].prevout.hash = uint256S("0xcafe");
        mtxBad.vin[0].prevout.n = 0;
        mtxBad.vout.resize(1);
        mtxBad.vout[0].nValue = -1;
        block.vtx.push_back(CTransaction(std::move(mtxBad)));
        CValidationState state;
        BOOST_CHECK(!CheckBlock(block, state, 0, false, false, false));
        BOOST_CHECK(state.IsInvalid());
        BOOST_CHECK_EQUAL(state.GetDoS(), 100);
    }
}

// The sweep erases entries that have decayed to zero and keeps the rest.
BOOST_AUTO_TEST_CASE(DoS_misbehavior_sweep_erases_decayed_entries)
{
    const int64_t start = GetTime();
    SetMockTime(start);

    const CNetAddr decayed = ip(0x0a0b0c0e);
    const CNetAddr current = ip(0x0a0b0c0f);

    g_peerman->Misbehaving(CAddress(CService(decayed, 40000)), 10);

    // Twelve hours on, the first entry has decayed to zero and the second is new.
    SetMockTime(start + 12 * 60 * 60);
    g_peerman->Misbehaving(CAddress(CService(current, 40000)), 90);

    BOOST_CHECK_GE(g_peerman->SweepDecayedMisbehavior(), 1U);
    BOOST_CHECK_EQUAL(g_peerman->ClearMisbehaviorForSubnet(CSubNet(decayed)), 0U);
    BOOST_CHECK_EQUAL(g_peerman->ClearMisbehaviorForSubnet(CSubNet(current)), 1U);

    SetMockTime(0);
}

// A transaction that spends one output twice is refused with a DoS score of 100.
BOOST_AUTO_TEST_CASE(DoS_duplicate_inputs_are_scored)
{
    CMutableTransaction mtx;
    mtx.nVersion = 2;
    const COutPoint prevout(InsecureRand256(), 0);
    mtx.vin.emplace_back(prevout);
    mtx.vin.emplace_back(prevout);
    mtx.vout.emplace_back();
    mtx.vout[0].nValue = COIN;
    mtx.vout[0].scriptPubKey = CScript() << OP_TRUE;

    CValidationState state;
    BOOST_CHECK(!CheckTransaction(CTransaction(mtx), state));

    int dos = 0;
    BOOST_CHECK(state.IsInvalid(dos));
    BOOST_CHECK_EQUAL(dos, 100);
}

BOOST_AUTO_TEST_SUITE_END()

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
