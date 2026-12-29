// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <consensus/sigsection.h>

#include <hash.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <script/standard.h>
#include <serialize.h>
#include <span.h>
#include <version.h>

#include <algorithm>
#include <map>
#include <optional>

namespace sigsection {
namespace {

enum class InputKind
{
    OLD,      //!< Spends a coin of an earlier shape: judged by its input script, as it always was.
    TWO_PART, //!< Spends a coin at a two-part address.
    SCRIPT,   //!< Spends a coin at a script address.
};

struct InputClass
{
    InputKind kind{InputKind::OLD};
    uint256 address_hash; //!< The 32 bytes the coin's script carries, for a coin of a new shape.
    size_t address{0};    //!< The place of that address in the section's list.
};

//! Answers the check opcodes of one script run from the section's entries, and records which
//! positions the run used.
class EntryLookup final : public KeyIdentifierChecker
{
public:
    EntryLookup(const TxSignatureSection& section,
                const std::map<uint256, size_t>& entry_of_key_id,
                std::vector<std::vector<bool>>& used,
                const uint32_t input)
        : m_section(section), m_entry_of_key_id(entry_of_key_id), m_used(used), m_input(input)
    {
    }

    bool EntryListsInput(const uint256& key_id) override
    {
        const auto found = m_entry_of_key_id.find(key_id);

        if (found == m_entry_of_key_id.end()) {
            return false;
        }

        const std::vector<uint32_t>& inputs = m_section.entries[found->second].inputs;
        const auto position = std::lower_bound(inputs.begin(), inputs.end(), m_input);

        if (position == inputs.end() || *position != m_input) {
            return false;
        }

        m_used[found->second][position - inputs.begin()] = true;

        return true;
    }

private:
    const TxSignatureSection& m_section;
    const std::map<uint256, size_t>& m_entry_of_key_id;
    std::vector<std::vector<bool>>& m_used;
    const uint32_t m_input;
};

bool Refuse(std::string& reason, const char* const why)
{
    reason = why;

    return false;
}

} // anonymous namespace

TxDigests ComputeTxDigests(const CTransaction& tx, const std::vector<CTxOut>& coins)
{
    TxDigests digests;

    // The base part is written as a transaction is written to be hashed (SER_GETHASH, the form its
    // identifier is the hash of), with no section and with every input's script empty: a signature in
    // an input's script is made beside the entries, and an entry does not cover it. A contract's
    // payload is in that form as the payload is written to be hashed.
    CMutableTransaction base = CMutableTransaction::BasePartOf(tx);

    for (CTxIn& input : base.vin) {
        input.scriptSig.clear();
    }

    CHashWriter base_writer(SER_GETHASH, PROTOCOL_VERSION);
    base_writer << base;
    digests.base_part = base_writer.GetSHA256();

    // A coin is written as an output is, its script with its length, so two different lists of
    // coins cannot give the same bytes.
    CHashWriter coin_writer(SER_GETHASH, PROTOCOL_VERSION);

    for (const CTxOut& coin : coins) {
        coin_writer << coin;
    }

    digests.coins = coin_writer.GetSHA256();

    // From the count of addresses up to the count of entries: every address, with each script and
    // each argument and their written lengths.
    CHashWriter address_writer(SER_GETHASH, PROTOCOL_VERSION);

    if (tx.sig_section.has_value()) {
        address_writer << tx.sig_section->addresses;
    } else {
        address_writer << std::vector<TxShownAddress>();
    }

    digests.addresses = address_writer.GetSHA256();

    return digests;
}

uint256 EntryPayload(const TxDigests& digests, const std::vector<uint32_t>& inputs)
{
    CHashWriter writer = TaggedHash("Gridcoin/sighash");

    writer << digests.base_part << digests.coins << digests.addresses;
    WriteCompactSize(writer, inputs.size());

    for (const uint32_t position : inputs) {
        WriteCompactSize(writer, position);
    }

    return writer.GetSHA256();
}

bool CheckInputs(const CTransaction& tx,
                 const std::vector<CTxOut>& coins,
                 const int height,
                 const unsigned int script_flags,
                 const sigscheme::Dispatcher& dispatcher,
                 InputsResult& result,
                 std::string& reason)
{
    result.new_form.clear();
    result.to_verify.clear();

    if (coins.size() != tx.vin.size()) {
        return Refuse(reason, "bad-txns-sigsection-coins");
    }

    // What each input spends.
    std::vector<InputClass> inputs(tx.vin.size());
    bool any_new_form = false;

    for (size_t i = 0; i < tx.vin.size(); ++i) {
        txnouttype type;
        std::vector<std::vector<unsigned char>> solutions;

        if (!Solver(coins[i].scriptPubKey, type, solutions)) {
            continue;
        }

        if (type == TX_TWO_PART_ADDRESS) {
            inputs[i].kind = InputKind::TWO_PART;
        } else if (type == TX_SCRIPT_ADDRESS) {
            inputs[i].kind = InputKind::SCRIPT;
        } else {
            continue;
        }

        inputs[i].address_hash = uint256(solutions[0]);
        any_new_form = true;

        if (!tx.vin[i].scriptSig.empty()) {
            return Refuse(reason, "bad-txns-new-form-input-script");
        }
    }

    // A transaction holds a section exactly when it spends a coin of a new shape.
    if (!any_new_form) {
        if (tx.sig_section.has_value()) {
            return Refuse(reason, "bad-txns-sigsection-no-new-form-input");
        }

        result.new_form.assign(tx.vin.size(), false);

        return true;
    }

    if (!tx.sig_section.has_value()) {
        return Refuse(reason, "bad-txns-new-form-input-no-sigsection");
    }

    // A block cannot yet be signed by the staking key of a coin of a new shape.
    if (tx.IsCoinStake()) {
        return Refuse(reason, "bad-txns-new-form-coinstake");
    }

    const TxSignatureSection& section = *tx.sig_section;

    // The script engine's own limits, for what a section puts on the stack before a script runs:
    // the engine measures only what a script itself pushes.
    for (const TxShownAddress& shown : section.addresses) {
        if (const TxShownScriptAddress* const script = shown.Script()) {
            if (script->script.size() > static_cast<size_t>(MAX_SCRIPT_SIZE)) {
                return Refuse(reason, "bad-txns-sigsection-script-size");
            }

            if (script->arguments.size() > MAX_STACK_SIZE) {
                return Refuse(reason, "bad-txns-sigsection-argument-count");
            }

            for (const std::vector<unsigned char>& argument : script->arguments) {
                if (argument.size() > MAX_SCRIPT_ELEMENT_SIZE) {
                    return Refuse(reason, "bad-txns-sigsection-argument-size");
                }
            }
        }
    }

    // The addresses shown are the distinct new addresses the inputs spend, each once, in the order
    // of the first input that spends each, and each hashes to the 32 bytes of its coins.
    {
        std::map<std::pair<InputKind, uint256>, size_t> place_of_address;

        for (InputClass& input : inputs) {
            if (input.kind == InputKind::OLD) {
                continue;
            }

            const auto [place, first_use] =
                place_of_address.emplace(std::make_pair(input.kind, input.address_hash), place_of_address.size());

            input.address = place->second;

            if (!first_use) {
                continue;
            }

            if (input.address >= section.addresses.size()) {
                return Refuse(reason, "bad-txns-sigsection-address-missing");
            }

            const TxShownAddress& shown = section.addresses[input.address];

            if (input.kind == InputKind::TWO_PART) {
                const TxShownTwoPartAddress* const two_part = shown.TwoPart();

                if (two_part == nullptr
                    || TwoPartAddressHash(dispatcher.Network(), two_part->owner_key_id, two_part->staker_part)
                           != TwoPartAddressHash(input.address_hash))
                {
                    return Refuse(reason, "bad-txns-sigsection-address-mismatch");
                }
            } else {
                const TxShownScriptAddress* const script = shown.Script();

                if (script == nullptr
                    || ScriptAddressHash(dispatcher.Network(), script->script) != ScriptAddressHash(input.address_hash))
                {
                    return Refuse(reason, "bad-txns-sigsection-address-mismatch");
                }
            }
        }

        if (section.addresses.size() != place_of_address.size()) {
            return Refuse(reason, "bad-txns-sigsection-address-extra");
        }
    }

    // The entries: their order, their algorithms and their lists.
    std::map<uint256, size_t> entry_of_key_id;
    std::vector<uint32_t> listed_by(tx.vin.size(), 0);
    std::vector<std::vector<bool>> used(section.entries.size());

    for (size_t e = 0; e < section.entries.size(); ++e) {
        const TxSignatureEntry& entry = section.entries[e];

        if (e > 0) {
            const TxSignatureEntry& before = section.entries[e - 1];

            // By algorithm tag, then by key, compared as bytes. Keys of one tag have one length.
            const bool ascending = before.algorithm != entry.algorithm
                ? static_cast<uint8_t>(before.algorithm) < static_cast<uint8_t>(entry.algorithm)
                : before.public_key < entry.public_key;

            if (!ascending) {
                return Refuse(reason, "bad-txns-sigsection-entry-order");
            }
        }

        // Every use of an entry in this release is by an owner's key.
        if (!dispatcher.MayServe(entry.algorithm, sigscheme::Role::OWN, height)) {
            return Refuse(reason, "bad-txns-sigsection-entry-algorithm");
        }

        const std::optional<uint256> key_id =
            sigscheme::KeyIdentifier(dispatcher.Network(), entry.algorithm, entry.public_key);

        if (!key_id || !entry_of_key_id.emplace(*key_id, e).second) {
            return Refuse(reason, "bad-txns-sigsection-entry-key");
        }

        if (entry.inputs.empty()) {
            return Refuse(reason, "bad-txns-sigsection-entry-empty");
        }

        for (size_t p = 0; p < entry.inputs.size(); ++p) {
            const uint32_t position = entry.inputs[p];

            if (p > 0 && entry.inputs[p - 1] >= position) {
                return Refuse(reason, "bad-txns-sigsection-entry-positions");
            }

            if (position >= tx.vin.size() || inputs[position].kind == InputKind::OLD) {
                return Refuse(reason, "bad-txns-sigsection-entry-position");
            }

            ++listed_by[position];
        }

        used[e].assign(entry.inputs.size(), false);
    }

    // Each input of a new shape is satisfied by the section.
    for (size_t i = 0; i < tx.vin.size(); ++i) {
        const InputClass& input = inputs[i];

        if (input.kind == InputKind::OLD) {
            continue;
        }

        EntryLookup lookup(section, entry_of_key_id, used, static_cast<uint32_t>(i));
        const TxShownAddress& shown = section.addresses[input.address];

        if (input.kind == InputKind::TWO_PART) {
            // Exactly one entry lists the input, and it is the owner's.
            if (listed_by[i] != 1 || !lookup.EntryListsInput(shown.TwoPart()->owner_key_id)) {
                return Refuse(reason, "bad-txns-sigsection-two-part-input");
            }
        } else {
            const TxShownScriptAddress& script = *shown.Script();

            if (!VerifyScriptAddressScript(script.script, script.arguments, script_flags, tx,
                                           static_cast<unsigned int>(i), lookup))
            {
                return Refuse(reason, "bad-txns-sigsection-script-input");
            }
        }
    }

    // No entry is left over: every position on every list was used by that entry's key.
    for (const std::vector<bool>& used_by_entry : used) {
        if (std::find(used_by_entry.begin(), used_by_entry.end(), false) != used_by_entry.end()) {
            return Refuse(reason, "bad-txns-sigsection-entry-unused");
        }
    }

    result.new_form.resize(tx.vin.size());

    for (size_t i = 0; i < tx.vin.size(); ++i) {
        result.new_form[i] = inputs[i].kind != InputKind::OLD;
    }

    const TxDigests digests = ComputeTxDigests(tx, coins);

    result.to_verify.reserve(section.entries.size());

    for (const TxSignatureEntry& entry : section.entries) {
        result.to_verify.push_back({entry.algorithm, sigscheme::Role::OWN, EntryPayload(digests, entry.inputs), &entry});
    }

    return true;
}

std::optional<uint256> EntryCacheKey(const EntryCheck& check, const int height, const sigscheme::Dispatcher& dispatcher)
{
    const std::optional<int> revision_height = dispatcher.RevisionHeight(check.algorithm, height);

    if (!revision_height.has_value()) {
        return std::nullopt;
    }

    CHashWriter writer = TaggedHash("Gridcoin/cache/entry");

    writer.write(MakeByteSpan(dispatcher.Network()));
    writer << static_cast<uint8_t>(check.algorithm) << static_cast<uint8_t>(check.role)
           << static_cast<int32_t>(*revision_height) << check.payload;
    // The key and the signature, each with its length, so that no two pairs give the same bytes.
    writer << check.entry->public_key << check.entry->signature;

    return writer.GetSHA256();
}

bool VerifyEntry(const EntryCheck& check, const int height, const sigscheme::Dispatcher& dispatcher)
{
    const std::optional<uint256> cache_key = EntryCacheKey(check, height, dispatcher);

    if (cache_key.has_value() && IsRememberedVerified(*cache_key)) {
        return true;
    }

    if (!dispatcher.Verify(check.algorithm,
                           check.role,
                           height,
                           sigscheme::SignedKind::TRANSACTION,
                           Span<const unsigned char>(check.payload.begin(), check.payload.size()),
                           check.entry->public_key,
                           check.entry->signature))
    {
        return false;
    }

    if (cache_key.has_value()) {
        RememberVerified(*cache_key);
    }

    return true;
}

} // namespace sigsection
