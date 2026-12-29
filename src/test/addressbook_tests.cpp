// Copyright (c) 2024 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chain.h"
#include "key.h"
#include "key_io.h"
#include "primitives/transaction.h"
#include "rpc/blockchain.h"
#include "rpc/protocol.h"
#include "rpc/server.h"
#include "test/test_gridcoin.h"
#include "wallet/wallet.h"
#include "wallet/walletdb.h"
#include "txmempool.h"

#include <univalue.h>

#include <boost/test/unit_test.hpp>

#include "test/state_guard.h"

#include <stdexcept>
#include <string>
#include <vector>

extern CWallet* pwalletMain;

namespace {
//! Make a fresh, deterministic-enough destination for a test by minting a new key.
CTxDestination NewDestination()
{
    CKey key;
    key.MakeNewKey(false);
    return CTxDestination(key.GetPubKey().GetID());
}

//! Reload the persisted address book from the (mock) wallet DB into a throwaway
//! CWallet and return the entry for `dest`. Exercises the real load path
//! (CWalletDB::ReadKeyValue), so it verifies what actually round-trips to disk.
bool ReloadEntry(const CTxDestination& dest, CAddressBookData& out)
{
    CWallet w("wallet.dat");
    bool fFirstRun;
    w.LoadWallet(fFirstRun);

    LOCK(w.cs_wallet);
    auto mi = w.mapAddressBook.find(dest);
    if (mi == w.mapAddressBook.end()) {
        return false;
    }
    out = mi->second;
    return true;
}

//! The shared wallet's entry for an address as it is in memory, or a default one when it has none.
CAddressBookData BookedEntry(const CTxDestination& dest)
{
    LOCK(pwalletMain->cs_wallet);
    const auto it = pwalletMain->mapAddressBook.find(dest);
    return it == pwalletMain->mapAddressBook.end() ? CAddressBookData() : it->second;
}

//! The arguments of a command, as the server hands them over.
UniValue ArgArray(const std::vector<std::string>& args)
{
    UniValue v(UniValue::VARR);
    for (const std::string& a : args) {
        v.push_back(a);
    }
    return v;
}

//! The two post-quantum address forms, with made-up hashes.
std::vector<CTxDestination> PostQuantumDestinations()
{
    return {
        TwoPartAddressHash(uint256(std::vector<unsigned char>(32, 0x51))),
        ScriptAddressHash(uint256(std::vector<unsigned char>(32, 0x52))),
    };
}

constexpr int V16_TEST_HEIGHT = 4'300'000;
} // namespace

// Suite-level guard: loading a wallet through CWalletDB can force -rescan,
// which otherwise stays set for the rest of the process.
BOOST_AUTO_TEST_SUITE(addressbook_tests, *boost::unit_test::fixture<grc_test::StateGuard>())

// A default-constructed entry has an empty label and the "unknown" purpose. This is the
// default that old wallets (which carry only "name" records) inherit on load.
BOOST_AUTO_TEST_CASE(addressbookdata_defaults)
{
    CAddressBookData data;
    BOOST_CHECK(data.name.empty());
    BOOST_CHECK_EQUAL(data.purpose, "unknown");
}

// Setting a label and a purpose persists both, and they survive a reload independently.
BOOST_AUTO_TEST_CASE(name_and_purpose_roundtrip)
{
    const CTxDestination dest = NewDestination();

    BOOST_CHECK(pwalletMain->SetAddressBookName(dest, "alice"));
    BOOST_CHECK(pwalletMain->SetAddressBookPurpose(dest, "receive"));

    // In-memory state.
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[dest].name, "alice");
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[dest].purpose, "receive");
    }

    // Persisted state.
    CAddressBookData reloaded;
    BOOST_REQUIRE(ReloadEntry(dest, reloaded));
    BOOST_CHECK_EQUAL(reloaded.name, "alice");
    BOOST_CHECK_EQUAL(reloaded.purpose, "receive");
}

// The address book takes an address of a post-quantum form from block version 16: when the next block is of that
// version, and not before. A release that does not know the form reads such a record as an entry with no address,
// which it shows as an empty row and cannot remove, so below the gate nothing is booked: no entry, no record, no
// notification, and the two commands that take the address from a person say why. A key-hash address is booked as
// ever.
BOOST_AUTO_TEST_CASE(a_post_quantum_address_is_booked_from_v16_and_not_before)
{
    grc_test::StateGuard state_guard; // the tip's height and its copy

    // The connection ends with the case, also when a failed requirement leaves it early.
    int notifications = 0;
    const boost::signals2::scoped_connection conn = pwalletMain->NotifyAddressBookChanged.connect(
        [&](CWallet*, const CTxDestination&, const std::string&, bool, const std::string&, ChangeType) {
            ++notifications;
        });

    const auto check_not_booked = [&](const CTxDestination& dest, const int tip) {
        g_tip_height.store(tip);
        notifications = 0;

        BOOST_CHECK_MESSAGE(!CWallet::CanBookAddress(dest), "tip " << tip);
        BOOST_CHECK_MESSAGE(!pwalletMain->SetAddressBookName(dest, "carol"), "tip " << tip);
        BOOST_CHECK_MESSAGE(!pwalletMain->SetAddressBookPurpose(dest, "send"), "tip " << tip);

        for (const auto& command : {&setlabel, &setaccount}) {
            try {
                (*command)(ArgArray({EncodeDestination(dest), "carol"}));
                BOOST_ERROR("the command booked the address with tip " << tip);
            } catch (const UniValue& error) {
                BOOST_CHECK_EQUAL(error["code"].get_int(), static_cast<int>(RPC_WALLET_ERROR));
                BOOST_CHECK_EQUAL(error["message"].get_str(),
                                  "An address of this form can be booked once this node's chain reaches block version 16");
            }
        }

        BOOST_CHECK_EQUAL(notifications, 0);
        BOOST_CHECK(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->mapAddressBook.count(dest)) == 0);

        CAddressBookData reloaded;
        BOOST_CHECK_MESSAGE(!ReloadEntry(dest, reloaded), "tip " << tip);
    };

    // No height is set for version 16: no tip is at the gate.
    for (const CTxDestination& dest : PostQuantumDestinations()) {
        for (const int tip : {-1, 0, V16_TEST_HEIGHT - 1, V16_TEST_HEIGHT, 2'000'000'000}) {
            check_not_booked(dest, tip);
        }
    }

    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", V16_TEST_HEIGHT));

    for (const CTxDestination& dest : PostQuantumDestinations()) {
        // The next block is the last below the gate.
        for (const int tip : {-1, 0, V16_TEST_HEIGHT - 2}) {
            check_not_booked(dest, tip);
        }

        // A key-hash address is booked there as ever.
        const CTxDestination key_hash = NewDestination();
        BOOST_CHECK(CWallet::CanBookAddress(key_hash));
        BOOST_CHECK(pwalletMain->SetAddressBookName(key_hash, "dave"));
        BOOST_CHECK(pwalletMain->DelAddressBookName(key_hash));

        // The next block is the first of version 16.
        g_tip_height.store(V16_TEST_HEIGHT - 1);
        notifications = 0;

        BOOST_CHECK(CWallet::CanBookAddress(dest));
        BOOST_CHECK(pwalletMain->SetAddressBookName(dest, "carol"));
        BOOST_CHECK(pwalletMain->SetAddressBookPurpose(dest, "send"));
        BOOST_CHECK_EQUAL(notifications, 2);

        // A failed check here goes on to the removal below, so that nothing is left in the shared wallet.
        CAddressBookData reloaded;
        BOOST_CHECK(ReloadEntry(dest, reloaded));
        BOOST_CHECK_EQUAL(reloaded.name, "carol");
        BOOST_CHECK_EQUAL(reloaded.purpose, "send");

        BOOST_CHECK_NO_THROW(setlabel(ArgArray({EncodeDestination(dest), "erin"})));
        BOOST_CHECK(ReloadEntry(dest, reloaded));
        BOOST_CHECK_EQUAL(reloaded.name, "erin");

        BOOST_CHECK(pwalletMain->DelAddressBookName(dest));
    }
}

// A wallet file that holds an entry of a post-quantum form is read whatever the tip is, as when a node syncs
// anew after the chain has passed the gate: the entry loads under the address it was written for. A record loads
// under one key, so it does not load as an entry with no address. Below the gate the entry is not written again,
// and it can be removed.
BOOST_AUTO_TEST_CASE(a_post_quantum_entry_is_read_back_whatever_the_tip_is)
{
    grc_test::StateGuard state_guard; // the tip's height and its copy
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", V16_TEST_HEIGHT));

    // A failed check goes on to the removal at the end, so that nothing is left in the shared wallet.
    for (const CTxDestination& dest : PostQuantumDestinations()) {
        // Booked when the next block is version 16.
        g_tip_height.store(V16_TEST_HEIGHT - 1);
        BOOST_CHECK(pwalletMain->SetAddressBookName(dest, "carol"));
        BOOST_CHECK(pwalletMain->SetAddressBookPurpose(dest, "send"));

        for (const int tip : {-1, 0, V16_TEST_HEIGHT - 2, V16_TEST_HEIGHT - 1}) {
            g_tip_height.store(tip);

            CAddressBookData reloaded;
            BOOST_CHECK_MESSAGE(ReloadEntry(dest, reloaded), "tip " << tip);
            BOOST_CHECK_EQUAL(reloaded.name, "carol");
            BOOST_CHECK_EQUAL(reloaded.purpose, "send");
        }

        // Below the gate the entry keeps its label and its purpose, and neither is written again.
        g_tip_height.store(V16_TEST_HEIGHT - 2);
        BOOST_CHECK(!pwalletMain->SetAddressBookName(dest, "mallory"));
        BOOST_CHECK(!pwalletMain->SetAddressBookPurpose(dest, "receive"));

        CAddressBookData kept;
        BOOST_CHECK(ReloadEntry(dest, kept));
        BOOST_CHECK_EQUAL(kept.name, "carol");
        BOOST_CHECK_EQUAL(kept.purpose, "send");
        BOOST_CHECK_EQUAL(BookedEntry(dest).name, "carol");
        BOOST_CHECK_EQUAL(BookedEntry(dest).purpose, "send");

        // It can be removed there.
        BOOST_CHECK(pwalletMain->DelAddressBookName(dest));

        CAddressBookData removed;
        BOOST_CHECK(!ReloadEntry(dest, removed));
    }
}

// migratelabels leaves an entry that the address book does not take now for a later run, and does not count it.
// Such an entry is in the book of a node whose tip is below the gate while the chain is past it.
BOOST_AUTO_TEST_CASE(migratelabels_leaves_a_post_quantum_entry_below_the_gate)
{
    grc_test::StateGuard state_guard; // the tip's height and its copy
    const grc_test::ForcedArgGuard v16_guard("blockv16height", strprintf("%d", V16_TEST_HEIGHT));

    // Every other entry of the shared wallet is given its purpose first, so that the counts below are this case's.
    g_tip_height.store(V16_TEST_HEIGHT - 1);
    migratelabels(UniValue(UniValue::VARR));

    const CTxDestination dest = PostQuantumDestinations().front();

    // Booked at the gate with a name alone, as the graphical wallet and a send book one: its purpose is "unknown".
    BOOST_CHECK(pwalletMain->SetAddressBookName(dest, "carol"));
    BOOST_CHECK_EQUAL(BookedEntry(dest).name, "carol");
    BOOST_CHECK_EQUAL(BookedEntry(dest).purpose, "unknown");

    // The next block is the last below the gate.
    g_tip_height.store(V16_TEST_HEIGHT - 2);
    BOOST_CHECK_EQUAL(migratelabels(UniValue(UniValue::VARR))["updated"].get_int(), 0);
    BOOST_CHECK_EQUAL(BookedEntry(dest).purpose, "unknown");

    // The next block is the first of version 16.
    g_tip_height.store(V16_TEST_HEIGHT - 1);
    BOOST_CHECK_EQUAL(migratelabels(UniValue(UniValue::VARR))["updated"].get_int(), 1);
    BOOST_CHECK_EQUAL(BookedEntry(dest).purpose, "send");

    BOOST_CHECK(pwalletMain->DelAddressBookName(dest));
}

// Backward compat: a wallet that has only a legacy "name" record (no "purpose") loads with
// the label intact and the purpose defaulting to "unknown" -- no migration write required.
BOOST_AUTO_TEST_CASE(legacy_name_only_defaults_purpose_unknown)
{
    const CTxDestination dest = NewDestination();
    const std::string strAddress = EncodeDestination(dest);

    // Write only the legacy "name" record, exactly as a pre-disentanglement wallet would.
    BOOST_CHECK(CWalletDB(pwalletMain->strWalletFile).WriteName(strAddress, "legacy-label"));

    CAddressBookData reloaded;
    BOOST_REQUIRE(ReloadEntry(dest, reloaded));
    BOOST_CHECK_EQUAL(reloaded.name, "legacy-label");
    BOOST_CHECK_EQUAL(reloaded.purpose, "unknown");
}

// DelAddressBookName must erase BOTH the name and purpose records, so neither survives a
// reload (a ghost label would otherwise reappear from disk).
BOOST_AUTO_TEST_CASE(del_erases_name_and_purpose)
{
    const CTxDestination dest = NewDestination();

    BOOST_CHECK(pwalletMain->SetAddressBookName(dest, "bob"));
    BOOST_CHECK(pwalletMain->SetAddressBookPurpose(dest, "send"));

    CAddressBookData before;
    BOOST_REQUIRE(ReloadEntry(dest, before));

    BOOST_CHECK(pwalletMain->DelAddressBookName(dest));

    // Gone from memory...
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK(pwalletMain->mapAddressBook.find(dest) == pwalletMain->mapAddressBook.end());
    }

    // ...and gone from disk (both records).
    CAddressBookData after;
    BOOST_CHECK(!ReloadEntry(dest, after));
}

// The NotifyAddressBookChanged signal carries the purpose to subscribers. This pins the new
// 6-arg arity (the highest build-risk item of the disentanglement) at the wallet layer,
// without involving the Qt event loop.
BOOST_AUTO_TEST_CASE(notify_carries_purpose)
{
    const CTxDestination dest = NewDestination();

    std::string captured_label;
    std::string captured_purpose;
    ChangeType captured_status = CT_NEW;
    int calls = 0;

    auto conn = pwalletMain->NotifyAddressBookChanged.connect(
        [&](CWallet*, const CTxDestination&, const std::string& label, bool,
            const std::string& purpose, ChangeType status) {
            captured_label = label;
            captured_purpose = purpose;
            captured_status = status;
            ++calls;
        });

    // dest has no prior entry, so setting its purpose creates the mapAddressBook entry: the
    // signal must report CT_NEW (not CT_UPDATED), matching SetAddressBookName, so a GUI
    // subscriber inserts the row rather than updating one it never saw.
    pwalletMain->SetAddressBookPurpose(dest, "receive");

    conn.disconnect();

    BOOST_CHECK_EQUAL(calls, 1);
    BOOST_CHECK_EQUAL(captured_purpose, "receive");
    BOOST_CHECK(captured_status == CT_NEW);
}

// ----- Phase B: label RPC surface -----

namespace {
bool LabelsContain(const UniValue& arr, const std::string& want)
{
    for (size_t i = 0; i < arr.size(); ++i) {
        if (arr[i].get_str() == want) return true;
    }
    return false;
}
} // namespace

// setlabel on an owned address tags it "receive"; getaddressesbylabel returns it with that
// purpose; listlabels lists it; re-setlabel moves the address to the new label.
BOOST_AUTO_TEST_CASE(label_rpcs_roundtrip)
{
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));   // owned -> purpose "receive"
    const std::string addr = EncodeDestination(CTxDestination(key.GetPubKey().GetID()));

    setlabel(ArgArray({addr, "tabby"}));

    UniValue got = getaddressesbylabel(ArgArray({"tabby"}));
    BOOST_REQUIRE(got.exists(addr));
    BOOST_CHECK_EQUAL(got[addr]["purpose"].get_str(), "receive");

    BOOST_CHECK(LabelsContain(listlabels(UniValue(UniValue::VARR)), "tabby"));

    // Re-label: the address moves to "renamed"; "tabby" then has no addresses.
    setlabel(ArgArray({addr, "renamed"}));
    UniValue moved = getaddressesbylabel(ArgArray({"renamed"}));
    BOOST_CHECK(moved.exists(addr));
    BOOST_CHECK_THROW(getaddressesbylabel(ArgArray({"tabby"})), UniValue);
}

// An unknown label throws RPC_WALLET_INVALID_LABEL_NAME rather than returning an empty object.
BOOST_AUTO_TEST_CASE(getaddressesbylabel_unknown_throws)
{
    BOOST_CHECK_THROW(getaddressesbylabel(ArgArray({"no-such-label-xyz"})), UniValue);
}

// listlabels excludes the empty default label (A.6 stubs) and filters by purpose.
BOOST_AUTO_TEST_CASE(listlabels_excludes_empty_and_filters_purpose)
{
    // An empty-name stub, as GetAccountAddress / default-key init would create.
    CKey kStub;
    kStub.MakeNewKey(false);
    pwalletMain->SetAddressBookName(CTxDestination(kStub.GetPubKey().GetID()), "");

    // A non-owned (sending) address with a real label.
    CKey kSend;
    kSend.MakeNewKey(false);
    const std::string sendAddr = EncodeDestination(CTxDestination(kSend.GetPubKey().GetID()));
    setlabel(ArgArray({sendAddr, "sendlabel"}));   // not owned -> purpose "send"

    UniValue all = listlabels(UniValue(UniValue::VARR));
    BOOST_CHECK(!LabelsContain(all, ""));            // empty label never surfaces
    BOOST_CHECK(LabelsContain(all, "sendlabel"));

    // Filtering by "receive" must exclude the send-purpose label.
    UniValue recv = listlabels(ArgArray({"receive"}));
    BOOST_CHECK(!LabelsContain(recv, "sendlabel"));
}

// ----- Phase C: account RPC deprecation -----

// The account RPCs that have a label analogue keep working WITHOUT -enableaccounts: setaccount
// bridges to a label (and tags purpose), getaccount returns the label, getaddressesbyaccount
// lists the addresses. (-enableaccounts defaults off in the test fixture.)
BOOST_AUTO_TEST_CASE(account_bridge_rpcs_still_work)
{
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));   // owned -> purpose "receive"
    const CTxDestination dest = CTxDestination(key.GetPubKey().GetID());
    const std::string addr = EncodeDestination(dest);

    BOOST_CHECK_NO_THROW(setaccount(ArgArray({addr, "acct-x"})));
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[dest].name, "acct-x");
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[dest].purpose, "receive");
    }

    BOOST_CHECK_EQUAL(getaccount(ArgArray({addr})).get_str(), "acct-x");

    UniValue addrs = getaddressesbyaccount(ArgArray({"acct-x"}));
    BOOST_REQUIRE(addrs.isArray());
    bool found = false;
    for (size_t i = 0; i < addrs.size(); ++i) {
        if (addrs[i].get_str() == addr) found = true;
    }
    BOOST_CHECK(found);
}

// The account RPCs with no label analogue are hard-gated behind -enableaccounts, which is off
// by default in the fixture, so they must throw. getaccountaddress uses the lighter address
// gate; sendfrom uses the full accounting gate -- both reject before touching their params.
BOOST_AUTO_TEST_CASE(account_only_rpcs_gated_without_flag)
{
    BOOST_CHECK_THROW(getaccountaddress(ArgArray({""})), std::runtime_error);
    BOOST_CHECK_THROW(sendfrom(ArgArray({"someaccount", "dummy", "1.0"})), std::runtime_error);
}

// The received-by-label twins work WITHOUT -enableaccounts (their account twins are
// hard-gated). This case pins the gating and the JSON shape on an unfunded wallet; the
// tally semantics are covered by received_by_label_tallies_owned_outputs_only below.
BOOST_AUTO_TEST_CASE(received_by_label_rpcs_work_flag_free)
{
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));   // owned -> purpose "receive"
    const std::string addr = EncodeDestination(CTxDestination(key.GetPubKey().GetID()));
    setlabel(ArgArray({addr, "recvlabel"}));

    // The gated account twins throw without -enableaccounts; the label twins must not.
    BOOST_CHECK_THROW(getreceivedbyaccount(ArgArray({"recvlabel"})), std::runtime_error);
    BOOST_CHECK_THROW(listreceivedbyaccount(UniValue(UniValue::VARR)), std::runtime_error);

    // Empty test wallet: an existing label (and an unknown one) both tally to zero.
    BOOST_CHECK_EQUAL(getreceivedbylabel(ArgArray({"recvlabel"})).get_real(), 0.0);
    BOOST_CHECK_EQUAL(getreceivedbylabel(ArgArray({"no-such-label-xyz"})).get_real(), 0.0);

    // "*" is not a valid label name (mirrors LabelFromValue everywhere else).
    BOOST_CHECK_THROW(getreceivedbylabel(ArgArray({"*"})), UniValue);

    // includeempty=true so the unfunded label still gets a row; rows are keyed "label",
    // not "account".
    UniValue lrArgs(UniValue::VARR);
    lrArgs.push_back(UniValue(1));
    lrArgs.push_back(UniValue(true));
    UniValue rows = listreceivedbylabel(lrArgs);
    BOOST_REQUIRE(rows.isArray());
    bool found = false;
    for (size_t i = 0; i < rows.size(); ++i) {
        BOOST_CHECK(rows[i].exists("label"));
        BOOST_CHECK(!rows[i].exists("account"));
        if (rows[i]["label"].get_str() == "recvlabel") found = true;
    }
    BOOST_CHECK(found);
}

namespace {
//! Inject an unconfirmed wallet tx: mapWallet entry in the mempool state plus an actual
//! mempool entry, so GetDepthInMainChain() reports 0 (visible at minconf=0 only).
void InjectMempoolTx(const CTransaction& tx)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);
    CWalletTx wtx(pwalletMain, tx);
    wtx.SetTxState(TxStateInMempool{});
    pwalletMain->mapWallet[tx.GetHash()] = wtx;
    mempool.addUnchecked(tx.GetHash(), CTxMemPoolEntry(
        tx, /*fee=*/0, /*time=*/0, /*height=*/0,
        ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION)));
}

void RemoveMempoolTx(const CTransaction& tx)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);
    mempool.remove(tx);
    pwalletMain->mapWallet.erase(tx.GetHash());
}

//! One-output tx paying `dest`; with no vins it debits nothing, so IsFromMe() is false --
//! the shape of a payment arriving from outside the wallet.
CTransaction ExternalPaymentTx(const CTxDestination& dest, int64_t nValue)
{
    CMutableTransaction mtx;
    mtx.vout.resize(1);
    mtx.vout[0].nValue = nValue;
    mtx.vout[0].scriptPubKey.SetDestination(dest);
    return CTransaction(mtx);
}

size_t CountRowsForAddress(const UniValue& rows, const std::string& addr)
{
    size_t count = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]["address"].get_str() == addr) ++count;
    }
    return count;
}

//! Amount of the row for `addr` in listreceivedbyaddress output, or -1 if absent.
double RowAmountForAddress(const UniValue& rows, const std::string& addr)
{
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]["address"].get_str() == addr) return rows[i]["amount"].get_real();
    }
    return -1.0;
}

//! Amount of the row for `label` in listreceivedbylabel output, or 0 if the label has no row.
double LabelGroupAmount(const UniValue& rows, const std::string& label)
{
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]["label"].get_str() == label) return rows[i]["amount"].get_real();
    }
    return 0.0;
}

//! How many times `txid` appears in the txids array of the row for `addr`. One transaction
//! must contribute its hash at most once even when it pays the address through several
//! outputs -- the tally coalesces per destination.
size_t TxidCountForAddress(const UniValue& rows, const std::string& addr, const uint256& txid)
{
    size_t count = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]["address"].get_str() != addr) continue;
        const UniValue& txids = rows[i]["txids"];
        for (size_t j = 0; j < txids.size(); ++j) {
            if (txids[j].get_str() == txid.GetHex()) ++count;
        }
    }
    return count;
}

//! A two-block mock main chain so an injected wallet tx can report a real confirmation count.
//! TestingSetup selects CBaseChainParams::MAIN, so Params().IsMockableChain() is false and
//! CMerkleTx::GetBlocksToMaturity() demands nCoinbaseMaturity + 10 confirmations before a
//! coinstake counts -- a mempool tx (depth 0) can never satisfy that.
//!
//! Depth is pindexBest->nHeight - pindex->nHeight + 1, so a tx confirmed in `deep` is 151
//! blocks deep (mature) and one confirmed in `tip` is 1 block deep (immature). Pinning
//! deep->nHeight is load-bearing: maturity needs 150 - h + 1 >= 110, i.e. h <= 41.
struct MockChain
{
    CBlockIndex* saved_best;
    uint256 hash_deep;
    uint256 hash_tip;
    CBlockIndex* deep;
    CBlockIndex* tip;

    MockChain()
    {
        LOCK(cs_main);
        saved_best = pindexBest;
        hash_deep = InsecureRand256();
        hash_tip = InsecureRand256();
        // InsertBlockIndex points phashBlock at the mapBlockIndex key, so teardown is a plain
        // erase -- the index itself comes from BlockIndexPool and is never deleted.
        deep = GRC::MockBlockIndex::InsertBlockIndex(hash_deep);
        tip = GRC::MockBlockIndex::InsertBlockIndex(hash_tip);
        deep->nHeight = 0;
        tip->nHeight = nCoinbaseMaturity + 50;
        deep->pnext = tip;   // what CBlockIndex::IsInMainChain() tests
        tip->pprev = deep;
        pindexBest = tip;
    }

    ~MockChain()
    {
        LOCK(cs_main);
        pindexBest = saved_best;
        deep->pnext = nullptr;
        tip->pprev = nullptr;
        mapBlockIndex.erase(hash_deep);
        mapBlockIndex.erase(hash_tip);
    }
};

//! Inject a wallet tx confirmed in `block_hash`. Unlike InjectMempoolTx these never enter the
//! mempool, so EraseWalletTx is the matching teardown.
void InjectConfirmedTx(const CTransaction& tx, const uint256& block_hash)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);
    CWalletTx wtx(pwalletMain, tx);
    wtx.SetTxState(TxStateConfirmed{block_hash, 0});
    pwalletMain->mapWallet[tx.GetHash()] = wtx;
}

void EraseWalletTx(const CTransaction& tx)
{
    LOCK2(cs_main, pwalletMain->cs_wallet);
    pwalletMain->mapWallet.erase(tx.GetHash());
}

//! The script CreateCoinStake emits: a bare public key, even when the staked UTXO was P2PKH.
//! getreceivedbyaddress used to compare raw scriptPubKeys against a P2PKH script it built
//! itself, so it could never match one of these.
CScript P2PK(const CKey& key)
{
    CScript script;
    script << key.GetPubKey() << OP_CHECKSIG;
    return script;
}

CScript P2PKH(const CTxDestination& dest)
{
    CScript script;
    script.SetDestination(dest);
    return script;
}

//! A coinstake as CTransaction::IsCoinStake() defines it: a non-null prevout, an empty vout[0]
//! marker, and at least two outputs.
CTransaction MakeCoinstake(const COutPoint& stake_in, const std::vector<CTxOut>& outs)
{
    CMutableTransaction mtx;
    mtx.vin.resize(1);
    mtx.vin[0].prevout = stake_in;

    CTxOut empty;
    empty.SetEmpty();
    mtx.vout.push_back(empty);
    for (auto const& out : outs) {
        mtx.vout.push_back(out);
    }

    CTransaction tx(mtx);
    assert(tx.IsCoinStake());
    return tx;
}

//! One-output tx paying `dest` P2PKH with no vins, so IsFromMe() is false -- a payment
//! arriving from outside the wallet, but confirmed rather than in the mempool.
CTransaction ConfirmedFundingTx(const CTxDestination& dest, int64_t nValue)
{
    CMutableTransaction mtx;
    mtx.vout.resize(1);
    mtx.vout[0].nValue = nValue;
    mtx.vout[0].scriptPubKey.SetDestination(dest);
    return CTransaction(mtx);
}

//! An owned key plus its destination and encoded address.
struct OwnedKey
{
    CKey key;
    CTxDestination dest;
    std::string addr;

    OwnedKey()
    {
        key.MakeNewKey(false);
        BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));
        dest = CTxDestination(key.GetPubKey().GetID());
        addr = EncodeDestination(dest);
    }
};

double ReceivedByAddress(const std::string& addr, int nMinDepth)
{
    UniValue args(UniValue::VARR);
    args.push_back(addr);
    args.push_back(UniValue(nMinDepth));
    return getreceivedbyaddress(args).get_real();
}
} // namespace

// The label tally counts only outputs the wallet owns (a labeled send-to address that
// receives coins must NOT be counted), honors minconf, and listreceivedbylabel rows carry
// the "label" key LAST (Bitcoin's serialized order: amount, confirmations, label).
BOOST_AUTO_TEST_CASE(received_by_label_tallies_owned_outputs_only)
{
    // Owned, labeled address -> its output is tallied.
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));
    const CTxDestination dest = CTxDestination(key.GetPubKey().GetID());
    setlabel(ArgArray({EncodeDestination(dest), "fundedlabel"}));

    // Non-owned, labeled (purpose "send") address paid by the SAME tx -> never tallied.
    const CTxDestination otherDest = NewDestination();   // key not added to the wallet
    setlabel(ArgArray({EncodeDestination(otherDest), "othersfunds"}));

    // One unconfirmed wallet tx paying both. The fixture has no chain, so depth comes from
    // the global mempool (a wtx in neither reports depth -1); visible only at minconf=0.
    CMutableTransaction mtx;
    mtx.vout.resize(2);
    mtx.vout[0].nValue = 5 * COIN;
    mtx.vout[0].scriptPubKey.SetDestination(dest);
    mtx.vout[1].nValue = 7 * COIN;
    mtx.vout[1].scriptPubKey.SetDestination(otherDest);
    CTransaction tx(mtx);
    InjectMempoolTx(tx);

    UniValue grArgs(UniValue::VARR);
    grArgs.push_back("fundedlabel");
    grArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(getreceivedbylabel(grArgs).get_real(), 5.0);

    // The default minconf=1 must not see the unconfirmed tx.
    BOOST_CHECK_EQUAL(getreceivedbylabel(ArgArray({"fundedlabel"})).get_real(), 0.0);

    // The non-owned address's 7-coin output must not be attributed to its label.
    UniValue goArgs(UniValue::VARR);
    goArgs.push_back("othersfunds");
    goArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(getreceivedbylabel(goArgs).get_real(), 0.0);

    // listreceivedbylabel agrees with getreceivedbylabel on both labels, and every row ends
    // with the "label" key.
    UniValue lrArgs(UniValue::VARR);
    lrArgs.push_back(UniValue(0));
    lrArgs.push_back(UniValue(true));
    UniValue rows = listreceivedbylabel(lrArgs);
    BOOST_REQUIRE(rows.isArray());
    double funded = -1.0;
    double others = -1.0;
    for (size_t i = 0; i < rows.size(); ++i) {
        BOOST_CHECK_EQUAL(rows[i].getKeys().back(), "label");
        if (rows[i]["label"].get_str() == "fundedlabel") funded = rows[i]["amount"].get_real();
        if (rows[i]["label"].get_str() == "othersfunds") others = rows[i]["amount"].get_real();
    }
    BOOST_CHECK_EQUAL(funded, 5.0);
    BOOST_CHECK_EQUAL(others, 0.0);

    // Remove the injected tx so later cases (and suites) see the wallet they expect.
    RemoveMempoolTx(tx);
}

// Regression for the reported bug: a wallet-owned address with NO address book entry that
// received an external payment must appear in listreceivedbyaddress (with account ""), and
// its amount must roll into the listreceivedbylabel "" group. Before the fix such an address
// was invisible until the user set a label on it.
BOOST_AUTO_TEST_CASE(listreceived_shows_unbooked_address_with_external_receipt)
{
    UniValue byAddrArgs(UniValue::VARR);
    byAddrArgs.push_back(UniValue(0));
    UniValue byLabelArgs(UniValue::VARR);
    byLabelArgs.push_back(UniValue(0));
    byLabelArgs.push_back(UniValue(true));

    const double defaultGroupBefore = LabelGroupAmount(listreceivedbylabel(byLabelArgs), "");

    // Owned key, deliberately NOT added to the address book.
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));
    const CTxDestination dest = CTxDestination(key.GetPubKey().GetID());
    const std::string addr = EncodeDestination(dest);
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook.count(dest), 0u);
    }

    CTransaction tx = ExternalPaymentTx(dest, 9 * COIN);
    InjectMempoolTx(tx);

    UniValue rows = listreceivedbyaddress(byAddrArgs);
    BOOST_REQUIRE(rows.isArray());
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addr), 1u);
    BOOST_CHECK_EQUAL(RowAmountForAddress(rows, addr), 9.0);
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]["address"].get_str() == addr) {
            BOOST_CHECK_EQUAL(rows[i]["account"].get_str(), "");
        }
    }

    // The listed amount agrees with getreceivedbyaddress (P2PKH receipt).
    UniValue grArgs(UniValue::VARR);
    grArgs.push_back(addr);
    grArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(getreceivedbyaddress(grArgs).get_real(), 9.0);

    // The grouped variant counts the unbooked receipt under the default "" label.
    const double defaultGroupAfter = LabelGroupAmount(listreceivedbylabel(byLabelArgs), "");
    BOOST_CHECK_EQUAL(defaultGroupAfter, defaultGroupBefore + 9.0);

    RemoveMempoolTx(tx);
}

// getreceivedbylabel "" answers the same question as the "" row of listreceivedbylabel, and
// must give the same number. It did not: the twin tallied booked addresses only, so an
// unbooked address with an external receipt counted in the group and not in the twin. The
// account twin getreceivedbyaccount "" shares this code path exactly (it is gated behind
// -enableaccounts, off in this fixture, so it cannot be driven from here).
//
// This is also the drift guard for the two separate walks: ListReceived accumulates the
// qualifying-unbooked set inline while the twins call GetQualifyingUnbookedAddresses, so
// nothing but this assertion keeps the two definitions of "qualifying" together.
BOOST_AUTO_TEST_CASE(getreceivedby_default_label_matches_grouped_row)
{
    UniValue byLabelArgs(UniValue::VARR);
    byLabelArgs.push_back(UniValue(0));
    byLabelArgs.push_back(UniValue(true));

    UniValue twinArgs(UniValue::VARR);
    twinArgs.push_back("");
    twinArgs.push_back(UniValue(0));

    const double groupBefore = LabelGroupAmount(listreceivedbylabel(byLabelArgs), "");
    BOOST_CHECK_EQUAL(getreceivedbylabel(twinArgs).get_real(), groupBefore);

    // Owned key, deliberately NOT added to the address book, paid from outside the wallet.
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));
    const CTxDestination dest = CTxDestination(key.GetPubKey().GetID());
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook.count(dest), 0u);
    }

    CTransaction tx = ExternalPaymentTx(dest, 7 * COIN);
    InjectMempoolTx(tx);

    // The group moves, as listreceived_shows_unbooked_address_with_external_receipt pins.
    const double groupAfter = LabelGroupAmount(listreceivedbylabel(byLabelArgs), "");
    BOOST_CHECK_EQUAL(groupAfter, groupBefore + 7.0);

    // ... and now so does the twin. Without the unbooked rollup this stays at groupBefore,
    // which is what makes the assertion discriminate rather than restate the line above.
    BOOST_CHECK_EQUAL(getreceivedbylabel(twinArgs).get_real(), groupAfter);

    RemoveMempoolTx(tx);
}

// migratelabels books the same set: an owned address with no address-book entry that was paid
// at least once from outside the wallet is added under "" with purpose "receive", while one
// that only ever received change is left alone. Booking is what makes the default-label views
// agree by construction -- afterwards GetAccountAddresses("") returns the address, so the twin
// and the grouped row read one address set instead of arriving at it two ways.
BOOST_AUTO_TEST_CASE(migratelabels_books_unbooked_external_receipts)
{
    // E: unbooked, paid from outside the wallet.
    CKey keyE;
    keyE.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(keyE)));
    const CTxDestination destE = CTxDestination(keyE.GetPubKey().GetID());

    // F: unbooked, receives only change from the wallet's own spend.
    CKey keyF;
    keyF.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(keyF)));
    const CTxDestination destF = CTxDestination(keyF.GetPubKey().GetID());

    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook.count(destE), 0u);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook.count(destF), 0u);
    }

    CTransaction txE = ExternalPaymentTx(destE, 3 * COIN);
    InjectMempoolTx(txE);

    // The wallet spends E's output paying F, so F's receipt is change (GetDebit only reads the
    // prevout from mapWallet and IsMine on it, so no signature is needed).
    CMutableTransaction mtxF;
    mtxF.vin.resize(1);
    mtxF.vin[0].prevout = COutPoint(txE.GetHash(), 0);
    mtxF.vout.resize(1);
    mtxF.vout[0].nValue = 1 * COIN;
    mtxF.vout[0].scriptPubKey.SetDestination(destF);
    CTransaction txF(mtxF);
    InjectMempoolTx(txF);

    const UniValue res = migratelabels(UniValue(UniValue::VARR));
    BOOST_CHECK(res["booked"].get_int() >= 1);

    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook.count(destE), 1u);
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[destE].name, "");
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[destE].purpose, "receive");

        // Change-only: still invisible to the grouped view, so still not booked.
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook.count(destF), 0u);
    }

    // Safe to run repeatedly: nothing qualifying is left unbooked.
    BOOST_CHECK_EQUAL(migratelabels(UniValue(UniValue::VARR))["booked"].get_int(), 0);

    RemoveMempoolTx(txF);
    RemoveMempoolTx(txE);
}

// An unbooked owned address that only ever received change from the wallet's own spend stays
// hidden (it is what CWallet::IsChange means by change); one external receipt then surfaces
// it with its FULL tally, change included. Also pins the booked-address skip of the new
// emission loop: the booked address A must appear exactly once (no duplicate row from the
// mapTally pass) and its externally received amount must stay under its own label rather
// than leak into the "" group.
BOOST_AUTO_TEST_CASE(listreceived_hides_pure_change_until_external_receipt)
{
    UniValue byAddrArgs(UniValue::VARR);
    byAddrArgs.push_back(UniValue(0));
    UniValue byLabelArgs(UniValue::VARR);
    byLabelArgs.push_back(UniValue(0));
    byLabelArgs.push_back(UniValue(true));

    const double defaultGroupBefore = LabelGroupAmount(listreceivedbylabel(byLabelArgs), "");

    // A: owned AND labeled (booked). Receives externally, so its tally is flagged external --
    // exactly the shape that would double-emit if the new loop's booked-skip were missing.
    CKey keyA;
    keyA.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(keyA)));
    const CTxDestination destA = CTxDestination(keyA.GetPubKey().GetID());
    const std::string addrA = EncodeDestination(destA);
    setlabel(ArgArray({addrA, "changetest-ext"}));

    // C: owned, unbooked.
    CKey keyC;
    keyC.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(keyC)));
    const CTxDestination destC = CTxDestination(keyC.GetPubKey().GetID());
    const std::string addrC = EncodeDestination(destC);

    // tx1: external payment to A.
    CTransaction tx1 = ExternalPaymentTx(destA, 10 * COIN);
    InjectMempoolTx(tx1);

    // tx2: the wallet spends tx1's output, paying C -- C's receipt is change. GetDebit only
    // reads the prevout from mapWallet and IsMine on it, so no signature is needed.
    CMutableTransaction mtx2;
    mtx2.vin.resize(1);
    mtx2.vin[0].prevout = COutPoint(tx1.GetHash(), 0);
    mtx2.vout.resize(1);
    mtx2.vout[0].nValue = 4 * COIN;
    mtx2.vout[0].scriptPubKey.SetDestination(destC);
    CTransaction tx2(mtx2);
    InjectMempoolTx(tx2);

    UniValue rows = listreceivedbyaddress(byAddrArgs);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrC), 0u);   // pure change: hidden
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrA), 1u);   // booked: exactly once

    // tx3: external payment to C -- C now qualifies and shows its full tally (change 4 + 6).
    CTransaction tx3 = ExternalPaymentTx(destC, 6 * COIN);
    InjectMempoolTx(tx3);

    rows = listreceivedbyaddress(byAddrArgs);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrC), 1u);
    BOOST_CHECK_EQUAL(RowAmountForAddress(rows, addrC), 10.0);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrA), 1u);   // still exactly once
    BOOST_CHECK_EQUAL(RowAmountForAddress(rows, addrA), 10.0);

    // Full tally agrees with getreceivedbyaddress.
    UniValue grArgs(UniValue::VARR);
    grArgs.push_back(addrC);
    grArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(getreceivedbyaddress(grArgs).get_real(), 10.0);

    // Grouped: only C's tally lands in ""; A's external receipt stays under its own label.
    UniValue labelRows = listreceivedbylabel(byLabelArgs);
    BOOST_CHECK_EQUAL(LabelGroupAmount(labelRows, ""), defaultGroupBefore + 10.0);
    BOOST_CHECK_EQUAL(LabelGroupAmount(labelRows, "changetest-ext"), 10.0);

    RemoveMempoolTx(tx3);
    RemoveMempoolTx(tx2);
    RemoveMempoolTx(tx1);
}

// includeempty must not dump the keypool: an owned, unbooked key with no receipts stays
// absent even with includeempty=true, while a booked empty address still needs
// includeempty=true to get a row (unchanged behavior).
BOOST_AUTO_TEST_CASE(listreceived_includeempty_ignores_unbooked_keys_without_receipts)
{
    // Owned, unbooked, no receipts.
    CKey keyD;
    keyD.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(keyD)));
    const std::string addrD = EncodeDestination(CTxDestination(keyD.GetPubKey().GetID()));

    // Owned, booked, no receipts.
    CKey keyE;
    keyE.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(keyE)));
    const std::string addrE = EncodeDestination(CTxDestination(keyE.GetPubKey().GetID()));
    setlabel(ArgArray({addrE, "emptylabel"}));

    UniValue withEmpty(UniValue::VARR);
    withEmpty.push_back(UniValue(0));
    withEmpty.push_back(UniValue(true));
    UniValue rows = listreceivedbyaddress(withEmpty);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrD), 0u);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrE), 1u);

    UniValue withoutEmpty(UniValue::VARR);
    withoutEmpty.push_back(UniValue(0));
    rows = listreceivedbyaddress(withoutEmpty);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, addrE), 0u);
}

// Issue #3189. A coinstake this wallet staked returns the staked principal AND mints the
// reward, so its split outputs must be counted net of the principal -- crediting them at face
// value would report coins we already owned as income. Also pins the P2PK regression: the old
// raw-scriptPubKey match in getreceivedbyaddress could never see a coinstake output.
BOOST_AUTO_TEST_CASE(coinstake_tally_nets_the_staked_principal)
{
    MockChain chain;
    OwnedKey k;

    // 100 GRC arrives from outside, P2PKH.
    CTransaction funding = ConfirmedFundingTx(k.dest, 100 * COIN);
    InjectConfirmedTx(funding, chain.hash_deep);

    // We stake it. The 110 across the two split outputs is principal 100 + reward 10, and both
    // carry vout[1]'s script (P2PK), which is how a split is told from a sidestake.
    CTransaction coinstake = MakeCoinstake(
        COutPoint(funding.GetHash(), 0),
        {CTxOut(60 * COIN, P2PK(k.key)), CTxOut(50 * COIN, P2PK(k.key))});
    InjectConfirmedTx(coinstake, chain.hash_deep);

    // 100 funding + 10 net reward. Face-value counting would say 210; the pre-fix code, which
    // skipped coinstakes AND could not match a P2PK script, said 100.
    BOOST_CHECK_EQUAL(ReceivedByAddress(k.addr, 0), 110.0);

    // listreceivedbyaddress agrees, on a single row.
    UniValue byAddrArgs(UniValue::VARR);
    byAddrArgs.push_back(UniValue(0));
    UniValue rows = listreceivedbyaddress(byAddrArgs);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, k.addr), 1u);
    BOOST_CHECK_EQUAL(RowAmountForAddress(rows, k.addr), 110.0);

    EraseWalletTx(coinstake);
    EraseWalletTx(funding);
}

// A voluntary sidestake back to the staking address is built with SetDestination (P2PKH) while
// the coinstake output is P2PK, so SplitCoinStakeOutput's script-equality self-sidestake guard
// never fires and one coinstake pays the same destination through two different scripts. Both
// extract to the same CKeyID, so the tally must coalesce them onto one row -- and contribute
// the transaction's txid exactly once.
BOOST_AUTO_TEST_CASE(coinstake_self_sidestake_coalesces_onto_one_row)
{
    MockChain chain;
    OwnedKey k;

    CTransaction funding = ConfirmedFundingTx(k.dest, 55 * COIN);
    InjectConfirmedTx(funding, chain.hash_deep);

    // Split output 60 (principal 55 + reward 5) plus a 5 GRC sidestake back to ourselves.
    CTransaction coinstake = MakeCoinstake(
        COutPoint(funding.GetHash(), 0),
        {CTxOut(60 * COIN, P2PK(k.key)), CTxOut(5 * COIN, P2PKH(k.dest))});
    InjectConfirmedTx(coinstake, chain.hash_deep);

    // 55 funding + (60 - 55) net reward + 5 sidestake.
    BOOST_CHECK_EQUAL(ReceivedByAddress(k.addr, 0), 65.0);

    UniValue byAddrArgs(UniValue::VARR);
    byAddrArgs.push_back(UniValue(0));
    UniValue rows = listreceivedbyaddress(byAddrArgs);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, k.addr), 1u);
    BOOST_CHECK_EQUAL(RowAmountForAddress(rows, k.addr), 65.0);
    BOOST_CHECK_EQUAL(TxidCountForAddress(rows, k.addr, coinstake.GetHash()), 1u);

    EraseWalletTx(coinstake);
    EraseWalletTx(funding);
}

// The receipts issue #3189 is really about: a sidestake or MRC payout paid to us from a
// coinstake somebody ELSE staked. Nothing is netted -- we supplied no principal -- so the
// output counts at face value. Minted value is never change, so the address gets a row even
// with no address book entry.
BOOST_AUTO_TEST_CASE(coinstake_sidestake_from_foreign_staker_is_counted)
{
    MockChain chain;

    UniValue byAddrArgs(UniValue::VARR);
    byAddrArgs.push_back(UniValue(0));
    UniValue byLabelArgs(UniValue::VARR);
    byLabelArgs.push_back(UniValue(0));
    byLabelArgs.push_back(UniValue(true));

    const double defaultGroupBefore = LabelGroupAmount(listreceivedbylabel(byLabelArgs), "");

    // Owned, deliberately NOT added to the address book.
    OwnedKey s;
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook.count(s.dest), 0u);
    }

    // A stranger's key funds and receives the stake; the prevout is not in our wallet.
    CKey foreign_key;
    foreign_key.MakeNewKey(false);

    CTransaction coinstake = MakeCoinstake(
        COutPoint(InsecureRand256(), 0),
        {CTxOut(100 * COIN, P2PK(foreign_key)), CTxOut(5 * COIN, P2PKH(s.dest))});
    InjectConfirmedTx(coinstake, chain.hash_deep);

    BOOST_CHECK_EQUAL(ReceivedByAddress(s.addr, 0), 5.0);

    UniValue rows = listreceivedbyaddress(byAddrArgs);
    BOOST_CHECK_EQUAL(CountRowsForAddress(rows, s.addr), 1u);
    BOOST_CHECK_EQUAL(RowAmountForAddress(rows, s.addr), 5.0);
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i]["address"].get_str() == s.addr) {
            BOOST_CHECK_EQUAL(rows[i]["account"].get_str(), "");
        }
    }

    BOOST_CHECK_EQUAL(LabelGroupAmount(listreceivedbylabel(byLabelArgs), ""),
                      defaultGroupBefore + 5.0);

    EraseWalletTx(coinstake);
}

// CWallet::GetDebit resolves the staked input through mapWallet, so a wallet restored without
// a full rescan (or a key imported after the fact) reports a principal of 0 while still owning
// vout[1]. Netting against 0 would book the WHOLE staked principal as income, which is worse
// than the bug being fixed -- so the split group is dropped instead. Receipts in the same
// transaction that need no netting still count.
BOOST_AUTO_TEST_CASE(coinstake_omits_reward_when_the_staked_input_is_unknown)
{
    MockChain chain;
    OwnedKey k;

    // Same shape as the self-sidestake case, but the funding transaction is never added to
    // mapWallet, so GetDebit() is 0.
    CTransaction coinstake = MakeCoinstake(
        COutPoint(InsecureRand256(), 0),
        {CTxOut(110 * COIN, P2PK(k.key)), CTxOut(5 * COIN, P2PKH(k.dest))});
    InjectConfirmedTx(coinstake, chain.hash_deep);

    // Only the sidestake: the 110 split group is omitted, not credited at face value.
    BOOST_CHECK_EQUAL(ReceivedByAddress(k.addr, 0), 5.0);

    EraseWalletTx(coinstake);
}

// Generated value counts only once mature, the rule GetAccountBalance and AvailableCoins
// already apply -- a receivedby* total must not include coins getbalance refuses to count.
// The pinned quantity is the +10 reward delta: the ordinary funding receipt is not generated,
// so GetBlocksToMaturity() returns 0 for it and the maturity gate never touches it.
BOOST_AUTO_TEST_CASE(immature_coinstake_is_not_tallied)
{
    MockChain chain;
    OwnedKey k;

    CTransaction funding = ConfirmedFundingTx(k.dest, 100 * COIN);
    InjectConfirmedTx(funding, chain.hash_deep);

    CTransaction coinstake = MakeCoinstake(
        COutPoint(funding.GetHash(), 0),
        {CTxOut(60 * COIN, P2PK(k.key)), CTxOut(50 * COIN, P2PK(k.key))});

    // Confirmed in the tip: 1 block deep, so 109 blocks short of maturity.
    InjectConfirmedTx(coinstake, chain.hash_tip);
    BOOST_CHECK_EQUAL(ReceivedByAddress(k.addr, 0), 100.0);

    // Same coinstake, now buried deep enough to have matured.
    InjectConfirmedTx(coinstake, chain.hash_deep);
    BOOST_CHECK_EQUAL(ReceivedByAddress(k.addr, 0), 110.0);

    EraseWalletTx(coinstake);
    EraseWalletTx(funding);
}

// All six RPCs run off the one shared helper, so the address, label and account views of the
// same coinstake receipt must agree.
BOOST_AUTO_TEST_CASE(coinstake_label_and_account_tallies_agree_with_address)
{
    MockChain chain;
    OwnedKey k;
    setlabel(ArgArray({k.addr, "stakelabel"}));

    CTransaction funding = ConfirmedFundingTx(k.dest, 100 * COIN);
    InjectConfirmedTx(funding, chain.hash_deep);

    CTransaction coinstake = MakeCoinstake(
        COutPoint(funding.GetHash(), 0),
        {CTxOut(60 * COIN, P2PK(k.key)), CTxOut(50 * COIN, P2PK(k.key))});
    InjectConfirmedTx(coinstake, chain.hash_deep);

    const double byAddress = ReceivedByAddress(k.addr, 0);
    BOOST_CHECK_EQUAL(byAddress, 110.0);

    UniValue glArgs(UniValue::VARR);
    glArgs.push_back("stakelabel");
    glArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(getreceivedbylabel(glArgs).get_real(), byAddress);

    UniValue byLabelArgs(UniValue::VARR);
    byLabelArgs.push_back(UniValue(0));
    byLabelArgs.push_back(UniValue(true));
    BOOST_CHECK_EQUAL(LabelGroupAmount(listreceivedbylabel(byLabelArgs), "stakelabel"), byAddress);

    EraseWalletTx(coinstake);
    EraseWalletTx(funding);
}

// The shared helper walks vout from index 1 for coinstakes (vout[0] is the empty marker) and
// from 0 for everything else. This pins the ordinary case: a single-output payment lives at
// vout[0], so a from-1 loop bound would silently zero every plain receipt.
BOOST_AUTO_TEST_CASE(plain_receipt_at_vout0_still_counts)
{
    MockChain chain;
    OwnedKey k;
    setlabel(ArgArray({k.addr, "vout0label"}));

    CTransaction funding = ConfirmedFundingTx(k.dest, 7 * COIN);
    BOOST_REQUIRE(!funding.IsCoinStake());
    InjectConfirmedTx(funding, chain.hash_deep);

    BOOST_CHECK_EQUAL(ReceivedByAddress(k.addr, 0), 7.0);

    UniValue glArgs(UniValue::VARR);
    glArgs.push_back("vout0label");
    glArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(getreceivedbylabel(glArgs).get_real(), 7.0);

    UniValue byAddrArgs(UniValue::VARR);
    byAddrArgs.push_back(UniValue(0));
    BOOST_CHECK_EQUAL(RowAmountForAddress(listreceivedbyaddress(byAddrArgs), k.addr), 7.0);

    EraseWalletTx(funding);
}

// migratelabels backfills purpose on entries that loaded as "unknown" (owned -> "receive"),
// reports a non-zero updated count, and is idempotent (a second run updates nothing).
BOOST_AUTO_TEST_CASE(migratelabels_backfills_purpose)
{
    CKey key;
    key.MakeNewKey(false);
    BOOST_REQUIRE(WITH_LOCK(pwalletMain->cs_wallet, return pwalletMain->AddKey(key)));   // owned -> should become "receive"
    const CTxDestination dest = CTxDestination(key.GetPubKey().GetID());

    // Simulate a pre-label entry: a name with the default "unknown" purpose.
    pwalletMain->SetAddressBookName(dest, "legacy-acct");
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_REQUIRE_EQUAL(pwalletMain->mapAddressBook[dest].purpose, "unknown");
    }

    UniValue res = migratelabels(UniValue(UniValue::VARR));
    BOOST_CHECK(res["updated"].get_int() >= 1);
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[dest].purpose, "receive");
    }

    // Idempotent: the first run backfills EVERY "unknown" entry in the (shared) wallet, so a
    // second back-to-back run must find nothing left to do and report updated == 0. Asserting
    // the count -- not just the target's purpose -- is what actually catches a non-idempotent
    // implementation (e.g. one that re-tagged already-classified entries).
    UniValue res2 = migratelabels(UniValue(UniValue::VARR));
    BOOST_CHECK_EQUAL(res2["updated"].get_int(), 0);
    {
        LOCK(pwalletMain->cs_wallet);
        BOOST_CHECK_EQUAL(pwalletMain->mapAddressBook[dest].purpose, "receive");
    }
}

BOOST_AUTO_TEST_SUITE_END()
