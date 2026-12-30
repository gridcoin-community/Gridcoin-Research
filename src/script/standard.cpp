// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "script/standard.h"
#include "keystore.h"
#include "key.h"

using namespace std;

//
// Return public keys or hashes from scriptPubKey, for 'standard' transaction types.
//
bool Solver(const CScript& scriptPubKey, txnouttype& typeRet, vector<vector<unsigned char> >& vSolutionsRet)
{
    // Templates
    static multimap<txnouttype, CScript> mTemplates;
    if (mTemplates.empty())
    {
        // Standard tx, sender provides pubkey, receiver adds signature
        mTemplates.insert(make_pair(TX_PUBKEY, CScript() << OP_PUBKEY << OP_CHECKSIG));

        // Bitcoin address tx, sender provides hash of pubkey, receiver provides signature and pubkey
        mTemplates.insert(make_pair(TX_PUBKEYHASH, CScript() << OP_DUP << OP_HASH160 << OP_PUBKEYHASH << OP_EQUALVERIFY << OP_CHECKSIG));

        // Sender provides N pubkeys, receivers provides M signatures
        mTemplates.insert(make_pair(TX_MULTISIG, CScript() << OP_SMALLINTEGER << OP_PUBKEYS << OP_SMALLINTEGER << OP_CHECKMULTISIG));

        // Empty, provably prunable, data-carrying output
        mTemplates.insert(make_pair(TX_NULL_DATA, CScript() << OP_RETURN << OP_SMALLDATA));
        mTemplates.insert(make_pair(TX_NULL_DATA, CScript() << OP_RETURN));
    }

    // Shortcut for pay-to-script-hash, which are more constrained than the other types:
    // it is always OP_HASH160 20 [20 byte hash] OP_EQUAL
    if (scriptPubKey.IsPayToScriptHash())
    {
        typeRet = TX_SCRIPTHASH;
        vector<unsigned char> hashBytes(scriptPubKey.begin()+2, scriptPubKey.begin()+22);
        vSolutionsRet.push_back(hashBytes);
        return true;
    }

    // The two post-quantum address shapes are constrained in the same way: OP_1 for a two-part address or
    // OP_2 for a script address, then one push of the address's 32-byte hash, and nothing after it.
    if (scriptPubKey.size() == 2 + POST_QUANTUM_ADDRESS_HASH_SIZE
        && (scriptPubKey[0] == OP_1 || scriptPubKey[0] == OP_2)
        && scriptPubKey[1] == POST_QUANTUM_ADDRESS_HASH_SIZE)
    {
        typeRet = scriptPubKey[0] == OP_1 ? TX_TWO_PART_ADDRESS : TX_SCRIPT_ADDRESS;
        vSolutionsRet.emplace_back(scriptPubKey.begin() + 2, scriptPubKey.end());
        return true;
    }

    // Scan templates
    const CScript& script1 = scriptPubKey;
    for (auto const& tplate : mTemplates)
    {
        const CScript& script2 = tplate.second;
        vSolutionsRet.clear();

        opcodetype opcode1, opcode2;
        vector<unsigned char> vch1, vch2;

        // Compare
        CScript::const_iterator pc1 = script1.begin();
        CScript::const_iterator pc2 = script2.begin();
        while (true)
        {
            if (pc1 == script1.end() && pc2 == script2.end())
            {
                // Found a match
                typeRet = tplate.first;
                if (typeRet == TX_MULTISIG)
                {
                    // Additional checks for TX_MULTISIG:
                    unsigned char m = vSolutionsRet.front()[0];
                    unsigned char n = vSolutionsRet.back()[0];
                    if (m < 1 || n < 1 || m > n || vSolutionsRet.size()-2 != n)
                        return false;
                }
                return true;
            }
            if (!script1.GetOp(pc1, opcode1, vch1))
                break;
            if (!script2.GetOp(pc2, opcode2, vch2))
                break;

            // Template matching opcodes:
            if (opcode2 == OP_PUBKEYS)
            {
                while (vch1.size() >= 33 && vch1.size() <= 120)
                {
                    vSolutionsRet.push_back(vch1);
                    if (!script1.GetOp(pc1, opcode1, vch1))
                        break;
                }
                if (!script2.GetOp(pc2, opcode2, vch2))
                    break;
                // Normal situation is to fall through
                // to other if/else statements
            }

            if (opcode2 == OP_PUBKEY)
            {
                if (vch1.size() < 33 || vch1.size() > 120)
                    break;
                vSolutionsRet.push_back(vch1);
            }
            else if (opcode2 == OP_PUBKEYHASH)
            {
                if (vch1.size() != sizeof(uint160))
                    break;
                vSolutionsRet.push_back(vch1);
            }
            else if (opcode2 == OP_SMALLINTEGER)
            {   // Single-byte small integer pushed onto vSolutions
                if (opcode1 == OP_0 ||
                    (opcode1 >= OP_1 && opcode1 <= OP_16))
                {
                    char n = (char)CScript::DecodeOP_N(opcode1);
                    vSolutionsRet.push_back(valtype(1, n));
                }
                else
                    break;
            }
            else if (opcode2 == OP_SMALLDATA)
            {
                // small pushdata, <= MAX_OP_RETURN_RELAY bytes
                if (vch1.size() > MAX_OP_RETURN_RELAY)
                    break;
            }
            else if (opcode1 != opcode2 || vch1 != vch2)
            {
                // Others must match exactly
                break;
            }
        }
    }

    vSolutionsRet.clear();
    typeRet = TX_NONSTANDARD;
    return false;
}

namespace {
//! Read a count of the multisignature template of a script address: the opcode of a number from 1 to
//! 16, or a push of the one byte 17 to 20.
bool ReadKeyIdMultisigCount(const opcodetype opcode, const std::vector<unsigned char>& data, int& count_out)
{
    if (opcode >= OP_1 && opcode <= OP_16) {
        count_out = CScript::DecodeOP_N(opcode);

        return true;
    }

    if (opcode == 0x01 && data.size() == 1 && data[0] > 16 && data[0] <= MAX_KEY_IDS_PER_MULTISIG) {
        count_out = data[0];

        return true;
    }

    return false;
}
} // anonymous namespace

bool MatchKeyIdMultisig(const CScript& script, int& required_out, std::vector<uint256>& key_ids_out)
{
    CScript::const_iterator pc = script.begin();
    opcodetype opcode;
    std::vector<unsigned char> data;
    int required = 0;
    int count = 0;
    std::vector<uint256> key_ids;

    if (!script.GetOp(pc, opcode, data) || !ReadKeyIdMultisigCount(opcode, data, required)) {
        return false;
    }

    // The identifiers, each a push of 32 bytes by the opcode that pushes 32, up to the count that
    // follows them.
    while (script.GetOp(pc, opcode, data) && opcode == uint256::size() && data.size() == uint256::size()) {
        key_ids.emplace_back(data);
    }

    // The loop ended on the item after the last identifier: the count of them, which is read as no
    // more than MAX_KEY_IDS_PER_MULTISIG and so bounds the identifiers.
    if (!ReadKeyIdMultisigCount(opcode, data, count)) {
        return false;
    }

    if (key_ids.empty() || static_cast<size_t>(count) != key_ids.size() || required > count) {
        return false;
    }

    if (!script.GetOp(pc, opcode, data) || opcode != OP_CHECKMULTISIG || pc != script.end()) {
        return false;
    }

    required_out = required;
    key_ids_out = std::move(key_ids);

    return true;
}

int ScriptSigArgsExpected(txnouttype t, const std::vector<std::vector<unsigned char> >& vSolutions)
{
    switch (t)
    {
    case TX_NONSTANDARD:
        return -1; // Note, this was empty (that's -1);
    case TX_NULL_DATA:
        return -1;
        // Script Sig Args Expected:  Bitcoin=-1, PPCoin=1
    case TX_PUBKEY:
        return 1;
    case TX_PUBKEYHASH:
        return 2;
    case TX_MULTISIG:
        if (vSolutions.size() < 1 || vSolutions[0].size() < 1)
            return -1;
        return vSolutions[0][0] + 1;
    case TX_SCRIPTHASH:
        return 1; // doesn't include args needed by the script
    case TX_TWO_PART_ADDRESS:
    case TX_SCRIPT_ADDRESS:
        return -1; // Not spent by an input script.
    }
    return -1;
}

unsigned int HaveKeys(const vector<valtype>& pubkeys, const SigningProvider& provider)
{
    unsigned int nResult = 0;
    for (auto const& pubkey : pubkeys)
    {
        CKeyID keyID = CPubKey(pubkey).GetID();
        if (provider.HaveKey(keyID))
            ++nResult;
    }
    return nResult;
}

class IsMineVisitor
{
private:
    const SigningProvider *provider;
public:
    IsMineVisitor(const SigningProvider *providerIn) : provider(providerIn) { }
    bool operator()(const CNoDestination &dest) const { return false; }
    bool operator()(const CKeyID &keyID) const { return provider->HaveKey(keyID); }
    bool operator()(const CScriptID &scriptID) const { return provider->HaveCScript(scriptID); }
    // A signing provider holds no key of a post-quantum algorithm yet.
    bool operator()(const TwoPartAddressHash &hash) const { return false; }
    bool operator()(const ScriptAddressHash &hash) const { return false; }
};

isminetype IsMine(const SigningProvider &provider, const CTxDestination &dest)
{
    if (std::visit(IsMineVisitor(&provider), dest))
    {
        return ISMINE_SPENDABLE;
    }
    return ISMINE_NO;
}

IsMineResult IsMineInner(const SigningProvider &provider, const CScript& scriptPubKey)
{
    IsMineResult ret = IsMineResult::NO;

    vector<valtype> vSolutions;
    txnouttype whichType;
    if (!Solver(scriptPubKey, whichType, vSolutions))
        return ret;

    CKeyID keyID;
    switch (whichType)
    {
    case TX_NONSTANDARD:
    case TX_NULL_DATA:
        break;
    case TX_TWO_PART_ADDRESS:
    case TX_SCRIPT_ADDRESS:
        // A signing provider holds no key of a post-quantum algorithm yet.
        break;
    case TX_PUBKEY:
        keyID = CPubKey(vSolutions[0]).GetID();
        if (provider.HaveKey(keyID)) {
            ret = std::max(ret, IsMineResult::SPENDABLE);
        }
        break;
    case TX_PUBKEYHASH:
        keyID = CKeyID(uint160(vSolutions[0]));
        if (provider.HaveKey(keyID)) {
            ret = std::max(ret, IsMineResult::SPENDABLE);
        }
        break;
    case TX_SCRIPTHASH:
    {
        CScript subscript;
        if (provider.GetCScript(CScriptID(uint160(vSolutions[0])), subscript)) {
            ret = std::max(ret, IsMineInner(provider, subscript));
        }
        break;
    }
    case TX_MULTISIG:
    {
        // Only consider transactions "mine" if we own ALL the
        // keys involved. multi-signature transactions that are
        // partially owned (somebody else has a key that can spend
        // them) enable spend-out-from-under-you attacks, especially
        // in shared-wallet situations.
        vector<valtype> keys(vSolutions.begin()+1, vSolutions.begin()+vSolutions.size()-1);
        if (HaveKeys(keys, provider) == keys.size()) {
            ret = std::max(ret, IsMineResult::SPENDABLE);
        }
        break;
    }
    }
    // TODO: Watch-only addresses
    return ret;
}

isminetype IsMine(const SigningProvider &provider, const CScript& scriptPubKey)
{
    switch (IsMineInner(provider, scriptPubKey)) {
    case IsMineResult::NO:
        return ISMINE_NO;
    case IsMineResult::WATCH_ONLY:
        return ISMINE_WATCH_ONLY;
    case IsMineResult::SPENDABLE:
        return ISMINE_SPENDABLE;
    }
    assert(false);
}

bool ExtractDestination(const CScript& scriptPubKey, CTxDestination& addressRet)
{
    vector<valtype> vSolutions;
    txnouttype whichType;
    if (!Solver(scriptPubKey, whichType, vSolutions))
        return false;

    if (whichType == TX_NULL_DATA)
        return false;

    if (whichType == TX_PUBKEY)
    {
        addressRet = CPubKey(vSolutions[0]).GetID();
        return true;
    }
    else if (whichType == TX_PUBKEYHASH)
    {
        addressRet = CKeyID(uint160(vSolutions[0]));
        return true;
    }
    else if (whichType == TX_SCRIPTHASH)
    {
        addressRet = CScriptID(uint160(vSolutions[0]));
        return true;
    }
    else if (whichType == TX_TWO_PART_ADDRESS)
    {
        addressRet = TwoPartAddressHash(uint256(vSolutions[0]));
        return true;
    }
    else if (whichType == TX_SCRIPT_ADDRESS)
    {
        addressRet = ScriptAddressHash(uint256(vSolutions[0]));
        return true;
    }
    // Multisig txns have more than one address...
    return false;
}

class CAffectedKeysVisitor {
private:
    const SigningProvider &provider;
    std::vector<CKeyID> &vKeys;

public:
    CAffectedKeysVisitor(const SigningProvider &providerIn, std::vector<CKeyID> &vKeysIn) : provider(providerIn), vKeys(vKeysIn) {}

    void Process(const CScript &script) {
        txnouttype type;
        std::vector<CTxDestination> vDest;
        int nRequired;
        if (ExtractDestinations(script, type, vDest, nRequired)) {
            for (auto const &dest : vDest)
                std::visit(*this, dest);
        }
    }

    void operator()(const CKeyID &keyId) {
        if (provider.HaveKey(keyId))
            vKeys.push_back(keyId);
    }

    void operator()(const CScriptID &scriptId) {
        CScript script;
        if (provider.GetCScript(scriptId, script))
            Process(script);
    }

    void operator()(const CNoDestination &none) {}

    // A signing provider holds no key of a post-quantum algorithm yet.
    void operator()(const TwoPartAddressHash &hash) {}
    void operator()(const ScriptAddressHash &hash) {}
};


void ExtractAffectedKeys(const SigningProvider &provider, const CScript& scriptPubKey, std::vector<CKeyID> &vKeys) {
    CAffectedKeysVisitor(provider, vKeys).Process(scriptPubKey);
}

bool ExtractDestinations(const CScript& scriptPubKey, txnouttype& typeRet, vector<CTxDestination>& addressRet, int& nRequiredRet)
{
    addressRet.clear();
    typeRet = TX_NONSTANDARD;
    vector<valtype> vSolutions;
    if (!Solver(scriptPubKey, typeRet, vSolutions))
        return false;
    if (typeRet == TX_NULL_DATA)
    {
        // This is data, not addresses
        return false;
    }

    if (typeRet == TX_MULTISIG)
    {
        nRequiredRet = vSolutions.front()[0];
        for (unsigned int i = 1; i < vSolutions.size()-1; i++)
        {
            CTxDestination address = CPubKey(vSolutions[i]).GetID();
            addressRet.push_back(address);
        }
    }
    else
    {
        nRequiredRet = 1;
        CTxDestination address;
        if (!ExtractDestination(scriptPubKey, address))
           return false;
        addressRet.push_back(address);
    }

    return true;
}
