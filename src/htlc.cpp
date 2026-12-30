// Copyright (c) 2024-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "htlc.h"
#include "key.h"

// CreateHTLCScript() pushes the size as a script number, and ParseHTLCScript() reads it as one byte pushed by the
// opcode that pushes one byte. A size of 17 to 127 has that encoding, and it is the minimal push that the script
// rules of block version 15 require.
static_assert(HTLC_PREIMAGE_SIZE > 16 && HTLC_PREIMAGE_SIZE < 128, "HTLC_PREIMAGE_SIZE must be from 17 to 127");

namespace {
//! Write the template for the two parties' items: public keys in a redeem script, key identifiers in the script of
//! a script address.
CScript WriteHTLCTemplate(
    const std::vector<unsigned char>& hash,
    const std::vector<unsigned char>& receiver_item,
    const std::vector<unsigned char>& sender_item,
    int64_t timeout,
    HTLCForm form)
{
    CScript script;

    script << OP_IF;

    if (form == HTLCForm::SECRET_32) {
        script << OP_SIZE;
        script << CScriptNum(static_cast<int64_t>(HTLC_PREIMAGE_SIZE));
        script << OP_EQUALVERIFY;
    }

    script << OP_SHA256;
    script << hash;
    script << OP_EQUALVERIFY;
    script << receiver_item;
    script << OP_CHECKSIG;
    script << OP_ELSE;
    script << CScriptNum(timeout);
    script << OP_CHECKLOCKTIMEVERIFY;
    script << OP_DROP;
    script << sender_item;
    script << OP_CHECKSIG;
    script << OP_ENDIF;

    return script;
}

//! Read the template, whatever the two parties' items are. The caller judges the items.
bool ReadHTLCTemplate(
    const CScript& script,
    std::vector<unsigned char>& hash_out,
    std::vector<unsigned char>& receiver_item_out,
    std::vector<unsigned char>& sender_item_out,
    int64_t& timeout_out,
    HTLCForm& form_out);
} // anonymous namespace

CScript CreateHTLCScript(
    const std::vector<unsigned char>& hash,
    const CPubKey& receiver_pubkey,
    const CPubKey& sender_pubkey,
    int64_t timeout,
    HTLCForm form)
{
    return WriteHTLCTemplate(hash,
                             std::vector<unsigned char>(receiver_pubkey.begin(), receiver_pubkey.end()),
                             std::vector<unsigned char>(sender_pubkey.begin(), sender_pubkey.end()),
                             timeout,
                             form);
}

CScript CreateHTLCKeyIdScript(
    const std::vector<unsigned char>& hash,
    const uint256& receiver_key_id,
    const uint256& sender_key_id,
    int64_t timeout)
{
    return WriteHTLCTemplate(hash,
                             std::vector<unsigned char>(receiver_key_id.begin(), receiver_key_id.end()),
                             std::vector<unsigned char>(sender_key_id.begin(), sender_key_id.end()),
                             timeout,
                             HTLCForm::SECRET_32);
}

CScript CreateHTLCClaimScript(
    const std::vector<unsigned char>& sig,
    const std::vector<unsigned char>& preimage,
    const CScript& redeemScript)
{
    CScript scriptSig;

    scriptSig << sig;
    scriptSig << preimage;
    scriptSig << OP_TRUE;  // Select the OP_IF (claim) branch

    // Serialize the redeem script as a push data element
    scriptSig << std::vector<unsigned char>(redeemScript.begin(), redeemScript.end());

    return scriptSig;
}

CScript CreateHTLCRefundScript(
    const std::vector<unsigned char>& sig,
    const CScript& redeemScript)
{
    CScript scriptSig;

    scriptSig << sig;
    scriptSig << OP_FALSE;  // Select the OP_ELSE (refund) branch

    // Serialize the redeem script as a push data element
    scriptSig << std::vector<unsigned char>(redeemScript.begin(), redeemScript.end());

    return scriptSig;
}

namespace {
bool ReadHTLCTemplate(
    const CScript& script,
    std::vector<unsigned char>& hash_out,
    std::vector<unsigned char>& receiver_item_out,
    std::vector<unsigned char>& sender_item_out,
    int64_t& timeout_out,
    HTLCForm& form_out)
{
    // Expected structure:
    //   OP_IF
    //     [OP_SIZE <32> OP_EQUALVERIFY] OP_SHA256 <hash:32> OP_EQUALVERIFY <receiver> OP_CHECKSIG
    //   OP_ELSE
    //     <timeout> OP_CHECKLOCKTIMEVERIFY OP_DROP <sender> OP_CHECKSIG
    //   OP_ENDIF
    //
    // The SECRET_32 form has the three items in brackets. The ANY_SECRET_SIZE form does not.

    CScript::const_iterator pc = script.begin();
    opcodetype opcode;
    std::vector<unsigned char> data;

    // 1. OP_IF
    if (!script.GetOp(pc, opcode) || opcode != OP_IF)
        return false;

    if (!script.GetOp(pc, opcode))
        return false;

    // OP_SIZE <32> OP_EQUALVERIFY, which the SECRET_32 form has before OP_SHA256. The size is the one byte 0x20,
    // pushed by the opcode that pushes one byte.
    if (opcode == OP_SIZE) {
        if (!script.GetOp(pc, opcode, data) || opcode != 0x01 || data[0] != HTLC_PREIMAGE_SIZE)
            return false;

        if (!script.GetOp(pc, opcode) || opcode != OP_EQUALVERIFY)
            return false;

        if (!script.GetOp(pc, opcode))
            return false;

        form_out = HTLCForm::SECRET_32;
    } else {
        form_out = HTLCForm::ANY_SECRET_SIZE;
    }

    // 2. OP_SHA256
    if (opcode != OP_SHA256)
        return false;

    // 3. <hash> (32 bytes)
    if (!script.GetOp(pc, opcode, data) || data.size() != 32)
        return false;
    hash_out = data;

    // 4. OP_EQUALVERIFY
    if (!script.GetOp(pc, opcode) || opcode != OP_EQUALVERIFY)
        return false;

    // 5. <receiver>
    if (!script.GetOp(pc, opcode, data))
        return false;
    receiver_item_out = data;

    // 6. OP_CHECKSIG
    if (!script.GetOp(pc, opcode) || opcode != OP_CHECKSIG)
        return false;

    // 7. OP_ELSE
    if (!script.GetOp(pc, opcode) || opcode != OP_ELSE)
        return false;

    // 8. <timeout> (CScriptNum encoded)
    if (!script.GetOp(pc, opcode, data))
        return false;
    // The timeout is pushed as data (it's a CScriptNum)
    try {
        CScriptNum num(data, false, 5);
        timeout_out = num.GetInt64();
    } catch (const scriptnum_error&) {
        return false;
    }

    // 9. OP_CHECKLOCKTIMEVERIFY
    if (!script.GetOp(pc, opcode) || opcode != OP_CHECKLOCKTIMEVERIFY)
        return false;

    // 10. OP_DROP
    if (!script.GetOp(pc, opcode) || opcode != OP_DROP)
        return false;

    // 11. <sender>
    if (!script.GetOp(pc, opcode, data))
        return false;
    sender_item_out = data;

    // 12. OP_CHECKSIG
    if (!script.GetOp(pc, opcode) || opcode != OP_CHECKSIG)
        return false;

    // 13. OP_ENDIF
    if (!script.GetOp(pc, opcode) || opcode != OP_ENDIF)
        return false;

    // Should be at the end of the script
    if (pc != script.end())
        return false;

    return true;
}

//! The branch a selector picks. The one byte 0x01, which OP_TRUE leaves, is the claim. An empty item, which
//! OP_FALSE leaves, is the refund.
enum class HTLCBranch { NONE, CLAIM, REFUND };

HTLCBranch BranchOf(const std::vector<unsigned char>& selector)
{
    if (selector.size() == 1 && selector[0] == 1) {
        return HTLCBranch::CLAIM;
    }

    if (selector.empty()) {
        return HTLCBranch::REFUND;
    }

    return HTLCBranch::NONE;
}
} // anonymous namespace

bool ParseHTLCScript(
    const CScript& script,
    std::vector<unsigned char>& hash_out,
    CPubKey& receiver_out,
    CPubKey& sender_out,
    int64_t& timeout_out,
    HTLCForm& form_out)
{
    std::vector<unsigned char> receiver_item;
    std::vector<unsigned char> sender_item;

    if (!ReadHTLCTemplate(script, hash_out, receiver_item, sender_item, timeout_out, form_out))
        return false;

    receiver_out = CPubKey(receiver_item.begin(), receiver_item.end());
    sender_out = CPubKey(sender_item.begin(), sender_item.end());

    return receiver_out.IsValid() && sender_out.IsValid();
}

bool ParseHTLCKeyIdScript(
    const CScript& script,
    std::vector<unsigned char>& hash_out,
    uint256& receiver_out,
    uint256& sender_out,
    int64_t& timeout_out)
{
    std::vector<unsigned char> receiver_item;
    std::vector<unsigned char> sender_item;
    HTLCForm form;

    if (!ReadHTLCTemplate(script, hash_out, receiver_item, sender_item, timeout_out, form))
        return false;

    if (form != HTLCForm::SECRET_32 || receiver_item.size() != uint256::size() || sender_item.size() != uint256::size())
        return false;

    receiver_out = uint256(receiver_item);
    sender_out = uint256(sender_item);

    return true;
}

int HTLCScriptSigArgsExpected(
    const CScript& redeem_script,
    const std::vector<std::vector<unsigned char>>& stack)
{
    std::vector<unsigned char> hash;
    CPubKey receiver;
    CPubKey sender;
    int64_t timeout;
    HTLCForm form;

    if (!ParseHTLCScript(redeem_script, hash, receiver, sender, timeout, form)) {
        return -1;
    }

    // The redeem script must be the one CreateHTLCScript() writes for the fields and the form.
    if (redeem_script != CreateHTLCScript(hash, receiver, sender, timeout, form)) {
        return -1;
    }

    // The selector is the item before the redeem script.
    if (stack.size() < 2) {
        return -1;
    }

    // The claim takes the preimage and a signature below the selector, the refund a signature.
    switch (BranchOf(stack[stack.size() - 2])) {
        case HTLCBranch::CLAIM:  return 3;
        case HTLCBranch::REFUND: return 2;
        case HTLCBranch::NONE:   break;
    }

    return -1;
}

int HTLCKeyIdArgsExpected(
    const CScript& script,
    const std::vector<std::vector<unsigned char>>& arguments)
{
    std::vector<unsigned char> hash;
    uint256 receiver;
    uint256 sender;
    int64_t timeout;

    if (!ParseHTLCKeyIdScript(script, hash, receiver, sender, timeout)) {
        return -1;
    }

    // The script must be the one CreateHTLCKeyIdScript() writes for the fields.
    if (script != CreateHTLCKeyIdScript(hash, receiver, sender, timeout)) {
        return -1;
    }

    // The selector is the last argument, the one on top of the stack when the script starts.
    if (arguments.empty()) {
        return -1;
    }

    // The claim takes the preimage below the selector, the refund nothing: the parties' signatures are entries
    // of the signature section.
    switch (BranchOf(arguments.back())) {
        case HTLCBranch::CLAIM:  return 2;
        case HTLCBranch::REFUND: return 1;
        case HTLCBranch::NONE:   break;
    }

    return -1;
}
