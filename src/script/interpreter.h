// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_SCRIPT_INTERPRETER_H
#define BITCOIN_SCRIPT_INTERPRETER_H

#include "script/script.h"
#include "uint256.h"

#include <cstdint>
#include <vector>

class CTransaction;

//! Default -maxsigcachesize, in entries. Historically 10 MB of cache at
//! roughly SIG_CACHE_ENTRY_BYTES per entry. A block admits at most 20,000
//! signature operations, so this holds well over a block's worth.
static constexpr int64_t DEFAULT_MAX_SIG_CACHE_SIZE = 50000;

//! Approximate resident cost of one cache entry: a 32-byte hash, a ~72-byte
//! signature and a ~33-byte pubkey, plus the set node and the two vector
//! allocations that carry them.
static constexpr int64_t SIG_CACHE_ENTRY_BYTES = 200;

//! Ceiling on what -maxsigcachesize may ask for. Not a tuning knob -- it is
//! there so an operator typo cannot size an unbounded in-memory set. Well
//! above any useful setting: 512 MB is 50x the default cache.
static constexpr int64_t MAX_SIG_CACHE_BYTES = 512 * 1024 * 1024;
static constexpr int64_t MAX_SIG_CACHE_ENTRIES = MAX_SIG_CACHE_BYTES / SIG_CACHE_ENTRY_BYTES;

//! Resolve -maxsigcachesize into an entry count, clamped to
//! MAX_SIG_CACHE_ENTRIES. Zero or negative disables the cache and yields 0.
//! Declared here so the clamp can be tested directly; the cache itself is
//! file-local to interpreter.cpp.
int64_t ResolveMaxSigCacheSize();

//! The signature cache also remembers verdicts that are not on a signature in a script. A caller that can
//! name everything its verdict depends on by one hash remembers a verification that succeeded under that
//! hash (RememberVerified()) and asks for it later (IsRememberedVerified()). Such verdicts are kept apart
//! from those on script signatures, and -maxsigcachesize bounds the two kinds together.
bool IsRememberedVerified(const uint256& key);
void RememberVerified(const uint256& key);

//! What the check opcodes ask while the script of a script address runs (block version 16). Such a
//! script names a key by its 32-byte identifier, and a key's signature is in the transaction's
//! signature section, verified once for the whole transaction. So a check there verifies nothing: it
//! asks whether an entry of the key named lists the input the script runs for.
class KeyIdentifierChecker
{
public:
    virtual ~KeyIdentifierChecker() = default;

    //! Whether a signature entry whose key has the identifier lists the input the script runs for.
    //! An implementation records that the input used the entry.
    virtual bool EntryListsInput(const uint256& key_id) = 0;
};

//! \param id_checker Given only for the script of a script address. The four check opcodes then take
//! key identifiers and no signatures: OP_CHECKSIG takes one identifier, and OP_CHECKMULTISIG takes the
//! count of identifiers, the identifiers and the number required, with no further item. Without it
//! every opcode is what it always was.
bool EvalScript(std::vector<std::vector<unsigned char>>& stack, const CScript& script, unsigned int flags, const CTransaction& txTo, unsigned int nIn, KeyIdentifierChecker* id_checker = nullptr);

//! Run the script of a script address for one input: the arguments go on the stack, first to last,
//! and the script must end with exactly one value on the stack, and that value true.
bool VerifyScriptAddressScript(const CScript& script, const std::vector<std::vector<unsigned char>>& arguments, unsigned int flags, const CTransaction& txTo, unsigned int nIn, KeyIdentifierChecker& id_checker);
uint256 SignatureHash(CScript scriptCode, const CTransaction& txTo, unsigned int nIn, int nHashType);
bool CheckSig(std::vector<unsigned char> vchSig, std::vector<unsigned char> vchPubKey, CScript scriptCode, const CTransaction& txTo, unsigned int nIn);
bool CheckSignatureEncoding(const std::vector<unsigned char>& vchSig, unsigned int flags);
bool VerifyScript(const CScript& scriptSig, const CScript& scriptPubKey, unsigned int flags, const CTransaction& txTo, unsigned int nIn);
bool VerifySignature(const CTransaction& txFrom, const CTransaction& txTo, unsigned int flags, unsigned int nIn, int nHashType);

#endif
