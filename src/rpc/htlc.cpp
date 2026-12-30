// Copyright (c) 2024-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "htlc.h"
#include "init.h"
#include "txmempool.h"
#include <key_io.h>
#include "net_processing.h"
#include "policy/fees.h"
#include "primitives/transaction.h"
#include "rpc/protocol.h"
#include "rpc/util.h"
#include "server.h"
#include "sigscheme_node.h"
#include "streams.h"
#include "txdb.h"
#include "validation.h"
#include "wallet/wallet.h"

#include <limits>
#include <univalue.h>

using namespace std;

extern uint256 SignatureHash(CScript scriptCode, const CTransaction& txTo, unsigned int nIn, int nHashType);

static const RPCHelpMan createhtlc_help{
    "createhtlc",
    "Create a Hash Time-Locked Contract.\n"
    "\n"
    "Returns a JSON object with the P2SH address and redeem script. "
    "If amount is provided, funds the HTLC with a transaction.\n"
    "\n"
    "The receiver and the sender are each given as an address whose key is in this wallet, or as a public key in hex. "
    "Give a public key in the form validateaddress shows in the wallet that holds the key, because claimhtlc and "
    "refundhtlc find a key by that form. To fund the contract, the wallet must hold the sender's key.\n"
    "\n"
    "The contract takes a preimage of 32 bytes and no other size, so make the hash from a preimage of 32 bytes. A "
    "contract on another chain that is made for the same hash must take a preimage of 32 bytes and no other size "
    "too. For the same receiver, sender, hash and timeout, the address differs from the one an earlier version "
    "gave. claimhtlc and refundhtlc spend a contract an earlier version made as before.\n"
    "\n"
    "Before relying on a contract another wallet made or funded, make it in this wallet with the same receiver, "
    "sender, hash and timeout, and compare the address. Keep the redeem script with the wallet's backups. claimhtlc "
    "and refundhtlc need it in the wallet, and addredeemscript loads it.\n"
    "\n"
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"receiver", RPCArg::Type::STR, RPCArg::Optional::NO, "Address or public key in hex of the receiver (claim path)."},
        {"sender", RPCArg::Type::STR, RPCArg::Optional::NO, "Address or public key in hex of the sender (refund path)."},
        {"hash_hex", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "SHA256 hash of the 32-byte preimage (64 hex chars)."},
        {"timeout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Absolute locktime for the refund path, from 17 to 4294967295."},
        {"amount", RPCArg::Type::AMOUNT, RPCArg::Optional::OMITTED, "Amount in GRC to fund the HTLC."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "HTLC detail object including p2sh address, redeem_script, and optional fund tx."}}},
    RPCExamples{
        HelpExampleCli("createhtlc", "\"<receiver_pubkey_hex>\" \"send_addr\" \"<64-hex-hash>\" 500000 100") +
        HelpExampleRpc("createhtlc", "\"<receiver_pubkey_hex>\", \"send_addr\", \"<64-hex-hash>\", 500000, 100")},
};
const RPCHelpMan& createhtlc_helpman() { return createhtlc_help; }

//!
//! \brief The public key of a party to a contract, given as an address whose key is in the wallet or as a public key
//! in hex.
//!
//! \param arg   The address or the public key in hex.
//! \param party "Receiver" or "Sender", for the error messages.
//!
static CPubKey HTLCPartyKey(const std::string& arg, const std::string& party)
{
    const CTxDestination dest = DecodeDestination(arg);

    if (IsValidDestination(dest)) {
        const CKeyID* keyid = std::get_if<CKeyID>(&dest);
        if (!keyid)
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, party + " must be a pubkey hash address");

        CPubKey pubkey;
        if (!pwalletMain->GetPubKey(*keyid, pubkey))
            throw JSONRPCError(RPC_WALLET_ERROR, party + " public key not found in wallet. "
                               "Give the public key in hex for an address of another wallet.");

        return pubkey;
    }

    if (!IsHex(arg))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid " + ToLower(party) + " address or public key");

    const CPubKey pubkey(ParseHex(arg));

    // The script rules of block version 15 take a public key of 33 bytes, or of 65 bytes that start with 04. A key
    // that is not a point on the curve verifies no signature.
    if (!pubkey.IsFullyValid() || !(pubkey.IsCompressed() || pubkey[0] == 0x04))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, party + " public key is not valid");

    return pubkey;
}

UniValue createhtlc(const UniValue& params)
{
    // Declared before the guard so it announces after it releases: SendMoney
    // reaches CommitTransaction, whose relay path takes a peer's cs_inventory
    // while SendMessages takes cs_inventory and then cs_wallet (#3391).
    DeferredRelay relay;

    LOCK2(cs_main, pwalletMain->cs_wallet);

    const CPubKey receiver_pubkey = HTLCPartyKey(params[0].get_str(), "Receiver");
    const CPubKey sender_pubkey = HTLCPartyKey(params[1].get_str(), "Sender");

    // The sender's key signs the refund.
    if (params.size() > 4 && !pwalletMain->HaveKey(sender_pubkey.GetID()))
        throw JSONRPCError(RPC_WALLET_ERROR, "The wallet must hold the sender's key to fund the contract");

    // Parse hash
    string strHash = params[2].get_str();
    if (strHash.size() != 64)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Hash must be 64 hex characters (32 bytes)");
    vector<unsigned char> hash = ParseHex(strHash);
    if (hash.size() != 32)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Hash must be 32 bytes");

    // Parse timeout
    int64_t timeout = params[3].get_int64();

    // CreateHTLCScript() pushes a timeout of 1 to 16 as one byte of data. The script rules of block version 15 take
    // a number of 1 to 16 only as OP_1 to OP_16.
    if (timeout < 17)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Timeout must be at least 17");

    // A refund carries the timeout as its lock time, which has 32 bits.
    if (timeout > std::numeric_limits<uint32_t>::max())
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Timeout must be at most 4294967295");

    // Create the HTLC redeem script
    CScript redeemScript = CreateHTLCScript(hash, receiver_pubkey, sender_pubkey, timeout, HTLCForm::SECRET_32);

    // Import the redeem script into the wallet
    CScriptID scriptID = redeemScript.GetID();
    if (!pwalletMain->AddCScript(redeemScript))
        throw JSONRPCError(RPC_WALLET_ERROR, "Failed to add redeem script to wallet");

    pwalletMain->SetAddressBookName(scriptID, "htlc");

    UniValue result(UniValue::VOBJ);
    result.pushKV("p2sh_address", EncodeDestination(scriptID));
    result.pushKV("redeem_script", HexStr(redeemScript));
    result.pushKV("sender_pubkey", HexStr(sender_pubkey));
    result.pushKV("receiver_pubkey", HexStr(receiver_pubkey));
    result.pushKV("hash", strHash);
    result.pushKV("timeout", timeout);

    // If amount is provided, create and send a funding transaction
    if (params.size() > 4) {
        CAmount nAmount = AmountFromValue(params[4]);
        if (nAmount <= 0)
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Amount must be positive");

        EnsureWalletIsUnlocked();

        // Create a P2SH output paying to the HTLC
        CScript scriptPubKey;
        scriptPubKey.SetDestination(scriptID);

        // Send the transaction
        CWalletTx wtx;
        string strError = pwalletMain->SendMoney(scriptPubKey, nAmount, wtx, &relay);
        if (!strError.empty())
            throw JSONRPCError(RPC_WALLET_ERROR, strError);

        result.pushKV("txid", wtx.GetHash().GetHex());
    }

    return result;
}

static const RPCHelpMan claimhtlc_help{
    "claimhtlc",
    "Claim an HTLC output using the preimage.\n"
    "\n"
    "A contract createhtlc makes takes a preimage of 32 bytes and no other size, which decodescript shows as "
    "preimage_size. A contract an earlier version made has no preimage_size, and its script does not check the "
    "size of the preimage.\n"
    "\n"
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"htlc_txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Transaction ID of the HTLC funding tx."},
        {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Output index of the HTLC."},
        {"preimage_hex", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The preimage (hex encoded)."},
        {"destination_addr", RPCArg::Type::STR, RPCArg::Optional::NO, "Address to send claimed funds to."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Claim result object including the spending txid."}}},
    RPCExamples{
        HelpExampleCli("claimhtlc", "\"<htlc_txid>\" 0 \"<preimage_hex>\" \"<dest_addr>\"") +
        HelpExampleRpc("claimhtlc", "\"<htlc_txid>\", 0, \"<preimage_hex>\", \"<dest_addr>\"")},
};
const RPCHelpMan& claimhtlc_helpman() { return claimhtlc_help; }

UniValue claimhtlc(const UniValue& params)
{
    // Canonical order: cs_main -> cs_wallet. cs_wallet is held for this RPC's
    // own wallet work; AcceptToMemoryPool's synchronous signal dispatch (the
    // wallet's TransactionAddedToMempool handler) also takes cs_wallet,
    // recursively, under cs_main. The legacy cs_setpwalletRegistered hop is
    // gone (issue #3030 retirement).
    //
    // The relay queue is declared before those guards so the announcement below
    // happens once they unlock, including when an exit path throws: the relay
    // path takes a peer's cs_inventory, and SendMessages takes cs_inventory and
    // then cs_wallet (#3391).
    DeferredRelay relay;

    LOCK(cs_main);
    LOCK(pwalletMain->cs_wallet);
    EnsureWalletIsUnlocked();

    // Parse txid
    uint256 htlc_txid;
    htlc_txid.SetHex(params[0].get_str());

    // Parse vout
    unsigned int nVout = params[1].get_int();

    // Parse preimage
    vector<unsigned char> preimage = ParseHex(params[2].get_str());

    // Parse destination
    CTxDestination dest = DecodeDestination(params[3].get_str());
    if (!IsValidDestination(dest))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid destination address");

    // Look up the HTLC transaction
    CTransaction htlcTx;
    uint256 hashBlock;
    if (!GetTransaction(htlc_txid, htlcTx, hashBlock))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "HTLC transaction not found");

    if (nVout >= htlcTx.vout.size())
        throw JSONRPCError(RPC_INVALID_PARAMETER, "vout index out of range");

    const CTxOut& htlcOutput = htlcTx.vout[nVout];

    // Get the redeem script from the wallet
    // The scriptPubKey should be P2SH: OP_HASH160 <hash> OP_EQUAL
    CScriptID scriptID;
    if (!htlcOutput.scriptPubKey.IsPayToScriptHash()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "HTLC output is not P2SH");
    }

    // Extract the script hash from the P2SH output
    vector<unsigned char> hashBytes(htlcOutput.scriptPubKey.begin() + 2,
                                    htlcOutput.scriptPubKey.begin() + 22);
    scriptID = CScriptID(uint160(hashBytes));

    CScript redeemScript;
    if (!pwalletMain->GetCScript(scriptID, redeemScript))
        throw JSONRPCError(RPC_WALLET_ERROR, "Redeem script not found in wallet. "
                           "Use createhtlc or addredeemscript first.");

    // Parse the HTLC script to get the receiver's pubkey
    vector<unsigned char> htlc_hash;
    CPubKey receiver_pubkey, sender_pubkey;
    int64_t timeout;
    HTLCForm form;
    if (!ParseHTLCScript(redeemScript, htlc_hash, receiver_pubkey, sender_pubkey, timeout, form))
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Script is not a valid HTLC");

    // The script verification below refuses a preimage of another size for this form too. This states the reason.
    if (form == HTLCForm::SECRET_32 && preimage.size() != HTLC_PREIMAGE_SIZE)
        throw JSONRPCError(RPC_INVALID_PARAMETER, "The preimage must be 32 bytes for this contract");

    // Get the receiver's private key
    CKey receiver_key;
    if (!pwalletMain->GetKey(receiver_pubkey.GetID(), receiver_key))
        throw JSONRPCError(RPC_WALLET_ERROR, "Receiver's private key not found in wallet");

    // Build the spending transaction
    CMutableTransaction mtx;
    mtx.nVersion = CTransaction::CURRENT_VERSION;
    mtx.nTime = GetAdjustedTime();
    mtx.nLockTime = 0;

    // Input: the HTLC UTXO
    CTxIn txin(COutPoint(htlc_txid, nVout), CScript(), 0xfffffffe);
    mtx.vin.push_back(txin);

    // Output: pay to destination minus fee
    CScript destScript;
    destScript.SetDestination(dest);

    CAmount nValue = htlcOutput.nValue;
    CAmount nFee = GetBaseFee(CTransaction(mtx));
    if (nValue <= nFee)
        throw JSONRPCError(RPC_WALLET_ERROR, "HTLC output value too small to cover fee");

    mtx.vout.push_back(CTxOut(nValue - nFee, destScript));

    // Sign: compute sighash using CTransaction for SignatureHash
    CTransaction txSpend(mtx);
    uint256 sighash = SignatureHash(redeemScript, txSpend, 0, SIGHASH_ALL);

    vector<unsigned char> vchSig;
    if (!sigscheme::SignDigest(receiver_key, receiver_pubkey, sigscheme::Role::OWN,
                               sigscheme::SignedKind::TRANSACTION, sigscheme::NextBlockHeight(), sighash, vchSig))
        throw JSONRPCError(RPC_WALLET_ERROR, "Failed to sign transaction");
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    // Build scriptSig: <sig> <preimage> OP_TRUE <redeemScript>
    mtx.vin[0].scriptSig = CreateHTLCClaimScript(vchSig, preimage, redeemScript);

    // Final tx for verify + broadcast
    txSpend = CTransaction(mtx);

    // Verify the script evaluates correctly
    if (!VerifyScript(txSpend.vin[0].scriptSig, htlcOutput.scriptPubKey,
                      SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY |
                      SCRIPT_VERIFY_CHECKSEQUENCEVERIFY,
                      txSpend, 0))
    {
        throw JSONRPCError(RPC_VERIFY_ERROR, "Script verification failed. "
                           "Check that the preimage is correct.");
    }

    // Broadcast
    {
        CValidationState state;
        if (!AcceptToMemoryPool(mempool, txSpend, state, nullptr))
            throw JSONRPCError(RPC_TRANSACTION_ERROR, "Transaction rejected by mempool");
    }

    uint256 txHash = txSpend.GetHash();
    relay.AddTransaction(txSpend, txHash);

    // Locally originated: track for rebroadcast / restart persistence, like the
    // wallet and sendrawtransaction paths (this raw ATMP+relay bypasses both).
    mempool.AddUnbroadcast(txHash);

    UniValue result(UniValue::VOBJ);
    result.pushKV("txid", txHash.GetHex());
    return result;
}

static const RPCHelpMan refundhtlc_help{
    "refundhtlc",
    "Refund an HTLC output after the timeout has passed.\n"
    "\n"
    "If the wallet is encrypted, it must be unlocked with walletpassphrase first (not for staking only), or the request must carry the passphrase (the client's -stdinelevate option).",
    {
        {"htlc_txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Transaction ID of the HTLC funding tx."},
        {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Output index of the HTLC."},
        {"destination_addr", RPCArg::Type::STR, RPCArg::Optional::NO, "Address to send refunded funds to."},
    },
    RPCResult{RPCResult::Type::OBJ, "", "",
        {{RPCResult::Type::ELISION, "", "Refund result object including the spending txid."}}},
    RPCExamples{
        HelpExampleCli("refundhtlc", "\"<htlc_txid>\" 0 \"<dest_addr>\"") +
        HelpExampleRpc("refundhtlc", "\"<htlc_txid>\", 0, \"<dest_addr>\"")},
};
const RPCHelpMan& refundhtlc_helpman() { return refundhtlc_help; }

UniValue refundhtlc(const UniValue& params)
{
    // Canonical order: cs_main -> cs_wallet. cs_wallet is held for this RPC's
    // own wallet work; AcceptToMemoryPool's synchronous signal dispatch (the
    // wallet's TransactionAddedToMempool handler) also takes cs_wallet,
    // recursively, under cs_main. The legacy cs_setpwalletRegistered hop is
    // gone (issue #3030 retirement).
    //
    // The relay queue is declared before those guards so the announcement below
    // happens once they unlock, including when an exit path throws: the relay
    // path takes a peer's cs_inventory, and SendMessages takes cs_inventory and
    // then cs_wallet (#3391).
    DeferredRelay relay;

    LOCK(cs_main);
    LOCK(pwalletMain->cs_wallet);
    EnsureWalletIsUnlocked();

    // Parse txid
    uint256 htlc_txid;
    htlc_txid.SetHex(params[0].get_str());

    // Parse vout
    unsigned int nVout = params[1].get_int();

    // Parse destination
    CTxDestination dest = DecodeDestination(params[2].get_str());
    if (!IsValidDestination(dest))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Invalid destination address");

    // Look up the HTLC transaction
    CTransaction htlcTx;
    uint256 hashBlock;
    if (!GetTransaction(htlc_txid, htlcTx, hashBlock))
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "HTLC transaction not found");

    if (nVout >= htlcTx.vout.size())
        throw JSONRPCError(RPC_INVALID_PARAMETER, "vout index out of range");

    const CTxOut& htlcOutput = htlcTx.vout[nVout];

    // Get the redeem script from the wallet
    if (!htlcOutput.scriptPubKey.IsPayToScriptHash()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "HTLC output is not P2SH");
    }

    vector<unsigned char> hashBytes(htlcOutput.scriptPubKey.begin() + 2,
                                    htlcOutput.scriptPubKey.begin() + 22);
    CScriptID scriptID = CScriptID(uint160(hashBytes));

    CScript redeemScript;
    if (!pwalletMain->GetCScript(scriptID, redeemScript))
        throw JSONRPCError(RPC_WALLET_ERROR, "Redeem script not found in wallet. "
                           "Use createhtlc or addredeemscript first.");

    // Parse the HTLC script to get the sender's pubkey and timeout
    vector<unsigned char> htlc_hash;
    CPubKey receiver_pubkey, sender_pubkey;
    int64_t timeout;
    HTLCForm form;
    if (!ParseHTLCScript(redeemScript, htlc_hash, receiver_pubkey, sender_pubkey, timeout, form))
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Script is not a valid HTLC");

    // Check that the timeout has passed
    int64_t nNow = GetAdjustedTime();
    if (timeout >= LOCKTIME_THRESHOLD) {
        // Time-based locktime
        if (nNow < timeout)
            throw JSONRPCError(RPC_VERIFY_ERROR,
                strprintf("HTLC timeout has not yet passed. Current time: %d, timeout: %d", nNow, timeout));
    } else {
        // Height-based locktime
        if (nBestHeight < timeout)
            throw JSONRPCError(RPC_VERIFY_ERROR,
                strprintf("HTLC timeout height has not yet been reached. Current height: %d, timeout: %d",
                          nBestHeight, (int)timeout));
    }

    // Get the sender's private key
    CKey sender_key;
    if (!pwalletMain->GetKey(sender_pubkey.GetID(), sender_key))
        throw JSONRPCError(RPC_WALLET_ERROR, "Sender's private key not found in wallet");

    // Build the spending transaction
    CMutableTransaction mtx;
    mtx.nVersion = CTransaction::CURRENT_VERSION;
    mtx.nTime = GetAdjustedTime();
    mtx.nLockTime = timeout;

    // Input: the HTLC UTXO with nSequence < max to enable nLockTime
    CTxIn txin(COutPoint(htlc_txid, nVout), CScript(), 0xfffffffe);
    mtx.vin.push_back(txin);

    // Output: pay to destination minus fee
    CScript destScript;
    destScript.SetDestination(dest);

    CAmount nValue = htlcOutput.nValue;
    CAmount nFee = GetBaseFee(CTransaction(mtx));
    if (nValue <= nFee)
        throw JSONRPCError(RPC_WALLET_ERROR, "HTLC output value too small to cover fee");

    mtx.vout.push_back(CTxOut(nValue - nFee, destScript));

    // Sign: compute sighash using CTransaction for SignatureHash
    CTransaction txSpend(mtx);
    uint256 sighash = SignatureHash(redeemScript, txSpend, 0, SIGHASH_ALL);

    vector<unsigned char> vchSig;
    if (!sigscheme::SignDigest(sender_key, sender_pubkey, sigscheme::Role::OWN,
                               sigscheme::SignedKind::TRANSACTION, sigscheme::NextBlockHeight(), sighash, vchSig))
        throw JSONRPCError(RPC_WALLET_ERROR, "Failed to sign transaction");
    vchSig.push_back((unsigned char)SIGHASH_ALL);

    // Build scriptSig: <sig> OP_FALSE <redeemScript>
    mtx.vin[0].scriptSig = CreateHTLCRefundScript(vchSig, redeemScript);

    // Final tx for verify + broadcast
    txSpend = CTransaction(mtx);

    // Verify the script evaluates correctly
    if (!VerifyScript(txSpend.vin[0].scriptSig, htlcOutput.scriptPubKey,
                      SCRIPT_VERIFY_P2SH | SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY |
                      SCRIPT_VERIFY_CHECKSEQUENCEVERIFY,
                      txSpend, 0))
    {
        throw JSONRPCError(RPC_VERIFY_ERROR, "Script verification failed. "
                           "The timeout may not have been reached yet.");
    }

    // Broadcast
    {
        CValidationState state;
        if (!AcceptToMemoryPool(mempool, txSpend, state, nullptr))
            throw JSONRPCError(RPC_TRANSACTION_ERROR, "Transaction rejected by mempool");
    }

    uint256 txHash = txSpend.GetHash();
    relay.AddTransaction(txSpend, txHash);

    // Locally originated: track for rebroadcast / restart persistence, like the
    // wallet and sendrawtransaction paths (this raw ATMP+relay bypasses both).
    mempool.AddUnbroadcast(txHash);

    UniValue result(UniValue::VOBJ);
    result.pushKV("txid", txHash.GetHex());
    return result;
}
