// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <consensus/sigsection.h>
#include <crypto/sha256.h>
#include <gridcoin/beacon.h>
#include <gridcoin/contract/contract.h>
#include <gridcoin/cpid.h>
#include <hash.h>
#include <htlc.h>
#include <key.h>
#include <primitives/transaction.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <serialize.h>
#include <sigscheme.h>
#include <streams.h>
#include <version.h>

#include <boost/test/unit_test.hpp>

#include <atomic>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace {

using sigscheme::Algorithm;
using sigscheme::Role;

using Bytes = std::vector<unsigned char>;

const sigscheme::NetworkName NETWORK = {0xfa, 0xbf, 0xb5, 0xda};
const sigscheme::NetworkName OTHER_NETWORK = {0xcd, 0xf2, 0xc0, 0xef};

//! The first height at which the post-quantum algorithms are active in the schedules below.
const int GATE = 100;

//! No flag of the script engine bears on these cases.
const unsigned int NO_FLAGS = 0;

sigscheme::Dispatcher MakeDispatcher(const sigscheme::NetworkName& network)
{
    std::optional<sigscheme::Dispatcher> dispatcher = sigscheme::Dispatcher::Create(network, {
        {Algorithm::ECDSA_SECP256K1, 0, Role::OWN | Role::STAKE | Role::SCRAPER, &sigscheme::EcdsaSecp256k1Handler()},
        {Algorithm::SLH_DSA_SHA2_128S, GATE, Role::OWN, &sigscheme::SlhDsaSha2_128sHandler()},
        {Algorithm::ML_DSA_44, GATE, Role::STAKE | Role::SCRAPER, &sigscheme::MlDsa44Handler()},
    });

    BOOST_REQUIRE(dispatcher.has_value());

    return *dispatcher;
}

const sigscheme::Dispatcher& Schemes()
{
    static const sigscheme::Dispatcher dispatcher = MakeDispatcher(NETWORK);

    return dispatcher;
}

Bytes Filled(const size_t size, const unsigned char first)
{
    Bytes bytes(size);

    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<unsigned char>(first + i);
    }

    return bytes;
}

//! A key pair of an algorithm, made from a seed of one repeated byte, with its identifier.
struct TestKey
{
    Algorithm algorithm;
    sigscheme::SecretBytes secret;
    Bytes pub;
    uint256 id;

    TestKey(const Algorithm algorithm_in, const unsigned char seed_byte, const sigscheme::NetworkName& network = NETWORK)
        : algorithm(algorithm_in)
    {
        const Bytes seed(sigscheme::GetForm(algorithm).seed_size, seed_byte);

        BOOST_REQUIRE(sigscheme::MakeKey(algorithm, seed, secret, pub));

        const std::optional<uint256> key_id = sigscheme::KeyIdentifier(network, algorithm, pub);

        BOOST_REQUIRE(key_id.has_value());

        id = *key_id;
    }
};

//! Three owner keys, a fourth that owns nothing in most cases, and a lattice key. Made once: making a
//! hash-based key takes a while.
struct Keys
{
    TestKey a{Algorithm::SLH_DSA_SHA2_128S, 0x11};
    TestKey b{Algorithm::SLH_DSA_SHA2_128S, 0x22};
    TestKey c{Algorithm::SLH_DSA_SHA2_128S, 0x33};
    TestKey d{Algorithm::SLH_DSA_SHA2_128S, 0x44};
    TestKey lattice{Algorithm::ML_DSA_44, 0x55};
};

const Keys& TestKeys()
{
    static const Keys keys;

    return keys;
}

const uint256 NO_STAKER;

TxShownAddress ShowTwoPart(const uint256& owner_key_id, const uint256& staker_part = NO_STAKER)
{
    TxShownTwoPartAddress shown;
    shown.owner_key_id = owner_key_id;
    shown.staker_part = staker_part;

    return TxShownAddress(shown);
}

TxShownAddress ShowScript(const CScript& script, std::vector<Bytes> arguments = {})
{
    TxShownScriptAddress shown;
    shown.script = script;
    shown.arguments = std::move(arguments);

    return TxShownAddress(shown);
}

CTxOut TwoPartCoin(const uint256& owner_key_id, const uint256& staker_part = NO_STAKER, const CAmount amount = 10 * COIN,
                   const sigscheme::NetworkName& network = NETWORK)
{
    const TwoPartAddressHash hash(network, owner_key_id, staker_part);

    return CTxOut(amount, CScript() << OP_1 << Bytes(hash.begin(), hash.end()));
}

CTxOut ScriptCoin(const CScript& script, const CAmount amount = 10 * COIN)
{
    const ScriptAddressHash hash(NETWORK, script);

    return CTxOut(amount, CScript() << OP_2 << Bytes(hash.begin(), hash.end()));
}

CTxOut OldCoin(const CAmount amount = 10 * COIN)
{
    return CTxOut(amount, CScript() << OP_DUP << OP_HASH160 << Filled(20, 1) << OP_EQUALVERIFY << OP_CHECKSIG);
}

//! An entry of a key for the positions given, with a signature of the right length that is no
//! signature: CheckInputs() judges everything but the signatures.
TxSignatureEntry Entry(const TestKey& key, std::vector<uint32_t> inputs)
{
    TxSignatureEntry entry;
    entry.algorithm = key.algorithm;
    entry.public_key = key.pub;
    entry.inputs = std::move(inputs);
    entry.signature.assign(sigscheme::GetForm(key.algorithm).signature_size, 0x5a);

    return entry;
}

//! A transaction and the coins it spends.
struct Spend
{
    CMutableTransaction tx;
    std::vector<CTxOut> coins;

    //! A version 3 transaction with one input for each coin, one output and an empty section.
    explicit Spend(std::vector<CTxOut> coins_in) : coins(std::move(coins_in))
    {
        tx.nVersion = 3;
        tx.nTime = 1798500000;

        for (size_t i = 0; i < coins.size(); ++i) {
            tx.vin.emplace_back(uint256(Filled(32, static_cast<unsigned char>(i + 1))), static_cast<unsigned int>(i));
        }

        tx.vout.emplace_back(COIN, CScript() << OP_1 << Filled(32, 9));
        tx.sig_section.emplace();
    }

    Spend& Show(TxShownAddress address)
    {
        tx.sig_section->addresses.push_back(std::move(address));

        return *this;
    }

    //! Add entries, then put all of them in the order the rules ask for.
    Spend& Sign(std::vector<TxSignatureEntry> entries)
    {
        for (TxSignatureEntry& entry : entries) {
            tx.sig_section->entries.push_back(std::move(entry));
        }

        std::sort(tx.sig_section->entries.begin(), tx.sig_section->entries.end(),
                  [](const TxSignatureEntry& x, const TxSignatureEntry& y) {
                      return x.algorithm != y.algorithm ? x.algorithm < y.algorithm : x.public_key < y.public_key;
                  });

        return *this;
    }
};

//! What CheckInputs() says of a spend at the gate: an empty string where it passes, and otherwise the
//! word for the rule that failed.
std::string Refusal(const Spend& spend, const int height = GATE, const sigscheme::Dispatcher& schemes = Schemes(),
                    const unsigned int script_flags = NO_FLAGS)
{
    const CTransaction tx(spend.tx);
    sigsection::InputsResult result;
    std::string reason;

    if (sigsection::CheckInputs(tx, spend.coins, height, script_flags, schemes, result, reason)) {
        BOOST_CHECK(reason.empty());
        BOOST_CHECK_EQUAL(result.new_form.size(), tx.vin.size());

        return "";
    }

    BOOST_CHECK(!reason.empty());

    return reason;
}

//! A spend of one coin at the two-part address of key a, with a's entry.
Spend OneTwoPartSpend()
{
    const Keys& keys = TestKeys();

    return Spend({TwoPartCoin(keys.a.id)}).Show(ShowTwoPart(keys.a.id)).Sign({Entry(keys.a, {0})});
}

//! The script "m <id>...<id> n OP_CHECKMULTISIG" over key identifiers. A number above 16 has no
//! opcode and is pushed as one byte.
CScript MultisigScript(const int required, const std::vector<uint256>& key_ids)
{
    const auto number = [](CScript& script, const int n) {
        if (n <= 16) {
            script << CScript::EncodeOP_N(n);
        } else {
            script << Bytes{static_cast<unsigned char>(n)};
        }
    };

    CScript script;
    number(script, required);

    for (const uint256& key_id : key_ids) {
        script << Bytes(key_id.begin(), key_id.end());
    }

    number(script, static_cast<int>(key_ids.size()));
    script << OP_CHECKMULTISIG;

    return script;
}

Bytes IdBytes(const uint256& key_id)
{
    return Bytes(key_id.begin(), key_id.end());
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(consensus_sigsection_tests)

// A coin at a two-part address is spent by an input with an empty script, an address shown that
// hashes to the coin's 32 bytes, and one entry of the owner's key that lists the input.
BOOST_AUTO_TEST_CASE(a_two_part_coin_is_spent_by_its_owners_entry)
{
    const Keys& keys = TestKeys();
    const Spend spend = OneTwoPartSpend();
    const CTransaction tx(spend.tx);

    sigsection::InputsResult result;
    std::string reason;

    BOOST_REQUIRE(sigsection::CheckInputs(tx, spend.coins, GATE, NO_FLAGS, Schemes(), result, reason));
    BOOST_CHECK(result.new_form == std::vector<bool>{true});
    BOOST_REQUIRE_EQUAL(result.to_verify.size(), 1U);
    BOOST_CHECK(result.to_verify[0].algorithm == Algorithm::SLH_DSA_SHA2_128S);
    BOOST_CHECK(result.to_verify[0].role == Role::OWN);
    BOOST_CHECK(result.to_verify[0].entry == &tx.sig_section->entries[0]);
    BOOST_CHECK(result.to_verify[0].payload
                == sigsection::EntryPayload(sigsection::ComputeTxDigests(tx, spend.coins), {0}));

    // With a staker part, which the address shown must give as the coin's hash has it.
    BOOST_CHECK_EQUAL(Refusal(Spend({TwoPartCoin(keys.a.id, keys.lattice.id)})
                                  .Show(ShowTwoPart(keys.a.id, keys.lattice.id))
                                  .Sign({Entry(keys.a, {0})})),
                      "");

    // Beside an input that spends a coin of an earlier shape, which the section does not judge.
    Spend mixed = Spend({OldCoin(), TwoPartCoin(keys.a.id)}).Show(ShowTwoPart(keys.a.id)).Sign({Entry(keys.a, {1})});
    mixed.tx.vin[0].scriptSig = CScript() << Filled(71, 1) << Filled(33, 2);

    const CTransaction mixed_tx(mixed.tx);

    BOOST_REQUIRE(sigsection::CheckInputs(mixed_tx, mixed.coins, GATE, NO_FLAGS, Schemes(), result, reason));
    BOOST_CHECK((result.new_form == std::vector<bool>{false, true}));
    BOOST_CHECK_EQUAL(result.to_verify.size(), 1U);
}

// A transaction holds a section exactly when it spends a coin of a new shape, and an input that
// spends such a coin has an empty script.
BOOST_AUTO_TEST_CASE(a_section_goes_with_a_new_form_input_and_such_an_input_has_no_script)
{
    const Keys& keys = TestKeys();

    // No coin of a new shape: valid with no section, whatever the version; refused with one.
    Spend old_only({OldCoin(), OldCoin()});
    old_only.tx.nVersion = 2;
    old_only.tx.sig_section.reset();

    sigsection::InputsResult result;
    std::string reason;

    BOOST_REQUIRE(sigsection::CheckInputs(CTransaction(old_only.tx), old_only.coins, GATE, NO_FLAGS, Schemes(), result, reason));
    BOOST_CHECK((result.new_form == std::vector<bool>{false, false}));
    BOOST_CHECK(result.to_verify.empty());

    BOOST_CHECK_EQUAL(Refusal(Spend({OldCoin()})), "bad-txns-sigsection-no-new-form-input");
    BOOST_CHECK_EQUAL(Refusal(Spend({OldCoin()}).Show(ShowTwoPart(keys.a.id)).Sign({Entry(keys.a, {0})})),
                      "bad-txns-sigsection-no-new-form-input");

    // A coin of a new shape and no section.
    for (const CTxOut& coin : {TwoPartCoin(keys.a.id), ScriptCoin(CScript() << OP_TRUE)}) {
        Spend no_section({coin});
        no_section.tx.nVersion = 2;
        no_section.tx.sig_section.reset();

        BOOST_CHECK_EQUAL(Refusal(no_section), "bad-txns-new-form-input-no-sigsection");
    }

    // A coin of a new shape spent with a script.
    Spend with_script = OneTwoPartSpend();
    with_script.tx.vin[0].scriptSig = CScript() << OP_TRUE;

    BOOST_CHECK_EQUAL(Refusal(with_script), "bad-txns-new-form-input-script");

    // One list of coins for another count of inputs.
    Spend short_of_a_coin = OneTwoPartSpend();
    short_of_a_coin.coins.clear();

    BOOST_CHECK_EQUAL(Refusal(short_of_a_coin), "bad-txns-sigsection-coins");
}

// Until a block can be signed by the staking key of such a coin, a coinstake does not spend one.
BOOST_AUTO_TEST_CASE(a_coinstake_does_not_spend_a_new_form_coin_yet)
{
    Spend stake = OneTwoPartSpend();
    stake.tx.vout.clear();
    stake.tx.vout.emplace_back();
    stake.tx.vout[0].SetEmpty();
    stake.tx.vout.emplace_back(10 * COIN, stake.coins[0].scriptPubKey);

    BOOST_REQUIRE(CTransaction(stake.tx).IsCoinStake());
    BOOST_CHECK_EQUAL(Refusal(stake), "bad-txns-new-form-coinstake");
}

// The addresses shown are the distinct new addresses the inputs spend, each once, in the order of the
// first input that spends each, and each hashes to the 32 bytes of its coins.
BOOST_AUTO_TEST_CASE(the_addresses_shown_are_those_spent_in_the_order_of_first_use)
{
    const Keys& keys = TestKeys();
    const CScript script = CScript() << IdBytes(keys.c.id) << OP_CHECKSIG;

    // Inputs at a, b, a again, and the script address: three addresses, in that order.
    const std::vector<CTxOut> coins = {TwoPartCoin(keys.a.id), TwoPartCoin(keys.b.id), TwoPartCoin(keys.a.id), ScriptCoin(script)};
    const std::vector<TxSignatureEntry> entries = {Entry(keys.a, {0, 2}), Entry(keys.b, {1}), Entry(keys.c, {3})};

    const auto spend_showing = [&](const std::vector<TxShownAddress>& addresses) {
        Spend spend(coins);

        for (const TxShownAddress& address : addresses) {
            spend.Show(address);
        }

        return spend.Sign(entries);
    };

    const TxShownAddress a = ShowTwoPart(keys.a.id);
    const TxShownAddress b = ShowTwoPart(keys.b.id);
    const TxShownAddress s = ShowScript(script);

    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, b, s})), "");

    // Another order, one missing, one too many, one twice.
    BOOST_CHECK_EQUAL(Refusal(spend_showing({b, a, s})), "bad-txns-sigsection-address-mismatch");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, s, b})), "bad-txns-sigsection-address-mismatch");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, b})), "bad-txns-sigsection-address-missing");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({})), "bad-txns-sigsection-address-missing");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, b, s, ShowTwoPart(keys.d.id)})), "bad-txns-sigsection-address-extra");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, b, s, a})), "bad-txns-sigsection-address-extra");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, a, b, s})), "bad-txns-sigsection-address-mismatch");

    // Parts that do not hash to the coin's bytes: another owner, another staker part, the parts of
    // another kind of address, another script, and the same parts hashed for another network.
    BOOST_CHECK_EQUAL(Refusal(spend_showing({ShowTwoPart(keys.d.id), b, s})), "bad-txns-sigsection-address-mismatch");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({ShowTwoPart(keys.a.id, keys.lattice.id), b, s})),
                      "bad-txns-sigsection-address-mismatch");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({s, b, s})), "bad-txns-sigsection-address-mismatch");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, b, a})), "bad-txns-sigsection-address-mismatch");
    BOOST_CHECK_EQUAL(Refusal(spend_showing({a, b, ShowScript(CScript() << IdBytes(keys.d.id) << OP_CHECKSIG)})),
                      "bad-txns-sigsection-address-mismatch");

    const Spend other_network = Spend({TwoPartCoin(keys.a.id, NO_STAKER, 10 * COIN, OTHER_NETWORK)})
                                    .Show(ShowTwoPart(keys.a.id))
                                    .Sign({Entry(keys.a, {0})});

    BOOST_CHECK_EQUAL(Refusal(other_network), "bad-txns-sigsection-address-mismatch");
}

// The entries are in ascending order of algorithm tag and then key, none twice, and each is of an
// algorithm whose keys may own at the height.
BOOST_AUTO_TEST_CASE(the_entries_are_in_order_and_of_an_algorithm_that_may_own)
{
    const Keys& keys = TestKeys();
    const std::vector<CTxOut> coins = {TwoPartCoin(keys.a.id), TwoPartCoin(keys.b.id)};

    Spend spend = Spend(coins).Show(ShowTwoPart(keys.a.id)).Show(ShowTwoPart(keys.b.id)).Sign({Entry(keys.a, {0}), Entry(keys.b, {1})});

    BOOST_CHECK_EQUAL(Refusal(spend), "");

    Spend descending = spend;
    std::swap(descending.tx.sig_section->entries[0], descending.tx.sig_section->entries[1]);

    BOOST_CHECK_EQUAL(Refusal(descending), "bad-txns-sigsection-entry-order");

    Spend twice = spend;
    twice.tx.sig_section->entries.push_back(twice.tx.sig_section->entries[1]);

    BOOST_CHECK_EQUAL(Refusal(twice), "bad-txns-sigsection-entry-order");

    // One block below the height at which the algorithm is active, and at it.
    BOOST_CHECK_EQUAL(Refusal(spend, GATE - 1), "bad-txns-sigsection-entry-algorithm");
    BOOST_CHECK_EQUAL(Refusal(spend, GATE), "");
    BOOST_CHECK_EQUAL(Refusal(spend, GATE + 1), "");

    // A lattice key does not own: its entry is refused whatever it lists, and whatever the order.
    Spend lattice = Spend(coins).Show(ShowTwoPart(keys.a.id)).Show(ShowTwoPart(keys.b.id))
                        .Sign({Entry(keys.a, {0}), Entry(keys.b, {1}), Entry(keys.lattice, {0})});

    BOOST_CHECK(lattice.tx.sig_section->entries.back().algorithm == Algorithm::ML_DSA_44);
    BOOST_CHECK_EQUAL(Refusal(lattice), "bad-txns-sigsection-entry-algorithm");

    // Under the chain's schedule a lattice key's entry is refused for its algorithm wherever it stands.
    Spend lattice_first = lattice;
    std::rotate(lattice_first.tx.sig_section->entries.begin(), lattice_first.tx.sig_section->entries.end() - 1,
                lattice_first.tx.sig_section->entries.end());

    BOOST_CHECK_EQUAL(Refusal(lattice_first), "bad-txns-sigsection-entry-algorithm");

    // The order by tag shows only under a schedule in which keys of two algorithms may own: there a
    // lattice key's entry comes after a hash-based key's, and not before it.
    const std::optional<sigscheme::Dispatcher> both_own = sigscheme::Dispatcher::Create(NETWORK, {
        {Algorithm::SLH_DSA_SHA2_128S, GATE, Role::OWN, &sigscheme::SlhDsaSha2_128sHandler()},
        {Algorithm::ML_DSA_44, GATE, Role::OWN, &sigscheme::MlDsa44Handler()},
    });

    BOOST_REQUIRE(both_own.has_value());

    Spend two_tags = Spend({TwoPartCoin(keys.a.id), TwoPartCoin(keys.lattice.id)})
                         .Show(ShowTwoPart(keys.a.id))
                         .Show(ShowTwoPart(keys.lattice.id))
                         .Sign({Entry(keys.lattice, {1}), Entry(keys.a, {0})});

    BOOST_CHECK(two_tags.tx.sig_section->entries[0].algorithm == Algorithm::SLH_DSA_SHA2_128S);
    BOOST_CHECK_EQUAL(Refusal(two_tags, GATE, *both_own), "");

    std::swap(two_tags.tx.sig_section->entries[0], two_tags.tx.sig_section->entries[1]);

    BOOST_CHECK_EQUAL(Refusal(two_tags, GATE, *both_own), "bad-txns-sigsection-entry-order");
}

// An entry's positions are in ascending order, none twice, at least one, each less than the count of
// inputs and each an input that spends a coin of a new shape.
BOOST_AUTO_TEST_CASE(an_entrys_list_is_ascending_in_range_and_of_new_form_inputs)
{
    const Keys& keys = TestKeys();
    const std::vector<CTxOut> coins = {TwoPartCoin(keys.a.id), OldCoin(), TwoPartCoin(keys.a.id)};

    const auto spend_listing = [&](std::vector<uint32_t> inputs) {
        return Spend(coins).Show(ShowTwoPart(keys.a.id)).Sign({Entry(keys.a, std::move(inputs))});
    };

    BOOST_CHECK_EQUAL(Refusal(spend_listing({0, 2})), "");

    BOOST_CHECK_EQUAL(Refusal(spend_listing({})), "bad-txns-sigsection-entry-empty");
    BOOST_CHECK_EQUAL(Refusal(spend_listing({2, 0})), "bad-txns-sigsection-entry-positions");
    BOOST_CHECK_EQUAL(Refusal(spend_listing({0, 0, 2})), "bad-txns-sigsection-entry-positions");
    BOOST_CHECK_EQUAL(Refusal(spend_listing({0, 2, 2})), "bad-txns-sigsection-entry-positions");
    BOOST_CHECK_EQUAL(Refusal(spend_listing({0, 2, 3})), "bad-txns-sigsection-entry-position");
    BOOST_CHECK_EQUAL(Refusal(spend_listing({0, 2, 4294967295U})), "bad-txns-sigsection-entry-position");
    BOOST_CHECK_EQUAL(Refusal(spend_listing({0, 1, 2})), "bad-txns-sigsection-entry-position");

    // A list that leaves an input of the owner's out leaves that input with no entry.
    BOOST_CHECK_EQUAL(Refusal(spend_listing({0})), "bad-txns-sigsection-two-part-input");
}

// An input at a two-part address is listed by exactly one entry, and that entry's key has the
// identifier that is the address's owner part.
BOOST_AUTO_TEST_CASE(a_two_part_input_has_exactly_one_entry_and_it_is_the_owners)
{
    const Keys& keys = TestKeys();
    const std::vector<CTxOut> coins = {TwoPartCoin(keys.a.id), TwoPartCoin(keys.b.id)};

    const auto spend_signed_by = [&](std::vector<TxSignatureEntry> entries) {
        return Spend(coins).Show(ShowTwoPart(keys.a.id)).Show(ShowTwoPart(keys.b.id)).Sign(std::move(entries));
    };

    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({Entry(keys.a, {0}), Entry(keys.b, {1})})), "");

    // No entry at all, and no entry for one input.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({})), "bad-txns-sigsection-two-part-input");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({Entry(keys.a, {0})})), "bad-txns-sigsection-two-part-input");

    // An input whose only entry is by a key it does not name.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({Entry(keys.a, {0}), Entry(keys.d, {1})})), "bad-txns-sigsection-two-part-input");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({Entry(keys.b, {0}), Entry(keys.a, {1})})), "bad-txns-sigsection-two-part-input");

    // An entry that also lists an input that does not use its key.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({Entry(keys.a, {0, 1}), Entry(keys.b, {1})})), "bad-txns-sigsection-two-part-input");

    // An entry of a key no input names, beside the owners' entries.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by({Entry(keys.a, {0}), Entry(keys.b, {1}), Entry(keys.d, {1})})),
                      "bad-txns-sigsection-two-part-input");

    // The staker part's key is not the owner: a hash-based key named as the staker part signs nothing.
    const Spend by_staker_part = Spend({TwoPartCoin(keys.a.id, keys.d.id)})
                                     .Show(ShowTwoPart(keys.a.id, keys.d.id))
                                     .Sign({Entry(keys.d, {0})});

    BOOST_CHECK_EQUAL(Refusal(by_staker_part), "bad-txns-sigsection-two-part-input");
}

// An input at a script address runs the script shown: a check of a key's identifier is true when an
// entry of that key lists the input.
BOOST_AUTO_TEST_CASE(a_script_address_input_runs_its_script_against_the_entries)
{
    const Keys& keys = TestKeys();
    const CScript script = CScript() << IdBytes(keys.a.id) << OP_CHECKSIG;

    const auto spend_of = [&](const CScript& shown_script, std::vector<TxSignatureEntry> entries, std::vector<Bytes> arguments = {}) {
        return Spend({ScriptCoin(shown_script)}).Show(ShowScript(shown_script, std::move(arguments))).Sign(std::move(entries));
    };

    BOOST_CHECK_EQUAL(Refusal(spend_of(script, {Entry(keys.a, {0})})), "");

    // No entry: the check is false, and the script ends with a false value.
    BOOST_CHECK_EQUAL(Refusal(spend_of(script, {})), "bad-txns-sigsection-script-input");

    // An entry of another key: the check is false.
    BOOST_CHECK_EQUAL(Refusal(spend_of(script, {Entry(keys.b, {0})})), "bad-txns-sigsection-script-input");

    // The named key's entry and another's that the script does not name: the other is left over.
    BOOST_CHECK_EQUAL(Refusal(spend_of(script, {Entry(keys.a, {0}), Entry(keys.b, {0})})), "bad-txns-sigsection-entry-unused");

    // The verifying form of the opcode, followed by a value.
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << IdBytes(keys.a.id) << OP_CHECKSIGVERIFY << OP_TRUE, {Entry(keys.a, {0})})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << IdBytes(keys.a.id) << OP_CHECKSIGVERIFY << OP_TRUE, {})),
                      "bad-txns-sigsection-script-input");

    // An item that is not 32 bytes where an identifier is expected.
    for (const size_t size : {0U, 31U, 33U}) {
        BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << Filled(size, 1) << OP_CHECKSIG, {})), "bad-txns-sigsection-script-input");
        BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << OP_1 << Filled(size, 1) << OP_1 << OP_CHECKMULTISIG, {})),
                          "bad-txns-sigsection-script-input");
    }

    // A lattice key's identifier can never be satisfied: its entry is refused, and without one the
    // check is false.
    const CScript lattice_script = CScript() << IdBytes(keys.lattice.id) << OP_CHECKSIG;

    BOOST_CHECK_EQUAL(Refusal(spend_of(lattice_script, {Entry(keys.lattice, {0})})), "bad-txns-sigsection-entry-algorithm");
    BOOST_CHECK_EQUAL(Refusal(spend_of(lattice_script, {})), "bad-txns-sigsection-script-input");

    // The script must end with exactly one value, and that value true.
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << OP_TRUE, {})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << OP_FALSE, {})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << OP_TRUE << OP_TRUE, {})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript(), {})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << OP_TRUE << OP_RETURN, {})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << IdBytes(keys.a.id) << OP_CHECKSIG << OP_TRUE, {Entry(keys.a, {0})})),
                      "bad-txns-sigsection-script-input");

    // The arguments are on the stack when the script starts, first to last: the last is on top.
    const CScript takes_two = CScript() << OP_2 << OP_EQUALVERIFY << OP_1 << OP_EQUAL;

    BOOST_CHECK_EQUAL(Refusal(spend_of(takes_two, {}, {Bytes{1}, Bytes{2}})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(takes_two, {}, {Bytes{2}, Bytes{1}})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(takes_two, {}, {Bytes{1}})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(takes_two, {}, {Bytes{0}, Bytes{1}, Bytes{2}})), "bad-txns-sigsection-script-input");

    // Two inputs at one script address: the address is shown once, the script runs for each, and the
    // entry lists both. An entry that lists only one leaves the other's check false.
    const auto two_inputs = [&](std::vector<uint32_t> inputs) {
        return Spend({ScriptCoin(script), ScriptCoin(script)}).Show(ShowScript(script)).Sign({Entry(keys.a, std::move(inputs))});
    };

    BOOST_CHECK_EQUAL(Refusal(two_inputs({0, 1})), "");
    BOOST_CHECK_EQUAL(Refusal(two_inputs({0})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(two_inputs({1})), "bad-txns-sigsection-script-input");

    // Use is recorded for each position an entry lists. Two inputs at two script addresses, of which only
    // the first asks for the key: an entry that lists both is left over at the second.
    const CScript asks_nothing = CScript() << OP_TRUE;
    const auto two_addresses = [&](std::vector<uint32_t> inputs) {
        return Spend({ScriptCoin(script), ScriptCoin(asks_nothing)})
            .Show(ShowScript(script))
            .Show(ShowScript(asks_nothing))
            .Sign({Entry(keys.a, std::move(inputs))});
    };

    BOOST_CHECK_EQUAL(Refusal(two_addresses({0})), "");
    BOOST_CHECK_EQUAL(Refusal(two_addresses({0, 1})), "bad-txns-sigsection-entry-unused");
    BOOST_CHECK_EQUAL(Refusal(two_addresses({1})), "bad-txns-sigsection-script-input");

    // A check in a branch that is not run asks for nothing: the entry it names is then left over.
    const CScript branches = CScript() << OP_IF << IdBytes(keys.a.id) << OP_CHECKSIG << OP_ELSE << OP_TRUE << OP_ENDIF;

    BOOST_CHECK_EQUAL(Refusal(spend_of(branches, {Entry(keys.a, {0})}, {Bytes{1}})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(branches, {}, {Bytes{}})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(branches, {Entry(keys.a, {0})}, {Bytes{}})), "bad-txns-sigsection-entry-unused");
    BOOST_CHECK_EQUAL(Refusal(spend_of(branches, {}, {Bytes{1}})), "bad-txns-sigsection-script-input");

    // OP_CODESEPARATOR, which marks where a signature's script begins, marks nothing here.
    BOOST_CHECK_EQUAL(Refusal(spend_of(CScript() << OP_CODESEPARATOR << IdBytes(keys.a.id) << OP_CHECKSIG, {Entry(keys.a, {0})})), "");
}

// The hash time-locked contract that relay passes for a script address, run by the script engine. The
// receiver claims with the secret, and the sender takes the coin back once the transaction's lock time
// has reached the timeout. Each party is named by its key's identifier, and its signature is an entry.
BOOST_AUTO_TEST_CASE(the_key_identifier_contract_is_claimed_with_the_secret_and_refunded_after_its_time)
{
    const Keys& keys = TestKeys();
    const Bytes secret = Filled(32, 0x70);
    Bytes hash(32);
    CSHA256().Write(secret.data(), secret.size()).Finalize(hash.data());

    const int64_t timeout = 600000;
    const CScript script = CreateHTLCKeyIdScript(hash, keys.a.id, keys.b.id, timeout);
    const unsigned int flags = SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY | SCRIPT_VERIFY_MINIMALDATA;

    const auto refusal = [&](std::vector<Bytes> arguments, std::vector<TxSignatureEntry> entries, const uint32_t lock_time,
                             const unsigned int script_flags) {
        Spend spend = Spend({ScriptCoin(script)}).Show(ShowScript(script, std::move(arguments))).Sign(std::move(entries));
        spend.tx.nLockTime = lock_time;
        spend.tx.vin[0].nSequence = 0;

        return Refusal(spend, GATE, Schemes(), script_flags);
    };

    BOOST_REQUIRE_EQUAL(HTLCKeyIdArgsExpected(script, {secret, Bytes{1}}), 2);
    BOOST_REQUIRE_EQUAL(HTLCKeyIdArgsExpected(script, {Bytes{}}), 1);

    // The claim: the secret, the selector of the claim branch, and the receiver's entry. No lock time is asked.
    BOOST_CHECK_EQUAL(refusal({secret, Bytes{1}}, {Entry(keys.a, {0})}, 0, flags), "");
    BOOST_CHECK_EQUAL(refusal({secret, Bytes{1}}, {Entry(keys.b, {0})}, 0, flags), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(refusal({secret, Bytes{1}}, {}, 0, flags), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(refusal({Filled(32, 0x71), Bytes{1}}, {Entry(keys.a, {0})}, 0, flags), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(refusal({Filled(31, 0x70), Bytes{1}}, {Entry(keys.a, {0})}, 0, flags), "bad-txns-sigsection-script-input");

    // The refund: the selector of the refund branch and the sender's entry, from the timeout on.
    BOOST_CHECK_EQUAL(refusal({Bytes{}}, {Entry(keys.b, {0})}, timeout, flags), "");
    BOOST_CHECK_EQUAL(refusal({Bytes{}}, {Entry(keys.b, {0})}, timeout + 1, flags), "");
    BOOST_CHECK_EQUAL(refusal({Bytes{}}, {Entry(keys.b, {0})}, timeout - 1, flags), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(refusal({Bytes{}}, {Entry(keys.a, {0})}, timeout, flags), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(refusal({Bytes{}}, {}, timeout, flags), "bad-txns-sigsection-script-input");

    // The time lock is the block's script flag: the script engine reads the lock time only under it.
    BOOST_CHECK_EQUAL(refusal({Bytes{}}, {Entry(keys.b, {0})}, timeout - 1, NO_FLAGS), "");
}

// The multisignature check is true when the number of identifiers that have an entry listing the
// input is exactly the number required.
BOOST_AUTO_TEST_CASE(a_multisignature_takes_exactly_the_number_of_entries_required)
{
    const Keys& keys = TestKeys();
    const CScript two_of_three = MultisigScript(2, {keys.a.id, keys.b.id, keys.c.id});

    const auto spend_signed_by = [&](const CScript& script, std::vector<TxSignatureEntry> entries) {
        return Spend({ScriptCoin(script)}).Show(ShowScript(script)).Sign(std::move(entries));
    };

    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {Entry(keys.a, {0}), Entry(keys.b, {0})})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {Entry(keys.a, {0}), Entry(keys.c, {0})})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {Entry(keys.b, {0}), Entry(keys.c, {0})})), "");

    // One signer, and none.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {Entry(keys.a, {0})})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {})), "bad-txns-sigsection-script-input");

    // A third signer on a two-of-three is an entry too many.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {Entry(keys.a, {0}), Entry(keys.b, {0}), Entry(keys.c, {0})})),
                      "bad-txns-sigsection-script-input");

    // Two signers of whom one is not named.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(two_of_three, {Entry(keys.a, {0}), Entry(keys.d, {0})})),
                      "bad-txns-sigsection-script-input");

    // The opcode takes the two numbers and the identifiers and no further item: an item below them
    // stays on the stack.
    Spend extra_item = spend_signed_by(two_of_three, {Entry(keys.a, {0}), Entry(keys.b, {0})});
    extra_item.tx.sig_section->addresses[0] = ShowScript(two_of_three, {Bytes{}});

    BOOST_CHECK_EQUAL(Refusal(extra_item), "bad-txns-sigsection-script-input");

    // None required of one named: true with no entry.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(MultisigScript(0, {keys.a.id}), {})), "");

    // 16, 17 and 20 identifiers, the last two counts written as one-byte pushes; 21 is refused by the
    // engine. One is required, and the entry is of the last identifier, a real key's.
    for (const int count : {16, 17, 20, 21}) {
        std::vector<uint256> key_ids;

        for (int i = 0; i < count - 1; ++i) {
            key_ids.push_back(uint256(Filled(32, static_cast<unsigned char>(100 + i))));
        }

        key_ids.push_back(keys.a.id);

        BOOST_CHECK_MESSAGE(Refusal(spend_signed_by(MultisigScript(1, key_ids), {Entry(keys.a, {0})}))
                                == (count <= 20 ? "" : "bad-txns-sigsection-script-input"),
                            count << " identifiers");
    }

    // More required than named.
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(MultisigScript(2, {keys.a.id}), {Entry(keys.a, {0})})),
                      "bad-txns-sigsection-script-input");

    // The verifying form leaves nothing on the stack where the count is met, and fails the script where
    // it is not.
    CScript verifying = MultisigScript(1, {keys.a.id, keys.b.id});
    verifying.back() = OP_CHECKMULTISIGVERIFY;
    verifying << OP_TRUE;

    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(verifying, {Entry(keys.b, {0})})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(verifying, {})), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_signed_by(verifying, {Entry(keys.a, {0}), Entry(keys.b, {0})})),
                      "bad-txns-sigsection-script-input");
}

// A script shown is no more than 10,000 bytes, and has no more than 1,000 arguments of no more than
// 520 bytes each: the script engine's limits, which it does not test for what is on the stack when it
// starts.
BOOST_AUTO_TEST_CASE(a_script_shown_and_its_arguments_are_held_to_the_engines_limits)
{
    // A script of a given size that ends with one true value: a push of padding, dropped, then true.
    const auto script_of_size = [](const size_t size) {
        CScript script;

        // Pushes of 520 bytes, each dropped: 3 bytes of opcode and length, 520 of data, 1 for OP_DROP.
        while (script.size() + 524 + 1 <= size) {
            script << Bytes(520, 0x01) << OP_DROP;
        }

        while (script.size() + 1 < size) {
            script << OP_NOP;
        }

        script << OP_TRUE;

        return script;
    };

    const auto spend_of = [](const CScript& script, std::vector<Bytes> arguments) {
        return Spend({ScriptCoin(script)}).Show(ShowScript(script, std::move(arguments)));
    };

    const CScript largest = script_of_size(10000);
    const CScript too_large = script_of_size(10001);

    BOOST_REQUIRE_EQUAL(largest.size(), 10000U);
    BOOST_REQUIRE_EQUAL(too_large.size(), 10001U);
    BOOST_CHECK_EQUAL(Refusal(spend_of(largest, {})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(too_large, {})), "bad-txns-sigsection-script-size");

    // An argument of 520 bytes and of 521.
    const CScript drop_one = CScript() << OP_DROP << OP_TRUE;

    BOOST_CHECK_EQUAL(Refusal(spend_of(drop_one, {Bytes(520, 0x01)})), "");
    BOOST_CHECK_EQUAL(Refusal(spend_of(drop_one, {Bytes(521, 0x01)})), "bad-txns-sigsection-argument-size");

    // 1,000 arguments pass this rule and 1,001 do not. No script ends with one value from 1,000, so
    // the first is refused by the script's run and the second before it.
    const CScript depth = CScript() << OP_DEPTH;

    BOOST_CHECK_EQUAL(Refusal(spend_of(depth, std::vector<Bytes>(1000, Bytes{1}))), "bad-txns-sigsection-script-input");
    BOOST_CHECK_EQUAL(Refusal(spend_of(depth, std::vector<Bytes>(1001, Bytes{1}))), "bad-txns-sigsection-argument-count");
}

// What a key signs, to the byte: the tagged hash "Gridcoin/sighash" over three single SHA-256 hashes
// and the entry's list as the section writes it.
BOOST_AUTO_TEST_CASE(the_payload_is_the_tagged_hash_of_three_hashes_and_the_entrys_list)
{
    const Keys& keys = TestKeys();
    Spend spend = Spend({OldCoin(7 * COIN), TwoPartCoin(keys.a.id, NO_STAKER, 3 * COIN), TwoPartCoin(keys.a.id)})
                      .Show(ShowTwoPart(keys.a.id))
                      .Sign({Entry(keys.a, {1, 2})});
    spend.tx.vin[0].scriptSig = CScript() << Filled(71, 1) << Filled(33, 2);

    const CTransaction tx(spend.tx);
    const sigsection::TxDigests digests = sigsection::ComputeTxDigests(tx, spend.coins);

    const auto sha256 = [](const CDataStream& stream) {
        uint256 hash;
        CSHA256().Write(UCharCast(stream.data()), stream.size()).Finalize(hash.begin());

        return hash;
    };

    // The base part: no marker, no flag, no section, and every input's script empty, written as a
    // transaction is written to be hashed.
    CMutableTransaction base = spend.tx;
    base.sig_section.reset();
    base.vin[0].scriptSig.clear();

    CDataStream base_bytes(SER_GETHASH, PROTOCOL_VERSION);
    base_bytes << base;

    BOOST_CHECK(digests.base_part == sha256(base_bytes));

    // That form is the one the transaction's identifier is the hash of. A contract's payload is in it as the
    // payload is written to be hashed, which for the contract here is not the bytes the transaction is sent in.
    {
        CKey beacon_key;
        beacon_key.MakeNewKey(false);

        GRC::BeaconPayload payload(GRC::Cpid::Parse("00010203040506070809101112131415"), GRC::Beacon(beacon_key.GetPubKey()));
        payload.m_signature = Filled(70, 0x30);

        Spend with_contract = spend;
        with_contract.tx.vContracts.emplace_back(GRC::MakeContract<GRC::BeaconPayload>(GRC::ContractAction::ADD, payload));

        CMutableTransaction contract_base = with_contract.tx;
        contract_base.sig_section.reset();
        contract_base.vin[0].scriptSig.clear();

        CDataStream hashed_form(SER_GETHASH, PROTOCOL_VERSION);
        hashed_form << contract_base;
        CDataStream sent_form(SER_NETWORK, PROTOCOL_VERSION);
        sent_form << contract_base;

        BOOST_REQUIRE_GT(sent_form.size(), hashed_form.size());

        const uint256 with_contract_base =
            sigsection::ComputeTxDigests(CTransaction(with_contract.tx), with_contract.coins).base_part;

        BOOST_CHECK(with_contract_base == sha256(hashed_form));
        BOOST_CHECK(with_contract_base != sha256(sent_form));
        BOOST_CHECK(with_contract_base != digests.base_part);
    }

    // The coins, each as an output is written, with no count before them.
    CDataStream coin_bytes(SER_NETWORK, PROTOCOL_VERSION);
    coin_bytes << spend.coins[0] << spend.coins[1] << spend.coins[2];

    BOOST_CHECK(digests.coins == sha256(coin_bytes));

    // The addresses, from their count on.
    CDataStream address_bytes(SER_NETWORK, PROTOCOL_VERSION);
    address_bytes << tx.sig_section->addresses;

    BOOST_CHECK(digests.addresses == sha256(address_bytes));

    // The tagged hash: SHA-256 of the tag's own hash twice, the three hashes, the count and the
    // positions.
    const std::string tag = "Gridcoin/sighash";
    uint256 tag_hash;
    CSHA256().Write(reinterpret_cast<const unsigned char*>(tag.data()), tag.size()).Finalize(tag_hash.begin());

    CDataStream payload_bytes(SER_NETWORK, PROTOCOL_VERSION);
    payload_bytes << tag_hash << tag_hash << digests.base_part << digests.coins << digests.addresses;
    payload_bytes << uint8_t{2} << uint8_t{1} << uint8_t{2};

    BOOST_CHECK(sigsection::EntryPayload(digests, {1, 2}) == sha256(payload_bytes));

    // A position above 252 is written in three bytes, as the section writes it.
    CDataStream long_bytes(SER_NETWORK, PROTOCOL_VERSION);
    long_bytes << tag_hash << tag_hash << digests.base_part << digests.coins << digests.addresses;
    long_bytes << uint8_t{1} << uint8_t{0xfd} << uint8_t{0x2c} << uint8_t{0x01};

    BOOST_CHECK(sigsection::EntryPayload(digests, {300}) == sha256(long_bytes));

    // What the payload does not cover: an old-style input's script and the entries themselves.
    Spend other_script = spend;
    other_script.tx.vin[0].scriptSig = CScript() << Filled(72, 9) << Filled(33, 2);

    Spend other_signature = spend;
    other_signature.tx.sig_section->entries[0].signature[0] ^= 0x01;

    for (const Spend* other : {&other_script, &other_signature}) {
        const sigsection::TxDigests other_digests = sigsection::ComputeTxDigests(CTransaction(other->tx), other->coins);

        BOOST_CHECK(other_digests.base_part == digests.base_part);
        BOOST_CHECK(other_digests.coins == digests.coins);
        BOOST_CHECK(other_digests.addresses == digests.addresses);
    }

    // What it covers: an output, a coin's amount, a coin's script, an address shown, and the list.
    Spend other_output = spend;
    other_output.tx.vout[0].nValue += 1;

    BOOST_CHECK(sigsection::ComputeTxDigests(CTransaction(other_output.tx), other_output.coins).base_part != digests.base_part);

    Spend other_amount = spend;
    other_amount.coins[0].nValue += 1;

    BOOST_CHECK(sigsection::ComputeTxDigests(CTransaction(other_amount.tx), other_amount.coins).coins != digests.coins);

    Spend other_coin_script = spend;
    other_coin_script.coins[0].scriptPubKey << OP_NOP;

    BOOST_CHECK(sigsection::ComputeTxDigests(CTransaction(other_coin_script.tx), other_coin_script.coins).coins != digests.coins);

    Spend other_address = spend;
    other_address.tx.sig_section->addresses[0] = ShowTwoPart(keys.a.id, keys.lattice.id);

    BOOST_CHECK(sigsection::ComputeTxDigests(CTransaction(other_address.tx), other_address.coins).addresses != digests.addresses);

    BOOST_CHECK(sigsection::EntryPayload(digests, {1}) != sigsection::EntryPayload(digests, {1, 2}));
    BOOST_CHECK(sigsection::EntryPayload(digests, {2, 1}) != sigsection::EntryPayload(digests, {1, 2}));
}

// An entry verifies when its signature is the key's over the payload, for the network and at a height
// where the key may own. A script's arguments are under the signature: an argument changed after
// signing, at the entry's own address or at another, leaves the entry no longer verifying.
BOOST_AUTO_TEST_CASE(an_entry_verifies_only_over_what_it_signed)
{
    const Keys& keys = TestKeys();

    // A script with two branches chosen by its last argument, each naming one key, and a second
    // address whose script takes one argument and drops it.
    const CScript two_branches = CScript() << OP_IF << IdBytes(keys.a.id) << OP_ELSE << IdBytes(keys.b.id) << OP_ENDIF << OP_CHECKSIG;
    const CScript drop_one = CScript() << OP_DROP << OP_TRUE;

    Spend spend = Spend({ScriptCoin(two_branches), ScriptCoin(drop_one)})
                      .Show(ShowScript(two_branches, {Bytes{1}}))
                      .Show(ShowScript(drop_one, {Bytes{7}}))
                      .Sign({Entry(keys.a, {0})});

    const auto signed_by = [&](const Spend& unsigned_spend, const TestKey& key, const sigscheme::Dispatcher& schemes) {
        Spend signed_spend = unsigned_spend;
        const CTransaction tx(signed_spend.tx);
        const uint256 payload = sigsection::EntryPayload(sigsection::ComputeTxDigests(tx, signed_spend.coins),
                                                         signed_spend.tx.sig_section->entries[0].inputs);

        BOOST_REQUIRE(schemes.Sign(key.algorithm, Role::OWN, GATE, sigscheme::SignedKind::TRANSACTION,
                                   Span<const unsigned char>(payload.begin(), payload.size()), key.secret, key.pub,
                                   signed_spend.tx.sig_section->entries[0].signature)
                      == sigscheme::SignResult::OK);

        return signed_spend;
    };

    //! Whether the spend passes CheckInputs() and its one entry then verifies.
    const auto verifies = [](const Spend& candidate, const int height = GATE, const sigscheme::Dispatcher& schemes = Schemes()) {
        const CTransaction tx(candidate.tx);
        sigsection::InputsResult result;
        std::string reason;

        BOOST_REQUIRE_MESSAGE(sigsection::CheckInputs(tx, candidate.coins, GATE, NO_FLAGS, Schemes(), result, reason), reason);
        BOOST_REQUIRE_EQUAL(result.to_verify.size(), 1U);

        return sigsection::VerifyEntry(result.to_verify[0], height, schemes);
    };

    const Spend good = signed_by(spend, keys.a, Schemes());

    BOOST_CHECK(verifies(good));

    // The same bytes are no signature one block below the gate, nor for another network.
    BOOST_CHECK(!verifies(good, GATE - 1));
    BOOST_CHECK(!verifies(good, GATE, MakeDispatcher(OTHER_NETWORK)));

    // An argument changed at another address than the entry's own.
    Spend other_argument = good;
    other_argument.tx.sig_section->addresses[1] = ShowScript(drop_one, {Bytes{8}});

    BOOST_CHECK(!verifies(other_argument));

    // The selector changed to another value that reads as true: the same branch runs, the section
    // passes every other rule, and the entry no longer verifies.
    Spend other_selector = good;
    other_selector.tx.sig_section->addresses[0] = ShowScript(two_branches, {Bytes{2}});

    BOOST_CHECK(!verifies(other_selector));

    // Signed again with the other selector: valid, and another transaction.
    Spend unsigned_other = spend;
    unsigned_other.tx.sig_section->addresses[0] = ShowScript(two_branches, {Bytes{2}});

    const Spend signed_again = signed_by(unsigned_other, keys.a, Schemes());

    BOOST_CHECK(verifies(signed_again));
    BOOST_CHECK(CTransaction(signed_again.tx).GetHash() != CTransaction(good.tx).GetHash());

    // An output changed, and a coin's amount changed, with the old signature.
    Spend other_output = good;
    other_output.tx.vout[0].nValue += 1;

    BOOST_CHECK(!verifies(other_output));

    Spend other_amount = good;
    other_amount.coins[1].nValue += 1;

    BOOST_CHECK(!verifies(other_amount));

    // A signature by another key under the owner's entry.
    Spend by_another_key = signed_by(spend, keys.b, Schemes());
    by_another_key.tx.sig_section->entries[0].public_key = keys.a.pub;

    BOOST_CHECK(!verifies(by_another_key));

    // A signature made for another network.
    const Spend for_other_network = signed_by(spend, keys.a, MakeDispatcher(OTHER_NETWORK));

    BOOST_CHECK(!verifies(for_other_network));
}

// A list that is not what was signed: an entry that signs for one input of two at its address, with
// its list changed afterwards to both, passes the other rules and no longer verifies.
BOOST_AUTO_TEST_CASE(an_entrys_list_is_under_its_signature)
{
    const Keys& keys = TestKeys();
    const CScript either = CScript() << OP_1 << IdBytes(keys.a.id) << IdBytes(keys.b.id) << OP_2 << OP_CHECKMULTISIG;

    // Two inputs at a one-of-two address: a signs for the first and b for the second.
    Spend spend = Spend({ScriptCoin(either), ScriptCoin(either)})
                      .Show(ShowScript(either))
                      .Sign({Entry(keys.a, {0}), Entry(keys.b, {1})});

    const CTransaction unsigned_tx(spend.tx);
    const sigsection::TxDigests digests = sigsection::ComputeTxDigests(unsigned_tx, spend.coins);

    for (TxSignatureEntry& entry : spend.tx.sig_section->entries) {
        const TestKey& key = entry.public_key == keys.a.pub ? keys.a : keys.b;
        const uint256 payload = sigsection::EntryPayload(digests, entry.inputs);

        BOOST_REQUIRE(Schemes().Sign(key.algorithm, Role::OWN, GATE, sigscheme::SignedKind::TRANSACTION,
                                     Span<const unsigned char>(payload.begin(), payload.size()), key.secret, key.pub,
                                     entry.signature)
                      == sigscheme::SignResult::OK);
    }

    const auto count_verifying = [](const Spend& candidate) {
        const CTransaction tx(candidate.tx);
        sigsection::InputsResult result;
        std::string reason;

        BOOST_REQUIRE_MESSAGE(sigsection::CheckInputs(tx, candidate.coins, GATE, NO_FLAGS, Schemes(), result, reason), reason);

        size_t verifying = 0;

        for (const sigsection::EntryCheck& check : result.to_verify) {
            verifying += sigsection::VerifyEntry(check, GATE, Schemes()) ? 1 : 0;
        }

        return verifying;
    };

    BOOST_CHECK_EQUAL(count_verifying(spend), 2U);

    // The first entry's list moved to the second input and the second entry's to the first: each
    // input still has exactly one entry, and neither entry verifies.
    Spend moved = spend;
    std::swap(moved.tx.sig_section->entries[0].inputs, moved.tx.sig_section->entries[1].inputs);

    BOOST_CHECK_EQUAL(count_verifying(moved), 0U);
}

namespace {
//! A handler that judges as the hash-based handler does and counts how often it is asked to verify.
class CountingSlhHandler final : public sigscheme::IHandler
{
public:
    Algorithm GetAlgorithm() const noexcept override { return Algorithm::SLH_DSA_SHA2_128S; }

    bool Sign(const sigscheme::SignedKind kind, const sigscheme::NetworkName& network,
              const Span<const unsigned char> payload, const Span<const unsigned char> secret,
              const Span<const unsigned char> random, sigscheme::UnreleasedBytes& sig) const override
    {
        return sigscheme::SlhDsaSha2_128sHandler().Sign(kind, network, payload, secret, random, sig);
    }

    bool Verify(const sigscheme::SignedKind kind, const sigscheme::NetworkName& network,
                const Span<const unsigned char> payload, const Span<const unsigned char> pub,
                const Span<const unsigned char> sig) const override
    {
        ++m_verifications;

        return sigscheme::SlhDsaSha2_128sHandler().Verify(kind, network, payload, pub, sig);
    }

    mutable std::atomic<int> m_verifications{0};
};

//! The schedule of MakeDispatcher() with a second revision of the hash-based algorithm fifty blocks
//! after the first, both judged by the handler given.
sigscheme::Dispatcher TwoRevisions(const sigscheme::IHandler& hash_based)
{
    std::optional<sigscheme::Dispatcher> dispatcher = sigscheme::Dispatcher::Create(NETWORK, {
        {Algorithm::ECDSA_SECP256K1, 0, Role::OWN | Role::STAKE | Role::SCRAPER, &sigscheme::EcdsaSecp256k1Handler()},
        {Algorithm::SLH_DSA_SHA2_128S, GATE, Role::OWN, &hash_based},
        {Algorithm::SLH_DSA_SHA2_128S, GATE + 50, Role::OWN, &hash_based},
        {Algorithm::ML_DSA_44, GATE, Role::STAKE | Role::SCRAPER, &sigscheme::MlDsa44Handler()},
    });

    BOOST_REQUIRE(dispatcher.has_value());

    return *dispatcher;
}
} // namespace

// A verdict on an entry is remembered under a hash of everything it depends on: the network, the
// algorithm and the role, the revision that judged it, the payload, the key and the signature. A
// change in any one of them is another name, and an algorithm that is not active has none.
BOOST_AUTO_TEST_CASE(the_name_of_a_remembered_verdict_covers_all_the_verdict_depends_on)
{
    const Keys& keys = TestKeys();
    const TxSignatureEntry entry = Entry(keys.a, {0});
    const uint256 payload(Filled(32, 0x70));
    const sigsection::EntryCheck check{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, payload, &entry};

    const std::optional<uint256> name = sigsection::EntryCacheKey(check, GATE, Schemes());

    BOOST_REQUIRE(name.has_value());

    // The same entry, in another object, at any height of the same revision.
    const TxSignatureEntry copy = entry;
    const sigsection::EntryCheck same{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, payload, &copy};

    BOOST_CHECK(sigsection::EntryCacheKey(same, GATE, Schemes()) == name);
    BOOST_CHECK(sigsection::EntryCacheKey(check, GATE + 1000000, Schemes()) == name);

    // Not active: no name.
    BOOST_CHECK(!sigsection::EntryCacheKey(check, GATE - 1, Schemes()).has_value());

    // The network.
    const sigscheme::Dispatcher other_network = MakeDispatcher(OTHER_NETWORK);
    const std::optional<uint256> elsewhere = sigsection::EntryCacheKey(check, GATE, other_network);

    BOOST_CHECK(elsewhere.has_value() && elsewhere != name);

    // The revision: the same name up to the block before the second row's height, another from it.
    const sigscheme::Dispatcher two = TwoRevisions(sigscheme::SlhDsaSha2_128sHandler());
    const std::optional<uint256> later = sigsection::EntryCacheKey(check, GATE + 50, two);

    BOOST_CHECK(sigsection::EntryCacheKey(check, GATE + 49, two) == name);
    BOOST_CHECK(later.has_value() && later != name);
    BOOST_CHECK(sigsection::EntryCacheKey(check, GATE + 1000000, two) == later);

    // The role and the algorithm.
    const sigsection::EntryCheck staking{Algorithm::SLH_DSA_SHA2_128S, Role::STAKE, payload, &entry};
    const sigsection::EntryCheck lattice{Algorithm::ML_DSA_44, Role::OWN, payload, &entry};
    const std::optional<uint256> as_staking = sigsection::EntryCacheKey(staking, GATE, Schemes());
    const std::optional<uint256> as_lattice = sigsection::EntryCacheKey(lattice, GATE, Schemes());

    BOOST_CHECK(as_staking.has_value() && as_staking != name);
    BOOST_CHECK(as_lattice.has_value() && as_lattice != name && as_lattice != as_staking);

    // One bit of the payload, of the key and of the signature.
    uint256 other_payload = payload;
    *other_payload.begin() ^= 0x01;
    const sigsection::EntryCheck payload_changed{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, other_payload, &entry};

    TxSignatureEntry other_key = entry;
    other_key.public_key.back() ^= 0x01;
    const sigsection::EntryCheck key_changed{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, payload, &other_key};

    TxSignatureEntry other_signature = entry;
    other_signature.signature.back() ^= 0x01;
    const sigsection::EntryCheck signature_changed{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, payload, &other_signature};

    const std::optional<uint256> by_payload = sigsection::EntryCacheKey(payload_changed, GATE, Schemes());
    const std::optional<uint256> by_key = sigsection::EntryCacheKey(key_changed, GATE, Schemes());
    const std::optional<uint256> by_signature = sigsection::EntryCacheKey(signature_changed, GATE, Schemes());

    BOOST_CHECK(by_payload.has_value() && by_payload != name);
    BOOST_CHECK(by_key.has_value() && by_key != name);
    BOOST_CHECK(by_signature.has_value() && by_signature != name);
    BOOST_CHECK(by_payload != by_key && by_key != by_signature && by_payload != by_signature);
}

// An entry that verified is not verified again while the revision that judged it holds: the node
// verifies an entry when its transaction enters the pool and meets it again in a block. The next
// revision judges it for itself, once. A signature that does not verify is not remembered, and
// nothing remembered answers for another network, another role or a height where the algorithm is
// not active.
BOOST_AUTO_TEST_CASE(a_verified_entry_is_remembered_within_its_revision_and_no_further)
{
    const CountingSlhHandler counting;
    const sigscheme::Dispatcher dispatcher = TwoRevisions(counting);
    const Keys& keys = TestKeys();

    // A payload no other case signs, so that nothing is remembered for it when the case begins.
    const uint256 payload(Filled(32, 0xc7));
    TxSignatureEntry entry = Entry(keys.a, {0});

    BOOST_REQUIRE(dispatcher.Sign(Algorithm::SLH_DSA_SHA2_128S, Role::OWN, GATE, sigscheme::SignedKind::TRANSACTION,
                                  Span<const unsigned char>(payload.begin(), payload.size()), keys.a.secret,
                                  keys.a.pub, entry.signature)
                  == sigscheme::SignResult::OK);

    const sigsection::EntryCheck check{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, payload, &entry};

    // Signing verifies before it releases a signature, so the count starts from here.
    const int before = counting.m_verifications;

    BOOST_CHECK(sigsection::VerifyEntry(check, GATE, dispatcher));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 1);

    BOOST_CHECK(sigsection::VerifyEntry(check, GATE, dispatcher));
    BOOST_CHECK(sigsection::VerifyEntry(check, GATE + 49, dispatcher));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 1);

    // The second revision.
    BOOST_CHECK(sigsection::VerifyEntry(check, GATE + 50, dispatcher));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 2);

    BOOST_CHECK(sigsection::VerifyEntry(check, GATE + 1000, dispatcher));
    BOOST_CHECK(sigsection::VerifyEntry(check, GATE, dispatcher));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 2);

    // A signature that does not verify is asked of the handler each time.
    TxSignatureEntry bad = entry;
    bad.signature[100] ^= 0x01;
    const sigsection::EntryCheck bad_check{Algorithm::SLH_DSA_SHA2_128S, Role::OWN, payload, &bad};

    BOOST_CHECK(!sigsection::VerifyEntry(bad_check, GATE, dispatcher));
    BOOST_CHECK(!sigsection::VerifyEntry(bad_check, GATE, dispatcher));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 4);

    // Below the first row the algorithm is not active: the verdict is no, whatever is remembered,
    // and the handler is not asked.
    BOOST_CHECK(!sigsection::VerifyEntry(check, GATE - 1, dispatcher));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 4);

    // A key of this algorithm does not stake: remembered as an owner's, the entry is still refused
    // as a staker's.
    const sigsection::EntryCheck staking{Algorithm::SLH_DSA_SHA2_128S, Role::STAKE, payload, &entry};

    BOOST_CHECK(!sigsection::VerifyEntry(staking, GATE, dispatcher));

    // Another network judges for itself, and these bytes are no signature there.
    BOOST_CHECK(!sigsection::VerifyEntry(check, GATE, MakeDispatcher(OTHER_NETWORK)));
    BOOST_CHECK_EQUAL(counting.m_verifications - before, 4);
}

BOOST_AUTO_TEST_SUITE_END()
