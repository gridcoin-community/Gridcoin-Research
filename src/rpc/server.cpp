// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "amount.h"
#include <base58.h>
#include "init.h"
#include "node/shutdown.h"
#include "sync.h"
#include <key_io.h>
#include "node/ui_interface.h"
#include "server.h"
#include <rpc/bind_policy.h>
#include <util/sock.h>
#include "client.h"
#include "protocol.h"
#include "random.h"
#include <rpc/passphrase_params.h>
#include "support/cleanse.h"
#include "wallet/capability.h"
#include "wallet/db.h"
#include "wallet/wallet.h"
#include <rpc/util.h>
#include <util.h>
#include <util/strencodings.h>

#include <boost/asio.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/bind/bind.hpp>
#include <boost/iostreams/concepts.hpp>
#include <boost/iostreams/stream.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/shared_ptr.hpp>
#include <atomic>
#include <list>
#include <algorithm>
#include <cstring>
#include <stdexcept>

#include <memory>
#include <mutex>
#include <set>
#include <vector>

using namespace std;
using namespace boost;
using namespace boost::asio;

void ThreadRPCServer2(void* parg);

static std::string strRPCUserColonPass;

// These are created by StartRPCThreads, destroyed in StopRPCThreads
static ioContext* rpc_io_service = nullptr;
static boost::thread_group* rpc_worker_group = nullptr;
// Acceptors created by StartRPCThreads. Retained so (a) startup can log the
// bound endpoints and (b) StopRPCThreads can close() them before tearing down
// the io_service, which prevents the shutdown hang on an open keep-alive socket
// that authproxy.py works around on the client side.
static std::vector<boost::shared_ptr<boost::asio::ip::tcp::acceptor>> rpc_acceptors;

// Live connections currently being serviced (a worker parked in
// ServiceConnection()). Closing the acceptors stops *new* connections, but an
// already-established keep-alive client leaves its worker blocked in a
// synchronous read; StopRPCThreads() must interrupt those sockets or
// join_all() hangs forever (issue #3123). This registry is the leaf-most lock
// in the process -- it guards only the set below and never calls back into any
// subsystem while held, so it has no ordering relationship with cs_main et al.
static std::mutex g_rpc_connections_mutex;
static std::set<AcceptedConnection*> g_rpc_connections;
// Set once StopRPCThreads() has begun tearing down. A connection that is
// accepted after this point must not park in ServiceConnection(), or it would
// re-introduce the very hang we are closing this window against.
static bool g_rpc_connections_stopped = false;

//! Register a just-accepted connection so StopRPCThreads() can interrupt it.
//! Returns false if the server is already shutting down, in which case the
//! caller must not service the connection (there is no worker-drain left to
//! wake it).
//!
//! Deliberately no connection ceiling here. It would be unreachable: this runs
//! from RPCAcceptHandler, which is an asio completion handler dispatched by the
//! workers' io_context::run() and which calls ServiceConnection() synchronously,
//! so a worker is occupied from accept through service and the size of this set
//! can never exceed -rpcthreads. A cap above that number can never be hit, and a
//! cap below it is just a smaller thread count. What actually bounds a hostile
//! client is the socket deadline applied before servicing; further connections
//! wait in the kernel accept backlog, not here.
static bool RegisterRPCConnection(AcceptedConnection* conn)
{
    std::lock_guard<std::mutex> lock(g_rpc_connections_mutex);
    if (g_rpc_connections_stopped) return false;
    g_rpc_connections.insert(conn);
    return true;
}

//! Remove a connection from the registry once its worker is done servicing it
//! (before the connection is closed and deleted).
static void UnregisterRPCConnection(AcceptedConnection* conn)
{
    std::lock_guard<std::mutex> lock(g_rpc_connections_mutex);
    g_rpc_connections.erase(conn);
}

//! Put a receive and send deadline on an accepted RPC socket.
//!
//! The servicing model is one blocking read per worker thread, so the deadline
//! has to live on the socket rather than in an asio timer: there is no event
//! loop watching a worker that is parked inside read(). SO_RCVTIMEO makes that
//! read return an error instead of waiting forever, which the stream device
//! already reports as end of sequence, so the worker closes the connection and
//! moves on with no further plumbing.
static void SetRPCSocketTimeouts(boost::asio::ip::tcp::socket& socket)
{
    // Blocking mode first, and unconditionally.
    //
    // Asio may have left the accepted descriptor non-blocking. The stream device
    // reads with recv(2) directly and treats EAGAIN as end of sequence -- correct
    // for a deadline expiring, fatal on a non-blocking socket, where EAGAIN just
    // means the client has not sent yet. That would close every connection before
    // its first request.
    //
    // So this is a requirement of the device, not part of the deadline, and it
    // has to happen even when the deadline is switched off. Setting it before the
    // early return below is the whole point: -rpcservertimeout=0 is documented as
    // "no timeout", not "no RPC".
    boost::system::error_code ec;
    socket.non_blocking(false, ec);
    socket.native_non_blocking(false, ec);

    const int seconds = gArgs.GetArg("-rpcservertimeout", DEFAULT_RPC_SERVER_TIMEOUT);
    if (seconds <= 0) return;  // deadline explicitly disabled; socket stays blocking

    const auto fd = socket.native_handle();

#ifdef WIN32
    DWORD tv = static_cast<DWORD>(seconds) * 1000;
    const char* val = reinterpret_cast<const char*>(&tv);
    const int len = sizeof(tv);
#else
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    const void* val = &tv;
    const socklen_t len = sizeof(tv);
#endif

    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, val, len) != 0
        || setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, val, len) != 0) {
        // Not fatal: the connection still works, it just has no deadline.
        LogPrintf("RPC: WARNING - could not set a %ds timeout on an accepted connection\n", seconds);
    }
}

const UniValue emptyobj(UniValue::VOBJ);

int GetDefaultRPCPort()
{
    return BaseParams().RPCPort();
}

void RPCTypeCheck(const UniValue& params,
                  const list<UniValue::VType>& typesExpected,
                  bool fAllowNull)
{
    unsigned int i = 0;
    for (UniValue::VType t : typesExpected)
    {
        if (params.size() <= i)
            break;

        const UniValue& v = params[i];
        if (!((v.type() == t) || (fAllowNull && (v.isNull()))))
        {
            string err = strprintf("Expected type %s, got %s",
                                   uvTypeName(t), uvTypeName(v.type()));
            throw JSONRPCError(RPC_TYPE_ERROR, err);
        }
        i++;
    }
}

void RPCTypeCheckObj(const UniValue& o,
                  const map<string, UniValue::VType>& typesExpected,
                  bool fAllowNull)
{
    for (auto const& t : typesExpected)
    {
        const UniValue& v = find_value(o, t.first);
        if (!fAllowNull && v.isNull())
            throw JSONRPCError(RPC_TYPE_ERROR, strprintf("Missing %s", t.first));

        if (!( v.type() == t.second || (fAllowNull && (v.isNull()))))
        {
            string err = strprintf("Expected type %s for %s, got %s",
                                   uvTypeName(t.second), t.first, uvTypeName(v.type()));
            throw JSONRPCError(RPC_TYPE_ERROR, err);
        }
    }
}

bool HTTPAuthorized(map<string, string>& mapHeaders)
{
    string strAuth = mapHeaders["authorization"];
    if (strAuth.substr(0,6) != "Basic ")
        return false;
    string strUserPass64 = strAuth.substr(6);
    strUserPass64 = TrimString(strUserPass64);
    string strUserPass = DecodeBase64(strUserPass64);
    return TimingResistantEqual(strUserPass, strRPCUserColonPass);
}

//! The elevation header's name, as ReadHTTPHeaders() stores it (lower case).
static const std::string ELEVATION_HEADER{"x-gridcoin-elevate"};

std::optional<SecureString> TakeElevationHeader(std::map<std::string, std::string>& headers)
{
    const auto it = headers.find(ELEVATION_HEADER);

    if (it == headers.end()) return std::nullopt;

    std::string& value = it->second;

    // Reserved past the short-string capacity first, so that even a short
    // value is copied into the secure allocator's memory rather than into the
    // string object itself.
    SecureString encoded;
    encoded.reserve(std::max<size_t>(value.size(), 100));
    encoded.assign(value.data(), value.size());

    if (!value.empty()) memory_cleanse(&value[0], value.size());

    headers.erase(it);

    return std::optional<SecureString>{std::move(encoded)};
}

//! The passphrase an elevation header's value carries, or nullopt when the
//! value is not base64 in the standard alphabet with padding.
static std::optional<SecureString> DecodeElevationHeader(const SecureString& encoded)
{
    // DecodeBase64() reads a C string and would stop at a NUL, decoding only
    // the part before it as if it were the whole value.
    if (encoded.find('\0') != SecureString::npos) return std::nullopt;

    bool invalid{false};
    std::vector<unsigned char> decoded = DecodeBase64(encoded.c_str(), &invalid);

    SecureString passphrase;
    passphrase.reserve(std::max<size_t>(decoded.size(), 100));
    if (!invalid) passphrase.assign(decoded.begin(), decoded.end());

    // The decoded bytes are the passphrase, in memory the secure allocator
    // does not own, so they are overwritten before it is freed.
    if (!decoded.empty()) memory_cleanse(decoded.data(), decoded.size());

    if (invalid) return std::nullopt;

    return std::optional<SecureString>{std::move(passphrase)};
}

UniValue ExecuteWithElevation(const std::optional<SecureString>& header, const std::function<UniValue()>& execute)
{
    // The listener opens before initialisation finishes, so a request can come
    // while the wallet is still being set up. Then every call execute() runs is
    // answered -28 (a batch's in JSONRPCExecOne()), and the header is not
    // checked. Once warmup has ended, pwalletMain is set and visible here:
    // initialisation sets it before it ends warmup, and the warmup flag is
    // released and acquired.
    if (!header || RPCIsInWarmup()) return execute();

    CWallet* const wallet = pwalletMain;

    // With no wallet there is nothing to authorise, and a header is ignored.
    if (!wallet) return execute();

    std::optional<CapabilityId> id;
    {
        const std::optional<SecureString> passphrase = DecodeElevationHeader(*header);

        if (!passphrase) {
            throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT,
                               "Error: the X-Gridcoin-Elevate header must carry the wallet passphrase, "
                               "base64-encoded with padding.");
        }

        // Derives a key, and after a wrong passphrase sleeps the delay, with no
        // lock held: the RPC worker holds none here.
        CWallet::UnlockFailure failure = CWallet::UnlockFailure::None;
        id = wallet->BeginElevation(*passphrase, CapabilityKind::RpcRequest, &failure);

        // The node began shutting down while the attempt waited its turn, as
        // walletpassphrase reports it.
        if (failure == CWallet::UnlockFailure::Abandoned) {
            throw JSONRPCError(RPC_WALLET_ERROR,
                               "Error: the node is shutting down; the wallet passphrase was not checked.");
        }

        if (failure == CWallet::UnlockFailure::NoMasterKey) {
            throw JSONRPCError(RPC_WALLET_ERROR, std::string("Error: ") + CWallet::NO_MASTER_KEY_TEXT);
        }
    }

    if (!id) {
        throw JSONRPCError(RPC_WALLET_PASSPHRASE_INCORRECT,
                           "Error: the wallet passphrase sent with this request was not accepted.");
    }

    // Declared in this order so that the scope drops its grant before the
    // capability ends. A scope that finds the capability already ended, by a
    // passphrase change in between, is inactive, and the request then runs as
    // one without the header would.
    const EndElevationOnExit end_elevation(*wallet, *id);
    const CapabilityScope scope(*wallet, id, CapabilityKind::RpcRequest);

    return execute();
}

int64_t AmountFromValue(const UniValue& value)
{
    // Parse the amount exactly from its decimal string representation rather
    // than routing it through a double. get_real() loses precision for large
    // amounts (a double carries ~15-16 significant digits, but MAX_MONEY in
    // satoshis is ~2e17) and rounds inputs with more than 8 decimal places
    // instead of rejecting them. ParseFixedPoint converts the string directly
    // to an int64_t satoshi count with 8 implied decimals, so the amount the
    // RPC acts on is exactly the value the user typed. It also accepts either a
    // JSON number or a JSON string (getValStr() yields the original token for
    // both), which fixes string-typed amounts being rejected outright.
    if (!value.isNum() && !value.isStr())
        throw JSONRPCError(RPC_TYPE_ERROR, "Amount is not a number or string");
    int64_t nAmount;
    if (!ParseFixedPoint(value.getValStr(), 8, &nAmount))
        throw JSONRPCError(RPC_TYPE_ERROR, "Invalid amount");
    // Preserve Gridcoin's historical contract of strictly-positive amounts:
    // zero and negative are rejected. MoneyRange already excludes negatives and
    // the out-of-range high end; the explicit > 0 keeps zero rejected as the
    // get_real()-based implementation did (Bitcoin Core's MoneyRange admits 0).
    if (nAmount <= 0 || !MoneyRange(nAmount))
        throw JSONRPCError(RPC_TYPE_ERROR, "Invalid amount");
    return nAmount;
}

UniValue ValueFromAmount(int64_t amount)
{
    bool sign = amount < 0;
    int64_t n_abs = (sign ? -amount : amount);
    int64_t quotient = n_abs / COIN;
    int64_t remainder = n_abs % COIN;
    return UniValue(UniValue::VNUM, strprintf("%s%d.%08d", sign ? "-" : "", quotient, remainder));
}


//
// Utilities: convert hex-encoded Values
// (throws error if not hex).
//
uint256 ParseHashV(const UniValue& v, string strName)
{
    string strHex;
    if (v.isStr())
        strHex = v.get_str();
    if (!IsHex(strHex)) // Note: IsHex("") is false
        throw JSONRPCError(RPC_INVALID_PARAMETER, strName+" must be hexadecimal string (not '"+strHex+"')");
    if (64 != strHex.length())
        throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("%s must be of length %d (not %d)", strName, 64, strHex.length()));
    uint256 result;
    result.SetHex(strHex);
    return result;
}

uint256 ParseHashO(const UniValue& o, string strKey)
{
    return ParseHashV(find_value(o, strKey), strKey);
}

vector<unsigned char> ParseHexV(const UniValue& v, string strName)
{
    string strHex;
    if (v.isStr())
        strHex = v.get_str();
    if (!IsHex(strHex))
        throw JSONRPCError(RPC_INVALID_PARAMETER, strName+" must be hexadecimal string (not '"+strHex+"')");
    return ParseHex(strHex);
}

vector<unsigned char> ParseHexO(const UniValue& o, string strKey)
{
    return ParseHexV(find_value(o, strKey), strKey);
}


///
/// Note: This interface may still be subject to change.
///

//! A row's help text. The dispatcher refuses an elevate-class row without the
//! wallet passphrase, so its help says so here, once for every such row, rather
//! than in each description.
static std::string RowHelp(const CRPCCommand& cmd)
{
    return cmd.helpman().ToString(cmd.access == access_elevate ? "Needs the wallet passphrase." : "");
}

string CRPCTable::help(string strCommand, rpccategory category) const
{
    string strRet;
    set<rpcfn_type> setDone;
    for (map<string, const CRPCCommand*>::const_iterator mi = mapCommands.begin(); mi != mapCommands.end(); ++mi)
    {
        const CRPCCommand *pcmd = mi->second;
        string strMethod = mi->first;
        // Refactored rules for supporting of subcategories
        if (pcmd->category == cat_null)
            continue;

        if (strCommand.empty() && pcmd->category != category)
            continue;

        if (!strCommand.empty() && pcmd->name != strCommand)
            continue;

        // Dedupe aliases (e.g. getmininginfo -> getstakinginfo) by actor pointer:
        // both rows share the same actor and helpman, so only render once.
        if (!setDone.insert(pcmd->actor).second)
            continue;

        // Every command now has a helpman accessor (addpoll's was lifted in PR M3);
        // pull help text directly from it without invoking the command body or
        // using throw-as-control-flow.
        string strHelp = RowHelp(*pcmd);
        if (strCommand.empty())
            if (strHelp.find('\n') != string::npos)
                strHelp = strHelp.substr(0, strHelp.find('\n'));
        strRet += strHelp + "\n";
    }
    if (strRet.empty())
        strRet = strprintf("help: unknown command: %s\n", strCommand);
    strRet = strRet.substr(0,strRet.size()-1);
    return strRet;
}

static const RPCHelpMan help_help{
    "help",
    "List commands, or get help for a specified command or category.\n"
    "\n"
    "Categories:\n"
    "  wallet    - blockchain/wallet related commands\n"
    "  staking   - staking/cpid/beacon related commands (alias: mining)\n"
    "  developer - developer commands\n"
    "  network   - network related commands\n"
    "  voting    - voting related commands\n"
    "\n"
    "You can support the development of Gridcoin by donating GRC to the\n"
    "Gridcoin Foundation at this address: bc3NA8e8E3EoTL1qhRmeprbjWcmuoZ26A2",
    {
        {"command", RPCArg::Type::STR, RPCArg::Optional::OMITTED,
            "The command name or category to look up. If omitted, an overview of all categories is returned."},
    },
    RPCResult{RPCResult::Type::STR, "", "The help text"},
    RPCExamples{
        HelpExampleCli("help", "") +
        HelpExampleCli("help", "getinfo") +
        HelpExampleCli("help", "wallet") +
        HelpExampleRpc("help", "\"getinfo\"")},
};
const RPCHelpMan& help_helpman() { return help_help; }

UniValue help(const UniValue& params)
{
    // Arity is pre-checked by the dispatcher via help_helpman()->IsValidNumArgs;
    // by the time we get here, params.size() is in range.
    string strCommand;

    if (params.size() > 0)
        strCommand = params[0].get_str();

    // With no command argument, return the structured help for `help` itself
    // (description + categories + arguments + examples). Without this early
    // return, an empty strCommand would fall through to the lookup loop below
    // and yield "help: unknown command:" — a regression vs. the pre-RPCHelpMan
    // behavior where `help` (no args) printed the category overview.
    if (strCommand.empty())
        return help_helpman().ToString();

    // Subcategory help area
    // Blockchain related commands
    rpccategory category;

    if (strCommand == "wallet")
        category = cat_wallet;

    else if (strCommand == "staking" || strCommand == "mining")
        category = cat_staking;

    else if (strCommand == "developer")
        category = cat_developer;

    else if (strCommand == "network")
        category = cat_network;

    else if (strCommand == "voting")
        category = cat_voting;

    else
        category = cat_null;

    if (category != cat_null)
        strCommand = "";

    return tableRPC.help(strCommand, category);
}

static const RPCHelpMan stop_help{
    "stop",
    "Stop Gridcoin server.",
    {},
    RPCResult{RPCResult::Type::STR, "", "A confirmation string."},
    RPCExamples{
        HelpExampleCli("stop", "") +
        HelpExampleRpc("stop", "")},
};
const RPCHelpMan& stop_helpman() { return stop_help; }

UniValue stop(const UniValue& params)
{
    // Shutdown will take long enough that the response should get back
    LogPrintf("Stopping...");
    MarkStopRequested();
    StartShutdown();
    return "Gridcoin server stopping";
}



//
// Call Table
//
// We no longer use the unlocked feature here.
// Bitcoin has removed this option and placed the locks inside the rpc calls to reduce the scope
// Also removes the un needed locking when the end result is a rpc run time error reply over params!
// This also has improved the performance of rpc outputs.

static const CRPCCommand vRPCCommands[] =
{ //  name                      function                 category
  //  ------------------------  -----------------------  -----------------
    { "help",                    &help,                    cat_null, &help_helpman, heritage_mixed, "4ce89ec7b45f", access_read_only },

  // Wallet commands
    { "acknowledgelostkeys",     &acknowledgelostkeys,     cat_wallet, &acknowledgelostkeys_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "addmultisigaddress",      &addmultisigaddress,      cat_wallet, &addmultisigaddress_helpman, heritage_removed_upstream, "b0bd7231da33", access_free },
    { "addredeemscript",         &addredeemscript,         cat_wallet, &addredeemscript_helpman, heritage_removed_upstream, "c9e4350b4a75", access_free },
    { "backupwallet",            &backupwallet,            cat_wallet, &backupwallet_helpman, heritage_mixed, "658099c7930f", access_elevate },
    { "burn",                    &burn,                    cat_wallet, &burn_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "cancelunbroadcasttransaction", &cancelunbroadcasttransaction, cat_wallet, &cancelunbroadcasttransaction_helpman, heritage_pure_gridcoin, "", access_free },
    { "checkwallet",             &checkwallet,             cat_wallet, &checkwallet_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "claimhtlc",              &claimhtlc,               cat_wallet, &claimhtlc_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "clearautounlock",         &clearautounlock,         cat_wallet, &clearautounlock_helpman, heritage_pure_gridcoin, "", access_elevate_inband },
    { "createhtlc",             &createhtlc,              cat_wallet, &createhtlc_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "createrawtransaction",    &createrawtransaction,    cat_wallet, &createrawtransaction_helpman, heritage_mixed, "50b21e94ef71", access_read_only },
    { "consolidatemsunspent",    &consolidatemsunspent,    cat_wallet, &consolidatemsunspent_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "decoderawtransaction",    &decoderawtransaction,    cat_wallet, &decoderawtransaction_helpman, heritage_mixed, "ee4cdec04193", access_read_only },
    { "decodescript",            &decodescript,            cat_wallet, &decodescript_helpman, heritage_mixed, "be0b18d25b37", access_read_only },
    { "dumpprivkey",             &dumpprivkey,             cat_wallet, &dumpprivkey_helpman, heritage_removed_upstream, "96d3ee80fb58", access_elevate },
    { "dumpseedphrase",          &dumpseedphrase,          cat_wallet, &dumpseedphrase_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "fundrawtransaction",      &fundrawtransaction,      cat_wallet, &fundrawtransaction_helpman, heritage_mixed, "5373087fac94", access_elevate },
    { "dumpwallet",              &dumpwallet,              cat_wallet, &dumpwallet_helpman, heritage_removed_upstream, "eaad3c94f6a6", access_elevate },
    { "encryptwallet",           &encryptwallet,           cat_wallet, &encryptwallet_helpman, heritage_mixed, "7b0696269744", access_elevate_unencrypted },
    { "getaccount",              &getaccount,              cat_wallet, &getaccount_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getaccountaddress",       &getaccountaddress,       cat_wallet, &getaccountaddress_helpman, heritage_pure_gridcoin, "", access_free },
    { "getaddressesbyaccount",   &getaddressesbyaccount,   cat_wallet, &getaddressesbyaccount_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getaddressesbylabel", &getaddressesbylabel, cat_wallet, &getaddressesbylabel_helpman, heritage_mixed, "5058a857a5e1", access_read_only },
    { "getbalance",              &getbalance,              cat_wallet, &getbalance_helpman, heritage_mixed, "4bbd03d840d3", access_read_only },
    { "getbalancedetail",        &getbalancedetail,        cat_wallet, &getbalancedetail_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getnewaddress",           &getnewaddress,           cat_wallet, &getnewaddress_helpman, heritage_mixed, "e503f05f1459", access_free },
    { "getnewpubkey",            &getnewpubkey,            cat_wallet, &getnewpubkey_helpman, heritage_pure_gridcoin, "", access_free },
    { "getrawtransaction",       &getrawtransaction,       cat_wallet, &getrawtransaction_helpman, heritage_mixed, "0da7a920386c", access_read_only },
    { "getrawwallettransaction", &getrawwallettransaction, cat_wallet, &getrawwallettransaction_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "gettxoutproof", &gettxoutproof, cat_wallet, &gettxoutproof_helpman, heritage_mixed, "0a9a9c33566c", access_read_only },
    { "verifytxoutproof", &verifytxoutproof, cat_wallet, &verifytxoutproof_helpman, heritage_mixed, "manual", access_read_only },
    { "getreceivedbyaccount",    &getreceivedbyaccount,    cat_wallet, &getreceivedbyaccount_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getseedphraseinfo",       &getseedphraseinfo,       cat_wallet, &getseedphraseinfo_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getreceivedbyaddress",    &getreceivedbyaddress,    cat_wallet, &getreceivedbyaddress_helpman, heritage_mixed, "abf78a6d1f07", access_read_only },
    { "getreceivedbylabel",      &getreceivedbylabel,      cat_wallet, &getreceivedbylabel_helpman, heritage_mixed, "7c0f5e283380", access_read_only },
    { "gettransaction",          &gettransaction,          cat_wallet, &gettransaction_helpman, heritage_mixed, "b82e0de9cd38", access_read_only },
    { "abandontransaction",      &abandontransaction,      cat_wallet, &abandontransaction_helpman, heritage_mixed, "8a15aece8d9f", access_free },
    { "getunconfirmedbalance",   &getunconfirmedbalance,   cat_wallet, &getunconfirmedbalance_helpman, heritage_removed_upstream, "e169db2f48c0", access_read_only },
    { "getwalletinfo",           &getwalletinfo,           cat_wallet, &getwalletinfo_helpman, heritage_mixed, "df398b4625cb", access_read_only },
    { "importprivkey",           &importprivkey,           cat_wallet, &importprivkey_helpman, heritage_removed_upstream, "907321bb2292", access_elevate },
    { "importwallet",            &importwallet,            cat_wallet, &importwallet_helpman, heritage_removed_upstream, "eaad3c94f6a6", access_elevate },
    { "inspectwalletstate",      &inspectwalletstate,      cat_wallet, &inspectwalletstate_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "keypoolrefill",           &keypoolrefill,           cat_wallet, &keypoolrefill_helpman, heritage_pure_upstream, "90973fb49630", access_elevate },
    { "listaccounts",            &listaccounts,            cat_wallet, &listaccounts_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listaddressgroupings",    &listaddressgroupings,    cat_wallet, &listaddressgroupings_helpman, heritage_mixed, "manual", access_read_only },
    { "listlabels", &listlabels, cat_wallet, &listlabels_helpman, heritage_mixed, "manual", access_read_only },
    { "listreceivedbyaccount",   &listreceivedbyaccount,   cat_wallet, &listreceivedbyaccount_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listreceivedbyaddress",   &listreceivedbyaddress,   cat_wallet, &listreceivedbyaddress_helpman, heritage_mixed, "4b8fb0ed2cee", access_read_only },
    { "listreceivedbylabel",     &listreceivedbylabel,     cat_wallet, &listreceivedbylabel_helpman, heritage_mixed, "4b8fb0ed2cee", access_read_only },
    { "listsinceblock",          &listsinceblock,          cat_wallet, &listsinceblock_helpman, heritage_mixed, "4ac802bc4b7c", access_read_only },
    { "liststakes",              &liststakes,              cat_wallet, &liststakes_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listtransactions",        &listtransactions,        cat_wallet, &listtransactions_helpman, heritage_mixed, "60208a325cb1", access_read_only },
    { "listunspent",             &listunspent,             cat_wallet, &listunspent_helpman, heritage_mixed, "55713032beff", access_read_only },
    { "consolidateunspent",      &consolidateunspent,      cat_wallet, &consolidateunspent_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "makekeypair",             &makekeypair,             cat_wallet, &makekeypair_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "makeseedphrase",          &makeseedphrase,          cat_wallet, &makeseedphrase_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "maintainbackups",         &maintainbackups,         cat_wallet, &maintainbackups_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "migratelabels", &migratelabels, cat_wallet, &migratelabels_helpman, heritage_pure_gridcoin, "", access_free },
    { "move",                    &movecmd,                 cat_wallet, &movecmd_helpman, heritage_pure_gridcoin, "", access_free },
    { "rainbymagnitude",         &rainbymagnitude,         cat_wallet, &rainbymagnitude_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "refundhtlc",             &refundhtlc,              cat_wallet, &refundhtlc_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "repairwallet",            &repairwallet,            cat_wallet, &repairwallet_helpman, heritage_pure_gridcoin, "", access_free },
    { "resendtx",                &resendtx,                cat_wallet, &resendtx_helpman, heritage_removed_upstream, "e169db2f48c0", access_free },
    { "reservebalance",          &reservebalance,          cat_wallet, &reservebalance_helpman, heritage_pure_gridcoin, "", access_free },
    { "restoreseedphrase",       &restoreseedphrase,       cat_wallet, &restoreseedphrase_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "scanforunspent",          &scanforunspent,          cat_wallet, &scanforunspent_helpman, heritage_pure_gridcoin, "", access_free },
    { "sendfrom",                &sendfrom,                cat_wallet, &sendfrom_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "sendmany",                &sendmany,                cat_wallet, &sendmany_helpman, heritage_mixed, "c48e33af5e40", access_elevate },
    { "sendrawtransaction",      &sendrawtransaction,      cat_wallet, &sendrawtransaction_helpman, heritage_mixed, "52fce61c2242", access_free },
    { "sendtoaddress",           &sendtoaddress,           cat_wallet, &sendtoaddress_helpman, heritage_mixed, "ce89abdb7a10", access_elevate },
    { "setaccount",              &setaccount,              cat_wallet, &setaccount_helpman, heritage_pure_gridcoin, "", access_free },
    { "setautounlock",           &setautounlock,           cat_wallet, &setautounlock_helpman, heritage_pure_gridcoin, "", access_elevate_inband },
    { "setlabel", &setlabel, cat_wallet, &setlabel_helpman, heritage_pure_upstream, "737f242a3755", access_free },
    { "sethdseed",               &sethdseed,               cat_wallet, &sethdseed_helpman, heritage_removed_upstream, "dab6675cb642", access_elevate },
    { "settxfee",                &settxfee,                cat_wallet, &settxfee_helpman, heritage_removed_upstream, "468a6a9ff691", access_elevate },
    { "splitunspent",            &splitunspent,            cat_wallet, &splitunspent_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "stakelimit",              &stakelimit,              cat_wallet, &stakelimit_helpman, heritage_pure_gridcoin, "", access_free },
    { "signmessage",             &signmessage,             cat_wallet, &signmessage_helpman, heritage_mixed, "6b1488c62c48", access_elevate },
    { "signrawtransaction",      &signrawtransaction,      cat_wallet, &signrawtransaction_helpman, heritage_removed_upstream, "d75693d24eec", access_elevate },
    { "signrawtransactionwithkey",    &signrawtransactionwithkey,    cat_wallet, &signrawtransactionwithkey_helpman, heritage_mixed, "6aca6f6eb6c9", access_read_only },
    { "signrawtransactionwithwallet", &signrawtransactionwithwallet, cat_wallet, &signrawtransactionwithwallet_helpman, heritage_mixed, "1d9359847326", access_elevate },
    { "sweepuncoveredcoins",     &sweepuncoveredcoins,     cat_wallet, &sweepuncoveredcoins_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "upgradewallet",           &upgradewallet,           cat_wallet, &upgradewallet_helpman, heritage_removed_upstream, "2b104a7e47cc", access_elevate },
    { "validateaddress",         &validateaddress,         cat_wallet, &validateaddress_helpman, heritage_mixed, "97873d91c025", access_read_only },
    { "validatepubkey",          &validatepubkey,          cat_wallet, &validatepubkey_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "verifymessage",           &verifymessage,           cat_wallet, &verifymessage_helpman, heritage_mixed, "c9cdde03d99c", access_read_only },
    { "walletlock",              &walletlock,              cat_wallet, &walletlock_helpman, heritage_pure_upstream, "e169db2f48c0", access_free },
    { "walletpassphrase",        &walletpassphrase,        cat_wallet, &walletpassphrase_helpman, heritage_mixed, "2c3e2b290e76", access_elevate_inband },
    { "walletrecord",            &walletrecord,            cat_wallet, &walletrecord_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "walletpassphrasechange",  &walletpassphrasechange,  cat_wallet, &walletpassphrasechange_helpman, heritage_mixed, "ab947140d4c5", access_elevate_inband },
    { "walletdiagnose",          &walletdiagnose,          cat_wallet, &walletdiagnose_helpman, heritage_pure_gridcoin, "", access_read_only },

  // PSGT commands
    { "analyzepsgt",             &analyzepsgt,             cat_wallet, &analyzepsgt_helpman, heritage_mixed, "96a51f778705", access_read_only },
    { "createpsgt",              &createpsgt,              cat_wallet, &createpsgt_helpman, heritage_mixed, "d834d7a48b91", access_read_only },
    { "decodepsgt",              &decodepsgt,              cat_wallet, &decodepsgt_helpman, heritage_mixed, "b20178d7ef4b", access_read_only },
    { "combinepsgt",             &combinepsgt,             cat_wallet, &combinepsgt_helpman, heritage_mixed, "b8c2d95892e8", access_read_only },
    { "finalizepsgt",            &finalizepsgt,            cat_wallet, &finalizepsgt_helpman, heritage_mixed, "bc3c28ffc9eb", access_read_only },
    { "walletprocesspsgt",       &walletprocesspsgt,       cat_wallet, &walletprocesspsgt_helpman, heritage_mixed, "07d707e85e80", access_elevate },
    { "utxoupdatepsgt",          &utxoupdatepsgt,          cat_wallet, &utxoupdatepsgt_helpman, heritage_mixed, "bcc738b59c8b", access_read_only },
    { "converttopsgt",           &converttopsgt,           cat_wallet, &converttopsgt_helpman, heritage_mixed, "633cdf5f2833", access_read_only },
    { "walletcreatefundedpsgt",  &walletcreatefundedpsgt,  cat_wallet, &walletcreatefundedpsgt_helpman, heritage_mixed, "d2f84eca950d", access_elevate },

  // PSGT pool commands (#2910 Phase II)
    { "submitpsgt",              &submitpsgt,              cat_wallet, &submitpsgt_helpman, heritage_pure_gridcoin, "", access_free },
    { "listpsgtpool",            &listpsgtpool,            cat_wallet, &listpsgtpool_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "signpsgtinpool",          &signpsgtinpool,          cat_wallet, &signpsgtinpool_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "removepsgtfrompool",      &removepsgtfrompool,      cat_wallet, &removepsgtfrompool_helpman, heritage_pure_gridcoin, "", access_free },
    { "getpsgtpoolinfo",         &getpsgtpoolinfo,         cat_wallet, &getpsgtpoolinfo_helpman, heritage_pure_gridcoin, "", access_read_only },

  // Staking commands
    { "advertisebeacon",         &advertisebeacon,         cat_staking, &advertisebeacon_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "advertisebeaconv3",       &advertisebeaconv3,       cat_staking, &advertisebeaconv3_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "beaconauth",              &beaconauth,              cat_staking, &beaconauth_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "beaconconvergence",       &beaconconvergence,       cat_staking, &beaconconvergence_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "beaconreport",            &beaconreport,            cat_staking, &beaconreport_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "beaconstatus",            &beaconstatus,            cat_staking, &beaconstatus_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "createmrcrequest",        &createmrcrequest,        cat_staking, &createmrcrequest_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "explainmagnitude",        &explainmagnitude,        cat_staking, &explainmagnitude_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "generate",                &generate,                cat_staking, &generate_helpman, heritage_pure_gridcoin, "", access_free },
    { "generatetoaddress",       &generatetoaddress,       cat_staking, &generatetoaddress_helpman, heritage_mixed, "manual", access_free },
    { "generatesuperblock",      &generatesuperblock,      cat_staking, &generatesuperblock_helpman, heritage_pure_gridcoin, "", access_free },
    { "getlaststake",            &getlaststake,            cat_staking, &getlaststake_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getmrcinfo",              &getmrcinfo,              cat_staking, &getmrcinfo_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getstakinginfo",          &getstakinginfo,          cat_staking, &getstakinginfo_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getmininginfo",           &getstakinginfo,          cat_staking, &getstakinginfo_helpman, heritage_pure_gridcoin, "", access_read_only }, //alias for getstakinginfo (compatibility)
    { "lifetime",                &lifetime,                cat_staking, &lifetime_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "magnitude",               &magnitude,               cat_staking, &magnitude_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "pendingbeaconreport",     &pendingbeaconreport,     cat_staking, &pendingbeaconreport_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "resetcpids",              &resetcpids,              cat_staking, &resetcpids_helpman, heritage_pure_gridcoin, "", access_free },
    { "revokebeacon",            &revokebeacon,            cat_staking, &revokebeacon_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "superblockage",           &superblockage,           cat_staking, &superblockage_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "superblocks",             &superblocks,             cat_staking, &superblocks_helpman, heritage_pure_gridcoin, "", access_read_only },

  // Developer commands
    { "auditsnapshotaccrual",    &auditsnapshotaccrual,    cat_developer, &auditsnapshotaccrual_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "auditsnapshotaccruals",   &auditsnapshotaccruals,   cat_developer, &auditsnapshotaccruals_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "addkey",                  &addkey,                  cat_developer, &addkey_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "registerpool", &registerpool, cat_staking, &registerpool_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "withdrawpool", &withdrawpool, cat_staking, &withdrawpool_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "approvepool", &approvepool, cat_developer, &approvepool_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "authorizepool", &authorizepool, cat_developer, &authorizepool_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "removepool", &removepool, cat_developer, &removepool_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "listpools", &listpools, cat_developer, &listpools_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "beaconaudit",             &beaconaudit,             cat_developer, &beaconaudit_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "changesettings",          &changesettings,          cat_developer, &changesettings_helpman, heritage_pure_gridcoin, "", access_settings },
    { "currentcontractaverage",  &currentcontractaverage,  cat_developer, &currentcontractaverage_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "debug",                   &debug,                   cat_developer, &debug_helpman, heritage_pure_gridcoin, "", access_free },
    { "dumpcontracts",           &dumpcontracts,           cat_developer, &dumpcontracts_helpman, heritage_pure_gridcoin, "", access_free },
    { "exportstats1",            &rpc_exportstats,         cat_developer, &rpc_exportstats_helpman, heritage_pure_gridcoin, "", access_free },
    { "getblockstats",           &rpc_getblockstats,       cat_developer, &rpc_getblockstats_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getrecentblocks",         &rpc_getrecentblocks,     cat_developer, &rpc_getrecentblocks_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getrawprojectstatus",     &getrawprojectstatus,     cat_developer, &getrawprojectstatus_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "inspectaccrualsnapshot",  &inspectaccrualsnapshot,  cat_developer, &inspectaccrualsnapshot_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listalerts",              &listalerts,              cat_developer, &listalerts_helpman, heritage_removed_upstream, "1b838be933d7", access_read_only },
    { "listprojects",            &listprojects,            cat_developer, &listprojects_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getautogreylist",         &getautogreylist,         cat_developer, &getautogreylist_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listprotocolentries",     &listprotocolentries,     cat_developer, &listprotocolentries_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listresearcheraccounts",  &listresearcheraccounts,  cat_developer, &listresearcheraccounts_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listscrapers",            &listscrapers,            cat_developer, &listscrapers_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listsidestakes",          &listsidestakes,           cat_developer, &listsidestakes_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listmandatorysidestakes", &listmandatorysidestakes, cat_developer, &listmandatorysidestakes_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listsettings",            &listsettings,            cat_developer, &listsettings_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "logging",                 &logging,                 cat_developer, &logging_helpman, heritage_mixed, "manual", access_free },
    { "network",                 &network,                 cat_developer, &network_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "parseaccrualsnapshotfile",&parseaccrualsnapshotfile,cat_developer, &parseaccrualsnapshotfile_helpman, heritage_pure_gridcoin, "", access_free },
    { "parselegacysb",           &parselegacysb,           cat_developer, &parselegacysb_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "projects",                &projects,                cat_developer, &projects_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "readdata",                &readdata,                cat_developer, &readdata_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "reorganize",              &rpc_reorganize,          cat_developer, &rpc_reorganize_helpman, heritage_pure_gridcoin, "", access_free },
    { "sendalert",               &sendalert,               cat_developer, &sendalert_helpman, heritage_removed_upstream, "23feaca9b1f5", access_free },
    { "sendalert2",              &sendalert2,              cat_developer, &sendalert2_helpman, heritage_removed_upstream, "088679c27b11", access_free },
    { "sendblock",               &sendblock,               cat_developer, &sendblock_helpman, heritage_pure_gridcoin, "", access_free },
    { "superblockaverage",       &superblockaverage,       cat_developer, &superblockaverage_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "versionreport",           &versionreport,           cat_developer, &versionreport_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "votewithclaim",           &votewithclaim,           cat_developer, &votewithclaim_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "writedata",               &writedata,               cat_developer, &writedata_helpman, heritage_pure_gridcoin, "", access_elevate },

    { "listmanifests",           &listmanifests,           cat_developer, &listmanifests_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getmpart",                &getmpart,                cat_developer, &getmpart_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "sendscraperfilemanifest", &sendscraperfilemanifest, cat_developer, &sendscraperfilemanifest_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "savescraperfilemanifest", &savescraperfilemanifest, cat_developer, &savescraperfilemanifest_helpman, heritage_pure_gridcoin, "", access_free },
    { "deletecscrapermanifest",  &deletecscrapermanifest,  cat_developer, &deletecscrapermanifest_helpman, heritage_pure_gridcoin, "", access_free },
    { "archivelog",              &archivelog,              cat_developer, &archivelog_helpman, heritage_pure_gridcoin, "", access_free },
    { "testnewsb",               &testnewsb,               cat_developer, &testnewsb_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "convergencereport",       &convergencereport,       cat_developer, &convergencereport_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "scraperreport",           &scraperreport,           cat_developer, &scraperreport_helpman, heritage_pure_gridcoin, "", access_read_only },

  // Network commands
    { "addnode",                 &addnode,                 cat_network, &addnode_helpman, heritage_mixed, "00f3ee2c1fd4", access_free },
    { "askforoutstandingblocks", &askforoutstandingblocks, cat_network, &askforoutstandingblocks_helpman, heritage_pure_gridcoin, "", access_free },
    { "getblockchaininfo",       &getblockchaininfo,       cat_network, &getblockchaininfo_helpman, heritage_mixed, "1d89fd23ddb0", access_read_only },
    { "getnetworkinfo",          &getnetworkinfo,          cat_network, &getnetworkinfo_helpman, heritage_mixed, "54255a461949", access_read_only },
    { "clearbanned",             &clearbanned,             cat_network, &clearbanned_helpman, heritage_mixed, "e169db2f48c0", access_free },
    { "disconnectnode",          &disconnectnode,          cat_network, &disconnectnode_helpman, heritage_pure_upstream, "b194f6d2d2e2", access_free },
    { "currenttime",             &currenttime,             cat_network, &currenttime_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getaddednodeinfo",        &getaddednodeinfo,        cat_network, &getaddednodeinfo_helpman, heritage_mixed, "3825ee523156", access_read_only },
    { "getnodeaddresses",        &getnodeaddresses,        cat_network, &getnodeaddresses_helpman, heritage_mixed, "c696e3da4da2", access_read_only },
    { "getbestblockhash",        &getbestblockhash,        cat_network, &getbestblockhash_helpman, heritage_pure_upstream, "e169db2f48c0", access_read_only },
    { "getblock",                &getblock,                cat_network, &getblock_helpman, heritage_mixed, "ef9d1e297dba", access_read_only },
    { "getblockbynumber",        &getblockbynumber,        cat_network, &getblockbynumber_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getblockbymintime",       &getblockbymintime,       cat_network, &getblockbymintime_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getblocksbatch",          &getblocksbatch,          cat_network, &getblocksbatch_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getblockcount",           &getblockcount,           cat_network, &getblockcount_helpman, heritage_pure_upstream, "e169db2f48c0", access_read_only },
    { "setmocktime",             &setmocktime,             cat_developer, &setmocktime_helpman, heritage_mixed, "994b2dfc6e39", access_free },
    { "getblockhash",            &getblockhash,            cat_network, &getblockhash_helpman, heritage_pure_upstream, "bd157738fbdb", access_read_only },
    { "getburnreport",           &getburnreport,           cat_network, &getburnreport_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getcheckpoint",           &getcheckpoint,           cat_network, &getcheckpoint_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getclockstats",           &getclockstats,           cat_network, &getclockstats_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getconnectioncount",      &getconnectioncount,      cat_network, &getconnectioncount_helpman, heritage_pure_upstream, "e169db2f48c0", access_read_only },
    { "getdifficulty",           &getdifficulty,           cat_network, &getdifficulty_helpman, heritage_mixed, "400047400aac", access_read_only },
    { "getinfo",                 &getinfo,                 cat_network, &getinfo_helpman, heritage_removed_upstream, "1e5e3bf87281", access_read_only },
    { "getnettotals",            &getnettotals,            cat_network, &getnettotals_helpman, heritage_mixed, "ca8fae8b33d9", access_read_only },
    { "getpeerinfo",             &getpeerinfo,             cat_network, &getpeerinfo_helpman, heritage_mixed, "4720f2ba0e5d", access_read_only },
    { "getrawmempool",           &getrawmempool,           cat_network, &getrawmempool_helpman, heritage_mixed, "3c50ec109dbb", access_read_only },
    { "getmempoolentry", &getmempoolentry, cat_network, &getmempoolentry_helpman, heritage_mixed, "961d91ecced1", access_read_only },
    { "getmempoolinfo", &getmempoolinfo, cat_network, &getmempoolinfo_helpman, heritage_mixed, "218a7675dffa", access_read_only },
    { "testmempoolaccept", &testmempoolaccept, cat_network, &testmempoolaccept_helpman, heritage_mixed, "3119a888d278", access_read_only },
    { "listbanned",              &listbanned,              cat_network, &listbanned_helpman, heritage_mixed, "2c86549f9bbd", access_read_only },
    { "networktime",             &networktime,             cat_network, &networktime_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "ping",                    &ping,                    cat_network, &ping_helpman, heritage_pure_upstream, "e169db2f48c0", access_free },
    { "setban",                  &setban,                  cat_network, &setban_helpman, heritage_mixed, "b5a439644c97", access_free },
    { "showblock",               &showblock,               cat_network, &showblock_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "stop",                    &stop,                    cat_network, &stop_helpman, heritage_pure_upstream, "e169db2f48c0", access_free },

  // Voting commands
    { "addpoll",                 &addpoll,                 cat_voting, &addpoll_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "getpollresults",          &getpollresults,          cat_voting, &getpollresults_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "getvotingclaim",          &getvotingclaim,          cat_voting, &getvotingclaim_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "listpolls",               &listpolls,               cat_voting, &listpolls_helpman, heritage_pure_gridcoin, "", access_read_only },
    { "testpollnotification",    &testpollnotification,    cat_voting, &testpollnotification_helpman, heritage_pure_gridcoin, "", access_free },
    { "vote",                    &vote,                    cat_voting, &vote_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "votebyid",                &votebyid,                cat_voting, &votebyid_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "removepoll",              &removepoll,              cat_voting, &removepoll_helpman, heritage_pure_gridcoin, "", access_elevate },
    { "votedetails",             &votedetails,             cat_voting, &votedetails_helpman, heritage_pure_gridcoin, "", access_read_only },
};

static constexpr const char* DEPRECATED_RPCS[] {
        "debug",
        "getaccount",
        "getaccountaddress",
        "getaddressesbyaccount",
        "getreceivedbyaccount",
        "listaccounts",
        "listreceivedbyaccount",
        "move",
        "setaccount",
        "signrawtransaction",
        "vote",
};

CRPCTable::CRPCTable()
{
    for (const auto& cmd : vRPCCommands)
    {
        mapCommands[cmd.name] = &cmd;
    }
}

const CRPCCommand* CRPCTable::operator[](string name) const
{
    auto it = mapCommands.find(name);
    if (it == mapCommands.end()) {
        return nullptr;
    }
    return it->second;
}

void ErrorReply(std::ostream& stream, const UniValue& objError, const UniValue& id)
{
    // Send error reply from json-rpc error object
    int nStatus = HTTP_INTERNAL_SERVER_ERROR;
    int code = find_value(objError, "code").get_int();
    if (code == RPC_INVALID_REQUEST) nStatus = HTTP_BAD_REQUEST;
    else if (code == RPC_METHOD_NOT_FOUND) nStatus = HTTP_NOT_FOUND;
    string strReply = JSONRPCReply(NullUniValue, objError, id);
    stream << HTTPReply(nStatus, strReply, false) << std::flush;
}

//! -rpcallowip, parsed once at RPC start.
//!
//! Two forms are kept because two forms are in the field. Anything
//! LookupSubNet() accepts -- a CIDR prefix, an address/netmask pair, or a bare
//! address, v4 or v6 -- becomes a CSubNet and is matched numerically. Anything
//! else stays a string and is matched with WildcardMatch(), which is what this
//! function did for every entry before, and is what makes forms like
//! "192.168.1.*" keep working.
//!
//! Parsing every entry on every connection would be wasteful, but that is not
//! the reason this is hoisted: LookupSubNet() reaches LookupHost(), and doing
//! name resolution on the request path of an ACL is not something to leave
//! available even with lookups disabled.
struct RPCAllowEntry
{
    CSubNet subnet;         //!< valid when is_subnet
    std::string pattern;    //!< used when !is_subnet
    bool is_subnet{false};
};

static std::vector<RPCAllowEntry> g_rpc_allow_list;
static bool g_rpc_allow_list_parsed{false};

//! Parse -rpcallowip. Logs what each entry resolved to, because the failure
//! this replaces was silent: an entry that matched nothing produced a listener
//! that rejected everything, with nothing in the log to say why.
void InitRPCAllowList(const std::vector<std::string>& entries)
{
    g_rpc_allow_list.clear();

    for (const std::string& strAllow : entries) {
        RPCAllowEntry entry;

        CSubNet subnet;
        if (LookupSubNet(strAllow.c_str(), subnet) && subnet.IsValid()) {
            entry.subnet = subnet;
            entry.is_subnet = true;
            LogPrintf("RPC: -rpcallowip %s allows %s\n", strAllow, subnet.ToString());
        } else {
            entry.pattern = strAllow;
            LogPrintf("RPC: -rpcallowip %s is not an address or subnet; matching it as a "
                      "wildcard pattern against the peer address text\n", strAllow);
        }

        g_rpc_allow_list.push_back(entry);
    }

    g_rpc_allow_list_parsed = true;
}

void InitRPCAllowList()
{
    InitRPCAllowList(gArgs.GetArgs("-rpcallowip"));
}

bool ClientAllowed(const boost::asio::ip::address& address)
{
    // Make sure that IPv4-compatible and IPv4-mapped IPv6 addresses are treated as IPv4 addresses
    if (address.is_v6()
     && (address.to_v6() <= boost::asio::ip::make_address_v6("::ffff:ffff")
      || address.to_v6().is_v4_mapped())
     && !(address.to_v6() == asio::ip::address_v6::loopback() || address.to_v6() == asio::ip::make_address_v6("::"))) {
        auto address6 = address.to_v6();
        auto bytes = address6.to_bytes();

        return ClientAllowed(boost::asio::ip::address_v4({bytes[12], bytes[13], bytes[14], bytes[15]}));
    }

    if (address == asio::ip::address_v4::loopback()
     || address == asio::ip::address_v6::loopback()
     || (address.is_v4()
         // Check whether IPv4 addresses match 127.0.0.0/8 (loopback subnet)
      && (address.to_v4().to_bytes()[0] == 127)))
        return true;

    // Fail closed if the list was somehow never parsed, rather than falling
    // back to an unparsed read that would allow nothing anyway but silently.
    if (!g_rpc_allow_list_parsed) {
        LogPrintf("RPC: WARNING - allow list consulted before it was parsed; denying %s\n",
                  address.to_string());
        return false;
    }

    const string strAddress = address.to_string();

    CNetAddr netaddr;
    const bool have_netaddr = LookupHost(strAddress.c_str(), netaddr, false);

    for (const RPCAllowEntry& entry : g_rpc_allow_list) {
        if (entry.is_subnet) {
            if (have_netaddr && entry.subnet.Match(netaddr)) return true;
        } else if (WildcardMatch(strAddress, entry.pattern)) {
            return true;
        }
    }

    return false;
}

void ServiceConnection(AcceptedConnection *conn);

// Forward declaration required for RPCListen
template <typename Protocol>
static void RPCAcceptHandler(boost::shared_ptr< basic_socket_acceptor<Protocol> > acceptor,
                             std::shared_ptr<AcceptedConnection> conn,
                             const boost::system::error_code& error);

/**
 * Sets up I/O resources to accept and handle a new connection.
 */
template <typename Protocol>
static void RPCListen(boost::shared_ptr< basic_socket_acceptor<Protocol> > acceptor)
{
    // Accept connection. The pending handler owns the connection: when the
    // accept is aborted at shutdown, StopRPCThreads() may stop the io_context
    // before a worker runs that handler, and destroying the io_context then
    // destroys the handler without calling it.
    auto conn = std::make_shared<AcceptedConnectionImpl<Protocol>>(GetIOServiceFromPtr(acceptor));

#ifdef WIN32
    acceptor->async_accept(
                conn->socket,
                conn->peer,
                boost::bind(&RPCAcceptHandler<Protocol>,
                            acceptor,
                            conn,
                            boost::asio::placeholders::error));
#else
    // Wait for the listener to become readable and accept in the handler, so the accepted descriptor
    // is created close-on-exec by AcceptCloexec rather than by asio's plain accept.
    acceptor->async_wait(
                boost::asio::socket_base::wait_read,
                boost::bind(&RPCAcceptHandler<Protocol>,
                            acceptor,
                            conn,
                            boost::asio::placeholders::error));
#endif
}

/**
 * Accept and handle incoming connection.
 */
template <typename Protocol>
static void RPCAcceptHandler(boost::shared_ptr< basic_socket_acceptor<Protocol> > acceptor,
                             std::shared_ptr<AcceptedConnection> conn,
                             const boost::system::error_code& error)
{
    // Immediately start accepting new connections, except when we're cancelled or our socket is closed.
    if (error != asio::error::operation_aborted && acceptor->is_open())
        RPCListen(acceptor);

    // TODO : Actually handle errors
    if (!error)
    {
#ifdef WIN32
        // First, before anything can start a child process: make the accepted socket non-inheritable.
        // A child started on another thread between AcceptEx completing and this call can still inherit it.
        // RPCListen accepted into an AcceptedConnectionImpl<Protocol>; a connection of another type is
        // dropped, its socket closed with it, as the accept below drops one.
        AcceptedConnectionImpl<Protocol>* accepted = dynamic_cast<AcceptedConnectionImpl<Protocol>*>(conn.get());
        if (!accepted) return;
        // asio's Windows native_handle() is a class that converts to the SOCKET.
        const SOCKET accepted_socket = accepted->socket.native_handle();
        SetHandleInformation(reinterpret_cast<HANDLE>(accepted_socket), HANDLE_FLAG_INHERIT, 0);
#else
        // Only one async_wait is outstanding, but readiness can be spurious and a client can reset
        // before it is accepted, so accept may find nothing (EAGAIN, which is also EWOULDBLOCK on
        // every platform built here) and the handler then simply returns. On macOS accept and
        // FD_CLOEXEC are two calls, so a child started on another thread between them can still
        // inherit the socket.
        sockaddr_storage ss;
        socklen_t ss_len = sizeof(ss);
        const SOCKET fd = AcceptCloexec(acceptor->native_handle(), reinterpret_cast<sockaddr*>(&ss), &ss_len);
        if (fd == INVALID_SOCKET) {
            const int err = errno;
            if (err != EAGAIN && err != ECONNABORTED && err != EINTR) {
                LogPrintf("RPC: accept failed: %s", strerror(err));
            }
            return;
        }

        AcceptedConnectionImpl<Protocol>* accepted = dynamic_cast<AcceptedConnectionImpl<Protocol>*>(conn.get());
        boost::system::error_code assign_ec;
        if (accepted) {
            accepted->socket.assign(ss.ss_family == AF_INET6 ? Protocol::v6() : Protocol::v4(), fd, assign_ec);
        }
        if (!accepted || assign_ec) {
            ::close(fd);
            return;
        }

        if (ss_len > accepted->peer.capacity()) ss_len = accepted->peer.capacity();
        accepted->peer.resize(ss_len);
        memcpy(accepted->peer.data(), &ss, ss_len);
#endif
        // Restrict callers by IP.  It is important to
        // do this before starting client thread, to filter out
        // certain DoS and misbehaving clients.
        AcceptedConnectionImpl<ip::tcp>* tcp_conn = dynamic_cast< AcceptedConnectionImpl<ip::tcp>* >(conn.get());

        // Before the allow-list test, so it covers the rejection path too.
        //
        // Two things happen here: the socket is forced into blocking mode, which
        // the stream device requires to tell a deadline from "nothing yet", and
        // the read/write deadline is applied. Without the deadline a client that
        // opens a connection and then sends nothing keeps this worker blocked in
        // read() for as long as it cares to, and there are only -rpcthreads of
        // them.
        //
        // The rejection path needs it just as much. Writing the 403 below is a
        // blocking send: a client that stops reading -- letting its receive
        // window close -- parks this worker there indefinitely. That one costs
        // an attacker nothing at all, since failing the allow-list means it
        // never had to present a credential.
        if (tcp_conn) SetRPCSocketTimeouts(tcp_conn->socket);

        if (tcp_conn && !ClientAllowed(tcp_conn->peer.address()))
        {
            // The 403 was previously suppressed when TLS was in use, to avoid
            // replying inside a handshake that had not completed. With -rpcssl
            // gone there is no handshake to be inside, so a rejected client is
            // always told why rather than seeing an unexplained closed socket.
            conn->stream() << HTTPReply(HTTP_FORBIDDEN, "", false) << std::flush;
        }
        else
        {
            // Register before servicing so a concurrent StopRPCThreads() can
            // wake us out of the blocking read loop. If the server is already
            // stopping we skip servicing entirely rather than park with no
            // drain left to interrupt us (issue #3123).
            if (RegisterRPCConnection(conn.get()))
            {
                ServiceConnection(conn.get());
                UnregisterRPCConnection(conn.get());
            }
        }

        conn->close();
    }
}

//! Open an RPC listener socket. The socket is created non-inheritable. On Windows it takes
//! SO_EXCLUSIVEADDRUSE and no reuse_address. Elsewhere reuse_address is set, which permits a rebind
//! over TIME_WAIT. Throws boost::system::system_error.
static void OpenRpcAcceptor(boost::asio::ip::tcp::acceptor& acceptor, const boost::asio::ip::tcp& protocol)
{
    // Not const: closesocket() takes it by reference, to reset it.
    SOCKET fd = CreateCloexecSocket(protocol.family(), SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) {
#ifdef WIN32
        const int err = ::WSAGetLastError();
#else
        const int err = errno;
#endif
        throw boost::system::system_error(boost::system::error_code(err, boost::system::system_category()),
                                          "RPC socket creation");
    }

    boost::system::error_code ec;
    acceptor.assign(protocol, fd, ec);
    if (ec) {
#ifdef WIN32
        ::closesocket(fd);
#else
        ::close(fd);
#endif
        throw boost::system::system_error(ec, "RPC socket assign");
    }

#ifdef WIN32
    const BOOL exclusive = TRUE;
    if (::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                     sizeof(exclusive)) != 0) {
        const int err = ::WSAGetLastError();
        boost::system::error_code close_ec;
        acceptor.close(close_ec);
        throw boost::system::system_error(boost::system::error_code(err, boost::system::system_category()),
                                          "SO_EXCLUSIVEADDRUSE");
    }
#else
    acceptor.set_option(boost::asio::ip::tcp::acceptor::reuse_address(true));
    // The accept handler calls accept directly and must never block there.
    acceptor.native_non_blocking(true, ec);
    if (ec) {
        boost::system::error_code close_ec;
        acceptor.close(close_ec);
        throw boost::system::system_error(ec, "RPC socket non-blocking");
    }
#endif
}

RpcBindError BindRpcAcceptorForTest(const std::string& address, unsigned short port,
                                    const std::function<void(unsigned short)>& while_listening)
{
    boost::asio::io_context io;
    boost::asio::ip::tcp::acceptor acceptor(io);
    const boost::asio::ip::tcp::endpoint endpoint(boost::asio::ip::make_address(address), port);
    try {
        OpenRpcAcceptor(acceptor, endpoint.protocol());
        acceptor.bind(endpoint);
        acceptor.listen();
    } catch (const boost::system::system_error& e) {
        return ClassifyRpcBindError(e.code());
    }
    if (while_listening) while_listening(acceptor.local_endpoint().port());
    return RpcBindError::None;
}

//! Bind one acceptor per -rpcbind entry.
//!
//! Each entry is an address, optionally with a port ("10.0.0.5", "[::1]:1234").
//! Unlike the implicit path this makes no wildcard decision of its own: the
//! operator gets exactly the addresses they named. An entry that fails to bind
//! is reported and skipped rather than aborting the rest, so one bad line in a
//! config does not cost the node every other listener; the caller still treats
//! "none bound at all" as fatal. Every bind is recorded in `attempts` for the caller's decision.
static std::string RpcEndpointString(const boost::asio::ip::tcp::endpoint& endpoint)
{
    return endpoint.address().is_v6() ? strprintf("[%s]:%u", endpoint.address().to_string(), endpoint.port())
                                      : strprintf("%s:%u", endpoint.address().to_string(), endpoint.port());
}

//! Log one failed bind by class and record it. A skip (the address family or address is not on this host)
//! is only informational. A conflict is an error: another program holds the address.
static void RecordRpcBindFailure(std::vector<RpcBindAttempt>& attempts, RpcBindAttempt attempt,
                                 const boost::system::system_error& e)
{
    attempt.result = ClassifyRpcBindError(e.code());
    if (attempt.result == RpcBindError::Skip) {
        LogPrintf("INFO: RPC: not listening on %s: %s", attempt.address, e.what());
    } else if (attempt.result == RpcBindError::Conflict) {
        LogPrintf("ERROR: RPC: %s is already in use by another program (%s)", attempt.address, e.what());
    }
    attempts.push_back(std::move(attempt));
}

static bool StartRPCListenersOn(const std::vector<std::string>& binds, std::string& strerr,
                                std::vector<RpcBindAttempt>& attempts)
{
    using namespace boost::asio;

    const int default_port = gArgs.GetArg("-rpcport", GetDefaultRPCPort());
    bool any = false;

    for (const std::string& spec : binds) {
        int port = default_port;
        std::string host;
        SplitHostPort(spec, port, host);

        if (host.empty()) {
            strerr = strprintf("-rpcbind entry '%s' has no address", spec);
            LogPrintf("ERROR: StartRPCThreads: %s\n", strerr);
            continue;
        }

        boost::system::error_code ec;
        const ip::address addr = ip::make_address(host, ec);
        if (ec) {
            strerr = strprintf("-rpcbind entry '%s' is not a numeric address: %s", spec, ec.message());
            LogPrintf("ERROR: StartRPCThreads: %s\n", strerr);
            continue;
        }

        ip::tcp::endpoint endpoint(addr, static_cast<unsigned short>(port));
        RpcBindAttempt attempt;
        attempt.address = RpcEndpointString(endpoint);
        // Any loopback entry is the node's own RPC address, treated like the default path.
        attempt.conflict_disables_rpc = addr.is_loopback();

        try {
            boost::shared_ptr<ip::tcp::acceptor> acceptor(new ip::tcp::acceptor(*rpc_io_service));

            OpenRpcAcceptor(*acceptor, endpoint.protocol());

            // One address per acceptor, so never dual-stack: a v6 entry binds v6
            // only. Otherwise listing both "::" and "0.0.0.0" -- the natural way
            // to ask for both families explicitly -- would collide on the second
            // bind.
            //
            // Note this differs from the implicit path below, which sets
            // v6_only(loopback) and so gives a dual-stack socket for the
            // wildcard. Moving from -rpcallowip alone to -rpcbind=:: therefore
            // drops IPv4 unless 0.0.0.0 is listed too; the help text says so.
            if (addr.is_v6()) {
                // Throwing overload on purpose: the help text promises an IPv6
                // entry does NOT also accept IPv4, and on a platform where
                // IPV6_V6ONLY cannot be set the socket may default to
                // dual-stack. Swallowing that error would leave the listener
                // quietly accepting IPv4 while the documentation says it does
                // not -- worse than not binding, because the operator has no
                // way to see it. Caught below and reported like any other bind
                // failure, which skips this listener rather than misrepresenting
                // it.
                acceptor->set_option(ip::v6_only(true));
            }

            acceptor->bind(endpoint);
            acceptor->listen(socket_base::max_listen_connections);

            RPCListen(acceptor);
            rpc_acceptors.push_back(acceptor);

            LogPrintf("RPC: bound and listening on %s:%u (-rpcbind)\n",
                      endpoint.address().to_string(), endpoint.port());
            attempts.push_back(std::move(attempt));
            any = true;
        } catch (boost::system::system_error& e) {
            strerr = strprintf(_("An error occurred while setting up the RPC port %u for listening on %s: %s"),
                               port, host, e.what());
            RecordRpcBindFailure(attempts, std::move(attempt), e);
            if (attempts.back().result == RpcBindError::Other) {
                LogPrintf("ERROR: StartRPCThreads: %s", strerr);
            }
        }
    }

    return any;
}

// Set when the listener opens, cleared when initialisation finishes.
static std::atomic<bool> g_rpc_warmup{false};

void SetRPCWarmupFinished()
{
    g_rpc_warmup.store(false, std::memory_order_release);
}

bool RPCIsInWarmup()
{
    return g_rpc_warmup.load(std::memory_order_acquire);
}

void SetRPCWarmupForTest(bool in_warmup)
{
    g_rpc_warmup.store(in_warmup, std::memory_order_release);
}

bool RPCRefusedInWarmup(const std::string& method)
{
    return RPCIsInWarmup() && method != "stop";
}

void ThrowIfRefusedInWarmup(const std::string& method)
{
    if (RPCRefusedInWarmup(method)) {
        throw JSONRPCError(RPC_IN_WARMUP, "Gridcoin is starting up; RPC is available when initialisation finishes");
    }
}

std::string MissingRpcPasswordMessage(const fs::path& conf)
{
    // No password is suggested here. This message goes to debug.log, and to the journal
    // under a service manager, so a password it suggested would be known to whoever can
    // read those. Where this account owns the file, AddMissingRpcCredentials() has normally
    // written generated credentials into it already, so the message is mostly reached where
    // it could not: a file owned by root or another account, or one it could not write. A
    // password set equal to the username, or set empty on the command line, also ends here.
    return strprintf(_("The RPC server needs rpcuser and rpcpassword in the configuration file:\n %s\n"
                       "Add both, with a long random password (you do not need to remember it). "
                       "The username and password MUST NOT be the same.\n"
                       "When this account owns that file and can write it, the core adds whichever of the two is "
                       "missing itself at its next start; it never changes one that is set.\n"
                       "If the file does not exist, create it with owner-readable-only file permissions.\n"
                       "It is also recommended to set alertnotify so you are notified of problems;\n"
                       "for example: alertnotify=echo %%s | mail -s \"Gridcoin Alert\" admin@foo.com\n"),
                     conf.string());
}

void StartRPCThreads()
{
    // Warmup is on from the moment the listener can accept, before the first bind.
    g_rpc_warmup.store(true, std::memory_order_release);

    // Logged unconditionally: the absence of this line in a node's debug.log
    // distinguishes "RPC server never started" from "started but not serving"
    // when diagnosing functional-test RPC-startup timeouts.
    LogPrintf("StartRPCThreads: entered\n");

    InitRPCAllowList();

    strRPCUserColonPass = gArgs.GetArg("-rpcuser", "") + ":" + gArgs.GetArg("-rpcpassword", "");

    if ((gArgs.GetArg("-rpcpassword", "") == "" ||
        (gArgs.GetArg("-rpcuser", "") == gArgs.GetArg("-rpcpassword", ""))))
    {
        uiInterface.ThreadSafeMessageBox(MissingRpcPasswordMessage(GetConfigFile()),
                _("Error"), CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        StartShutdown();
        return;
    }

    // -rpcssl and its three companion options are gone. Warn rather than ignore:
    // an operator who believed the RPC port was wrapped in TLS must find out
    // from the log, not from a packet capture.
    for (const char* removed : {"-rpcssl", "-rpcsslcertificatechainfile",
                                "-rpcsslprivatekeyfile", "-rpcsslciphers"}) {
        if (gArgs.IsArgSet(removed)) {
            LogPrintf("RPC: WARNING - %s is no longer supported and is being ignored. The JSON-RPC "
                      "port does not speak TLS. Restrict it with -rpcbind and -rpcallowip, and "
                      "tunnel it if it must cross an untrusted network.\n", removed);
        }
    }

    assert(rpc_io_service == nullptr);

    // Clear the shutdown latch so a same-process restart (stop then start) can
    // service connections again; StopRPCThreads() sets it true (issue #3123).
    // The set is already empty here (the prior StopRPCThreads()' join_all()
    // guarantees every registered connection was unregistered), but clear it
    // defensively so a future refactor that broke that invariant cannot leave a
    // dangling pointer to be shutdown() on the next teardown.
    {
        std::lock_guard<std::mutex> lock(g_rpc_connections_mutex);
        g_rpc_connections_stopped = false;
        g_rpc_connections.clear();
    }

    rpc_io_service = new ioContext();

    // Where to listen.
    //
    // Historically this was implied by -rpcallowip: setting any allow entry at
    // all moved the listener from loopback to the wildcard address, on every
    // interface. That coupling is surprising in the dangerous direction -- an
    // operator narrowing who may connect simultaneously widens where the socket
    // is reachable -- and there was no way to say "listen here" independently.
    //
    // -rpcbind now says it explicitly. When it is not given the old behaviour is
    // kept exactly, so no existing deployment changes on upgrade, but the
    // implicit widening is logged as a warning rather than happening silently.
    const bool bind_specified = gArgs.IsArgSet("-rpcbind");
    const bool loopback = !bind_specified && !gArgs.IsArgSet("-rpcallowip");

    if (!bind_specified && !loopback) {
        LogPrintf("RPC: WARNING - -rpcallowip is set and -rpcbind is not, so the RPC port is "
                  "being opened on ALL interfaces (%s), not just loopback. Only the allow list "
                  "restricts who may connect. Set -rpcbind to choose the listening address "
                  "explicitly.\n", "0.0.0.0 / ::");
    }

    // The mirror image, and the quieter failure of the two: binding somewhere
    // reachable while the allow list is empty. Loopback is always permitted, so
    // the socket comes up and local clients work, but every remote client is
    // answered 403 -- the port is listening and refusing, which reads like a
    // credential problem rather than a configuration one.
    //
    // Only warn if something non-loopback is actually being bound; -rpcbind
    // pointed at 127.0.0.1 needs no allow list and should not be nagged about.
    if (bind_specified && !gArgs.IsArgSet("-rpcallowip")) {
        for (const std::string& spec : gArgs.GetArgs("-rpcbind")) {
            int port = 0;
            std::string host;
            SplitHostPort(spec, port, host);
            if (host.empty()) continue;

            boost::system::error_code ec;
            const boost::asio::ip::address addr = boost::asio::ip::make_address(host, ec);

            // An unparseable entry is reported by StartRPCListenersOn; treating
            // it as remote here would warn twice about one typo.
            if (ec || addr.is_loopback()) continue;

            LogPrintf("RPC: WARNING - -rpcbind is set to a non-loopback address (%s) but "
                      "-rpcallowip is not set, so the allow list is empty and every remote "
                      "client will be refused with 403 Forbidden. Only loopback can connect. "
                      "Add -rpcallowip for the hosts or subnets that should reach this port.\n",
                      host);
            break;
        }
    }

    // Try a dual IPv6/IPv4 socket, falling back to separate IPv4 and IPv6 sockets
    asio::ip::address bindAddress = loopback ? asio::ip::address_v6::loopback() : asio::ip::address_v6::any();
    ip::tcp::endpoint endpoint(bindAddress, gArgs.GetArg("-rpcport", GetDefaultRPCPort()));
    boost::system::error_code v6_only_error;
    boost::shared_ptr<ip::tcp::acceptor> acceptor(new ip::tcp::acceptor(*rpc_io_service));

    bool fListening = false;
    std::string strerr;
    std::vector<RpcBindAttempt> attempts;

    // Explicit -rpcbind replaces the implicit loopback/wildcard choice entirely.
    // Both paths fall through to the shared decision and the worker-thread
    // startup below -- returning early here would leave the acceptors armed
    // with nothing running io_context::run().
    if (bind_specified) {
        fListening = StartRPCListenersOn(gArgs.GetArgs("-rpcbind"), strerr, attempts);
    } else {
    // Every bind on the implicit path is the node's own RPC address, so a conflict on any of them
    // disables RPC.
    RpcBindAttempt v6_attempt;
    v6_attempt.address = RpcEndpointString(endpoint);
    v6_attempt.conflict_disables_rpc = true;

    try
    {
        OpenRpcAcceptor(*acceptor, endpoint.protocol());

        // Try making the socket dual IPv6/IPv4 (if listening on the "any" address)
        acceptor->set_option(boost::asio::ip::v6_only(loopback), v6_only_error);

        acceptor->bind(endpoint);
        acceptor->listen(socket_base::max_listen_connections);

        RPCListen(acceptor);
        rpc_acceptors.push_back(acceptor);
        LogPrintf("RPC: bound and listening on [%s]:%u\n", endpoint.address().to_string(), endpoint.port());

        attempts.push_back(v6_attempt);
        fListening = true;
    }
    catch(boost::system::system_error &e)
    {
        strerr = strprintf(_("An error occurred while setting up the RPC port %u for listening on IPv6, falling back to IPv4: %s"), endpoint.port(), e.what());

        // Not an error on its own: a host without IPv6 lands here on every start,
        // and the IPv4 listener below is what serves it. A conflict is reported
        // as one by the recorder.
        RecordRpcBindFailure(attempts, v6_attempt, e);
    }

    // A conflict on the IPv6 address already disables RPC, so the IPv4 bind is not tried over it.
    const bool v6_conflict = !attempts.empty() && attempts.back().result == RpcBindError::Conflict;

    if (!v6_conflict)
    {
    RpcBindAttempt v4_attempt;
    v4_attempt.conflict_disables_rpc = true;

    try
    {
        // If dual IPv6/IPv4 failed (or we're opening loopback interfaces only), open IPv4 separately
        if (!fListening || loopback || v6_only_error)
        {
            bindAddress = loopback ? asio::ip::address_v4::loopback() : asio::ip::address_v4::any();
            endpoint.address(bindAddress);
            v4_attempt.address = RpcEndpointString(endpoint);

            acceptor.reset(new ip::tcp::acceptor(*rpc_io_service));
            OpenRpcAcceptor(*acceptor, endpoint.protocol());
            acceptor->bind(endpoint);
            acceptor->listen(socket_base::max_listen_connections);

            RPCListen(acceptor);
            rpc_acceptors.push_back(acceptor);
            LogPrintf("RPC: bound and listening on %s:%u\n", endpoint.address().to_string(), endpoint.port());

            attempts.push_back(v4_attempt);
            fListening = true;
        }
    }
    catch(boost::system::system_error &e)
    {
        strerr = strprintf(_("An error occurred while setting up the RPC port %u for listening on IPv4: %s"), endpoint.port(), e.what());

        const bool v6_up = fListening;
        RecordRpcBindFailure(attempts, v4_attempt, e);

        // With the IPv6 listener up the node starts anyway, and this was the only
        // trace of the failure -- strerr is read only when nothing bound. Say what
        // it costs. On the loopback path the IPv6 socket is bound to ::1, which
        // never serves 127.0.0.1, so IPv4 clients are refused while the node looks
        // healthy. On the wildcard path this bind runs, with the IPv6 listener up,
        // only because v6_only_error is set: turning IPV6_V6ONLY off failed, so the
        // IPv6 socket may or may not already serve IPv4, and the warning says may.
        // The wildcard bind address is not one a client connects to, so it is not
        // named as one. A conflict disables RPC below and is reported there.
        if (v6_up && attempts.back().result != RpcBindError::Conflict) {
            if (loopback) {
                LogPrintf("WARNING: StartRPCThreads: not listening on IPv4 %s:%u: %s. RPC is reachable over "
                          "IPv6 only; clients connecting to 127.0.0.1 will be refused.",
                          endpoint.address().to_string(), endpoint.port(), e.what());
            } else {
                LogPrintf("WARNING: StartRPCThreads: not listening on IPv4 %s:%u: %s. The IPv6 listener could "
                          "not be made dual-stack (%s), so it may not serve IPv4; IPv4 clients may be refused.",
                          endpoint.address().to_string(), endpoint.port(), e.what(), v6_only_error.message());
            }
        }
    }
    } // !v6_conflict
    } // !bind_specified

    // Decide from what actually happened at each bind. Only a conflict (another program holds an address
    // this host has) is acted on specially: the node keeps running without RPC rather than exiting.
    SetRPCBindWarning("");
    const RpcListenOutcome outcome = DecideRpcListenOutcome(attempts);

    if (outcome == RpcListenOutcome::DisabledByConflict)
    {
        std::string first_conflict;
        for (const RpcBindAttempt& a : attempts) {
            if (a.result == RpcBindError::Conflict && a.conflict_disables_rpc) { first_conflict = a.address; break; }
        }
        if (first_conflict.empty()) {
            for (const RpcBindAttempt& a : attempts) {
                if (a.result == RpcBindError::Conflict) { first_conflict = a.address; break; }
            }
        }

        // Nothing may serve: close what did bind and drop the io_service so no worker is ever started.
        for (auto& acc : rpc_acceptors) {
            if (acc && acc->is_open()) {
                boost::system::error_code close_ec;
                acc->close(close_ec);
            }
        }
        rpc_acceptors.clear();
        acceptor.reset();
        delete rpc_io_service;
        rpc_io_service = nullptr;

        const std::string warning = strprintf("RPC server disabled: %s is in use by another program.", first_conflict);
        SetRPCBindWarning(warning);
        const std::string text = warning + " The node keeps running without RPC. Stop that program, then "
                                 "restart Gridcoin to use RPC.";
        LogPrintf("ERROR: %s", text);
        uiInterface.ThreadSafeMessageBox(text, _("Warning"),
                                         CClientUIInterface::ICON_WARNING | CClientUIInterface::BTN_OK);
        return;
    }

    if (outcome == RpcListenOutcome::NothingBound)
    {
        // Log before the message box: ThreadSafeMessageBox has no UI in daemon
        // mode, so without this the failure reason never reaches debug.log and
        // the node exits (via StartShutdown) with no diagnosable cause.
        LogPrintf("ERROR: StartRPCThreads: RPC server failed to listen: %s\n", strerr);
        uiInterface.ThreadSafeMessageBox(strerr, _("Error"), CClientUIInterface::BTN_OK | CClientUIInterface::MODAL);
        StartShutdown();
        return;
    }

    // Serving, but an address that is not the node's own loopback was taken.
    {
        std::string not_listening;
        for (const RpcBindAttempt& a : attempts) {
            if (a.result != RpcBindError::Conflict) continue;
            if (!not_listening.empty()) not_listening += "; ";
            not_listening += strprintf("RPC is not listening on %s: in use by another program.", a.address);
        }
        if (!not_listening.empty()) SetRPCBindWarning(not_listening);
    }

    // Clamp to at least one worker. These threads are the only ones that run
    // ioContext::run(), so -rpcthreads=0 installs the acceptors with nothing to
    // service them: the port listens, no request is ever dispatched, and that
    // includes the "stop" call an operator would use to recover -- the node has
    // to be killed. -rpcthreads is registered ALLOW_ANY, so nothing else
    // rejects the value.
    const int nRPCThreadsArg = gArgs.GetArg("-rpcthreads", 4);
    const int nRPCThreads = std::max(1, nRPCThreadsArg);

    if (nRPCThreads != nRPCThreadsArg) {
        LogPrintf("WARNING: StartRPCThreads: -rpcthreads=%d is below the minimum of 1; using %d.\n",
                  nRPCThreadsArg, nRPCThreads);
    }

    rpc_worker_group = new boost::thread_group();
    for (int i = 0; i < nRPCThreads; i++)
        rpc_worker_group->create_thread(boost::bind(&ioContext::run, rpc_io_service));

    LogPrintf("RPC server started: %u acceptor(s), %d worker thread(s)\n",
              static_cast<unsigned>(rpc_acceptors.size()), nRPCThreads);
}

void StopRPCThreads()
{
    LogPrintf("Stop RPC IO service\n");
    if(!rpc_io_service)
    {
        LogPrintf("RPC IO server not started\n");
        return;
    }

    // Close the listening acceptors before stopping the io_service. This makes
    // any pending async_accept complete with operation_aborted, so no further
    // connection is accepted: a worker that runs RPCAcceptHandler before the
    // stop() below sees !is_open() and does not re-arm, and a handler still
    // queued at stop() is destroyed with the io_service, freeing the connection
    // it owns. This is necessary but not sufficient to unblock join_all() --
    // connections already being serviced are handled by the interrupt loop
    // below (issue #3123).
    for (auto& acc : rpc_acceptors) {
        if (acc && acc->is_open()) {
            boost::system::error_code ec;
            acc->close(ec);
        }
    }
    rpc_acceptors.clear();

    // Closing the acceptors above only stops *new* connections. An established
    // keep-alive client leaves its worker blocked in a synchronous read inside
    // ServiceConnection(), which io_service->stop() cannot interrupt (that
    // worker is not in the io_service run loop -- it is parked in recv). Shut
    // those sockets down so the reads fail and the workers return; otherwise
    // join_all() below hangs forever (issue #3123). Setting the stopped flag
    // under the same lock closes the race with a connection accepted just now:
    // its RegisterRPCConnection() will observe the flag and decline to park.
    {
        std::lock_guard<std::mutex> lock(g_rpc_connections_mutex);
        g_rpc_connections_stopped = true;
        for (AcceptedConnection* conn : g_rpc_connections) {
            conn->interrupt();
        }
    }

    rpc_io_service->stop();
    if (rpc_worker_group != nullptr) {
        rpc_worker_group->join_all();
    }

    delete rpc_worker_group;
    rpc_worker_group = nullptr;
    delete rpc_io_service;
    rpc_io_service = nullptr;
}

class JSONRequest
{
public:
    UniValue id;
    string strMethod;
    UniValue params;

    JSONRequest() { id = NullUniValue; }
    void parse(const UniValue& valRequest);
};

void JSONRequest::parse(const UniValue& valRequest)
{
    // Parse request
    if (!valRequest.isObject())
        throw JSONRPCError(RPC_INVALID_REQUEST, "Invalid Request object");
    const UniValue& request = valRequest.get_obj();

    // Parse id now so errors from here on will have the id
    id = find_value(request, "id");

    // Parse method
    UniValue valMethod = find_value(request, "method");
    if (valMethod.isNull())
        throw JSONRPCError(RPC_INVALID_REQUEST, "Missing method");
    if (!valMethod.isStr())
        throw JSONRPCError(RPC_INVALID_REQUEST, "Method must be a string");
    strMethod = valMethod.get_str();
    if (strMethod != "getwork" && strMethod != "getblocktemplate")
        LogPrint(BCLog::LogFlags::NOISY, "ThreadRPCServer method=%s", strMethod);

    // Parse params
    // No copy of the params here: they may hold a passphrase. The key is a named string only to
    // keep the compiler from taking the returned reference for one into a temporary.
    const std::string params_key = "params";
    const UniValue& valParams = find_value(request, params_key);
    if (valParams.isArray())
        params = valParams.get_array();
    else if (valParams.isNull())
        params = UniValue(UniValue::VARR);
    else
        throw JSONRPCError(RPC_INVALID_REQUEST, "Params must be an array");
}

namespace {
//! memory_cleanse the bytes of a string on every exit from the scope that owns it.
class StringCleanser
{
public:
    explicit StringCleanser(std::string& text) : m_text(text) {}
    ~StringCleanser()
    {
        if (!m_text.empty()) memory_cleanse(&m_text[0], m_text.size());
    }

    StringCleanser(const StringCleanser&) = delete;
    StringCleanser& operator=(const StringCleanser&) = delete;

private:
    std::string& m_text;
};
} // namespace

static UniValue JSONRPCExecOne(const UniValue& req)
{
    UniValue rpc_result(UniValue::VOBJ);

    JSONRequest jreq;

    // The method is known only after the parse, so the cleansers are built in place there. The
    // request's own copy of the params and the parsed copy are both overwritten on every exit.
    std::optional<PassphraseParamsCleanser> parsed_cleanser;
    std::optional<PassphraseParamsCleanser> request_cleanser;
    try
    {
        jreq.parse(req);

        parsed_cleanser.emplace(jreq.strMethod, jreq.params);
        request_cleanser.emplace(jreq.strMethod, find_value(req, "params"));

        ThrowIfRefusedInWarmup(jreq.strMethod);

        UniValue result = tableRPC.execute(jreq.strMethod, jreq.params);
        rpc_result = JSONRPCReplyObj(result, NullUniValue, jreq.id);
    }
    catch (UniValue& objError)
    {
        rpc_result = JSONRPCReplyObj(NullUniValue, objError, jreq.id);
    }
    catch (std::exception& e)
    {
        rpc_result = JSONRPCReplyObj(NullUniValue,
                                     JSONRPCError(RPC_PARSE_ERROR, e.what()), jreq.id);
    }

    return rpc_result;
}

static UniValue JSONRPCExecBatch(const UniValue& vReq)
{
    UniValue ret(UniValue::VARR);
    for (unsigned int reqIdx = 0; reqIdx < vReq.size(); reqIdx++)
        ret.push_back(JSONRPCExecOne(vReq[reqIdx]));

    return ret;
}

UniValue ExecuteBatchWithElevation(const UniValue& requests, const std::optional<SecureString>& header)
{
    // JSONRPCExecOne() answers a call that fails with an error entry rather
    // than throwing, so one failure neither stops the batch nor ends the
    // capability before the calls after it.
    return ExecuteWithElevation(header, [&] { return JSONRPCExecBatch(requests); });
}

void ServiceConnection(AcceptedConnection *conn)
{
    bool fRun = true;
    while (fRun && !ShutdownInProgress())
    {
        int nProto = 0;
        map<string, string> mapHeaders;
        string strRequest, strMethod, strURI;

        // The body can carry a wallet passphrase, so its bytes are overwritten on every exit from
        // this iteration.
        const StringCleanser request_cleanser(strRequest);

        // Read HTTP request line
        if (!ReadHTTPRequestLine(conn->stream(), nProto, strMethod, strURI))
            break;

        // Read HTTP message headers and body.
        //
        // The status matters. Discarding it made an over-long or malformed body
        // fail only incidentally: the body was never read, strRequest stayed
        // empty, and the JSON parse further down returned 500 -- so the bound
        // above worked by accident and reported the wrong thing. Answer with the
        // status the parser actually produced and close.
        const int http_status = ReadHTTPMessage(conn->stream(), mapHeaders, strRequest, nProto,
                                                MAX_RPC_BODY_SIZE);

        // The wallet passphrase a request may carry for itself is taken out of
        // the headers at once, whatever becomes of the request, so that it is
        // held only in secure memory and nothing that reads the headers sees
        // it. It is used only once the request has been authorised.
        const std::optional<SecureString> elevation = TakeElevationHeader(mapHeaders);

        if (http_status != HTTP_OK) {
            conn->stream() << HTTPReply(http_status, "", false) << std::flush;
            break;
        }

        if (strURI != "/") {
            conn->stream() << HTTPReply(HTTP_NOT_FOUND, "", false) << std::flush;
            break;
        }

        // Check authorization
        if (mapHeaders.count("authorization") == 0)
        {
            conn->stream() << HTTPReply(HTTP_UNAUTHORIZED, "", false) << std::flush;
            break;
        }
        if (!HTTPAuthorized(mapHeaders))
        {
            LogPrintf("ThreadRPCServer incorrect password attempt from %s\n", conn->peer_address_to_string());
            /* Deter brute-forcing short passwords.
               If this results in a DOS the user really
               shouldn't have their RPC port exposed.*/
            // GetArg, not GetArgs: the intent is the length of the configured
            // password, but GetArgs returns one element per occurrence of the
            // option, so .size() was the number of times -rpcpassword appeared.
            // That is 0 or 1 in every real configuration, so the test was always
            // true and the sleep always ran -- burning one of only nRPCThreads
            // workers on each failed attempt, which is the denial of service the
            // comment above is willing to accept only for short passwords.
            if (gArgs.GetArg("-rpcpassword", "").size() < 20)
                UninterruptibleSleep(std::chrono::milliseconds{250});

            conn->stream() << HTTPReply(HTTP_UNAUTHORIZED, "", false) << std::flush;
            break;
        }
        if (mapHeaders["connection"] == "close")
            fRun = false;

        JSONRequest jreq;
        try
        {
            // Parse request
            UniValue valRequest(UniValue::VSTR);
            if (!valRequest.read(strRequest))
                throw JSONRPCError(RPC_PARSE_ERROR, "Parse error");

            string strReply;

            // singleton request
            if (valRequest.isObject()) {
                jreq.parse(valRequest);

                // Both copies of the params are overwritten when the request is done.
                const PassphraseParamsCleanser parsed_cleanser(jreq.strMethod, jreq.params);
                const PassphraseParamsCleanser request_params_cleanser(jreq.strMethod,
                                                                       find_value(valRequest, "params"));

                ThrowIfRefusedInWarmup(jreq.strMethod);

                UniValue result = ExecuteWithElevation(elevation, [&] {
                    return tableRPC.execute(jreq.strMethod, jreq.params);
                });

                // Send reply
                strReply = JSONRPCReply(result, NullUniValue, jreq.id);

            // array of requests, authorised once for the whole batch
            } else if (valRequest.isArray()) {
                strReply = ExecuteBatchWithElevation(valRequest.get_array(), elevation).write() + "\n";
            } else
                throw JSONRPCError(RPC_PARSE_ERROR, "Top-level object parse error");

            conn->stream() << HTTPReply(HTTP_OK, strReply, fRun) << std::flush;
        }
        catch (UniValue& objError)
        {
            ErrorReply(conn->stream(), objError, jreq.id);
            break;
        }
        catch (std::exception& e)
        {
            ErrorReply(conn->stream(), JSONRPCError(RPC_PARSE_ERROR, e.what()), jreq.id);
            break;
        }
    }
}

const char* RpcAccessName(rpcaccess access)
{
    switch (access) {
    case access_read_only: return "read_only";
    case access_free: return "free";
    case access_elevate: return "elevate";
    case access_elevate_inband: return "elevate_inband";
    case access_elevate_unencrypted: return "elevate_unencrypted";
    case access_settings: return "settings";
    }

    return "";
}

const CRPCCommand& CRPCTable::admit(const std::string& strMethod, const UniValue& params) const
{
    // Find method
    const CRPCCommand *pcmd = tableRPC[strMethod];
    if (!pcmd)
        throw JSONRPCError(RPC_METHOD_NOT_FOUND, "Method not found");

    // arity here and throw the help text on mismatch. PR M3 dropped the
    // `bool fHelp` parameter entirely, so the dispatcher is now the sole
    // arity-enforcement site for converted commands. Commands marked
    // variadic via RPCHelpMan's MarkVariadic() opt out of the pre-check
    // (their helpman declaration captures the typical shape but the body
    // accepts an open-ended count); their body retains the arity gate
    // appropriate to the actual semantics. addpoll's helpman is itself
    // marked variadic so the `addpoll <type>` 1-arg wizard form reaches
    // its body's hint logic.
    if (pcmd->helpman != nullptr) {
        const RPCHelpMan& help = pcmd->helpman();
        if (!help.IsVariadic() && !help.IsValidNumArgs(params.size())) {
            throw runtime_error(RowHelp(*pcmd));
        }
    }

    // The HTTP server, the IPC console (its passphrase call by admit() alone) and
    // the plain GUI with -server=1 all arrive here, so this is the one place an
    // elevate-class RPC is refused when the wallet has no full unlock and the
    // request carries no passphrase. It follows the arity check and runs before
    // any method body. The refusal names both ways to proceed, where
    // EnsureWalletIsUnlocked()'s names only a standing unlock; the code is the
    // same, which the console reads to ask for the passphrase.
    if (pcmd->access == access_elevate) {
        if (!pwalletMain) throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED, "Error: no wallet is loaded.");
        if (pwalletMain->IsLocked() || !pwalletMain->CanUseKeys()) {
            throw JSONRPCError(RPC_WALLET_UNLOCK_NEEDED,
                               strMethod + " needs the wallet passphrase: unlock the wallet fully, "
                               "or send the passphrase with this request");
        }
    }

    return *pcmd;
}

UniValue CRPCTable::execute(const std::string& strMethod, const UniValue& params) const
{
    const CRPCCommand* pcmd = &admit(strMethod, params);

    // Let's add an optional display if BCLog::LogFlags::RPC is set to show how long it takes
    // the rpc commands to be performed in milliseconds. We will do this only on successful
    // calls not exceptions.
    try
    {
        UniValue result(UniValue::VSTR);

        if (LogInstance().WillLogCategory(BCLog::LogFlags::RPC))
        {
            int64_t nRPCtimebegin;
            int64_t nRPCtimetotal;
            nRPCtimebegin = GetTimeMillis();
            result = pcmd->actor(params);
            nRPCtimetotal = GetTimeMillis() - nRPCtimebegin;
            LogPrintf("RPCTime : Command %s -> Totaltime %" PRId64 "ms", strMethod, nRPCtimetotal);
        }
        else
            result = pcmd->actor(params);

        return result;
    }
    catch (std::exception& e)
    {
        throw JSONRPCError(RPC_MISC_ERROR, e.what());
    }
}


std::vector<std::string> CRPCTable::listCommands(bool include_deprecated) const
{
    std::vector<std::string> commandList;
    typedef std::map<std::string, const CRPCCommand*> commandMap;

    std::transform( mapCommands.begin(), mapCommands.end(),
                    std::back_inserter(commandList),
                    boost::bind(&commandMap::value_type::first,boost::placeholders::_1) );
    if (!include_deprecated) {
        // remove deprecated commands from autocomplete
        for(auto &command: DEPRECATED_RPCS) {
            commandList.erase(std::remove(commandList.begin(), commandList.end(), command), commandList.end());
        }
    }
    return commandList;
}

#ifdef TEST
int main(int argc, char *argv[])
{
#ifdef _MSC_VER
    // Turn off Microsoft heap dump noise
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, CreateFile("NUL", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, 0));
#endif
    setbuf(stdin, nullptr);
    setbuf(stdout, nullptr);
    setbuf(stderr, nullptr);

    try
    {
        if (argc >= 2 && string(argv[1]) == "-server")
        {
            LogPrintf("server ready");
            ThreadRPCServer(nullptr);
        }
        else
        {
            return CommandLineRPC(argc, argv);
        }
    }
    catch (std::exception& e) {
        PrintException(&e, "main()");
    } catch (...) {
        PrintException(nullptr, "main()");
    }
    return 0;
}
#endif

const CRPCTable tableRPC;
