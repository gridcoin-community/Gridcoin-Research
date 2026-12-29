// Copyright (c) 2012-2016 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://www.opensource.org/licenses/mit-license.php.
#include "addrman.h"
#include "addrman_impl.h"
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <boost/test/unit_test.hpp>

#ifndef WIN32
#include <sys/socket.h>
#include <sys/stat.h>
#endif
#include "gridcoin/scraper/scraper_net.h"
#include "hash.h"
#include "serialize.h"
#include "streams.h"
#include "net.h"
#include "net_processing.h"
#include "netbase.h"
#include "node/orphan_blocks.h"
#include "node/psgt_pool.h"
#include "node/shutdown.h"
#include "addrdb.h"
#include "banman.h"
#include "chain.h"
#include "chainparams.h"
#include "clientversion.h"
#include "gridcoin/contract/contract.h"
#include "gridcoin/scraper/fwd.h"
#include "gridcoin/scraper/scraper_registry.h"
#include "key.h"
#include "key_io.h"
#include "primitives/block.h"
#include "primitives/transaction.h"
#include "protocol.h"
#include "test/sock_test_helpers.h"
#include "test/state_guard.h"
#include "txmempool.h"
#include "util.h"
#include "util/sock.h"
#include "util/system.h"
#include "util/time.h"
#include "validation.h"
#include "version.h"

using namespace std;

// Defined in validation.cpp; the VERSION handler feeds it the peer's height.
extern CMedianFilter<int> cPeerBlockCounts GUARDED_BY(cs_main);

// Defined in scraper.cpp; the complete manifests in the manifest map by scraper.
extern mmCSManifestsBinnedByScraper BinCScraperManifestsByScraper()
    EXCLUSIVE_LOCKS_REQUIRED(CScraperManifest::cs_mapManifest);

BOOST_AUTO_TEST_SUITE(net_tests)

// Serialize a (deterministic) AddrMan into a peers.dat-style stream, prefixed
// with the network message-start bytes (issue #2558 PR 6b: the test no longer
// subclasses AddrMan; it uses the public interface + a deterministic AddrMan).
static CDataStream AddrmanToStream(const AddrMan& addrman)
{
    CDataStream ssPeersIn(SER_DISK, CLIENT_VERSION);
    ssPeersIn << Params().MessageStart();
    ssPeersIn << addrman;
    std::string str = ssPeersIn.str();
    vector<unsigned char> vchData(str.begin(), str.end());
    return CDataStream(vchData, SER_DISK, CLIENT_VERSION);
}

// Build a deliberately corrupt peers.dat-style stream: it claims addrman has
// 10 "new" and 10 "tried" entries but contains only one addr. Byte-identical to
// the pre-pimpl AddrManCorrupted serialization mock (null key included).
static CDataStream MakeCorruptAddrmanStream()
{
    CDataStream ssPeersIn(SER_DISK, CLIENT_VERSION);
    ssPeersIn << Params().MessageStart();

    unsigned char nVersion = 1;
    ssPeersIn << nVersion;
    ssPeersIn << ((unsigned char)32);
    uint256 nKey; // null key (the old mock was MakeDeterministic'd to a null key)
    ssPeersIn << nKey;
    ssPeersIn << 10; // nNew
    ssPeersIn << 10; // nTried

    int nUBuckets = ADDRMAN_NEW_BUCKET_COUNT ^ (1 << 30);
    ssPeersIn << nUBuckets;

    CService serv;
    Lookup("252.1.1.1", serv, 7777, false);
    CAddress addr = CAddress(serv, NODE_NONE);
    CNetAddr resolved;
    LookupHost("252.2.2.2", resolved, false);
    AddrInfo info = AddrInfo(addr, resolved);
    ssPeersIn << info;

    std::string str = ssPeersIn.str();
    vector<unsigned char> vchData(str.begin(), str.end());
    return CDataStream(vchData, SER_DISK, CLIENT_VERSION);
}

BOOST_AUTO_TEST_CASE(caddrdb_read)
{
    AddrMan addrmanUncorrupted{/*deterministic=*/true};

    CService addr1, addr2, addr3;
    Lookup("250.7.1.1", addr1, 8333, false);
    Lookup("250.7.2.2", addr2, 9999, false);
    Lookup("250.7.3.3", addr3, 9999, false);

    // Add three addresses to new table.
    CService source;
    Lookup("252.5.1.1", source, 8333, false);
    addrmanUncorrupted.Add(CAddress(addr1, NODE_NONE), source);
    addrmanUncorrupted.Add(CAddress(addr2, NODE_NONE), source);
    addrmanUncorrupted.Add(CAddress(addr3, NODE_NONE), source);

    // Test that the de-serialization does not throw an exception.
    CDataStream ssPeers1 = AddrmanToStream(addrmanUncorrupted);
    bool exceptionThrown = false;
    AddrMan addrman1;

    BOOST_CHECK(addrman1.size() == 0);
    try {
        unsigned char pchMsgTmp[4];
        ssPeers1 >> pchMsgTmp;
        ssPeers1 >> addrman1;
    } catch (const std::exception& e) {
        exceptionThrown = true;
    }

    BOOST_CHECK(addrman1.size() == 3);
    BOOST_CHECK(exceptionThrown == false);

    // Test that CAddrDB::Read creates an addrman with the correct number of addrs.
    CDataStream ssPeers2 = AddrmanToStream(addrmanUncorrupted);

    AddrMan addrman2;
    CAddrDB adb;
    BOOST_CHECK(addrman2.size() == 0);
    adb.Read(addrman2, ssPeers2);
    BOOST_CHECK(addrman2.size() == 3);
}


#ifndef WIN32
// A ban list and a peers file that are rewritten keep the mode they had, and are created
// owner-only when they are not there. Production change that would fail this: SerializeFileDB
// opening its temporary file with the default mode and renaming it over the old file without
// carrying the old mode.
BOOST_AUTO_TEST_CASE(addrdb_rewrite_keeps_the_mode_of_the_file)
{
    const auto mode_of = [](const fs::path& path) {
        struct stat st;
        BOOST_REQUIRE_EQUAL(::stat(path.string().c_str(), &st), 0);
        return static_cast<unsigned>(st.st_mode & 07777);
    };

    const fs::path ban_path = GetDataDir() / "keep_banlist.dat";
    CBanDB ban_db(ban_path);
    banmap_t bans;
    fs::remove(ban_path);
    BOOST_REQUIRE(ban_db.Write(bans));
    BOOST_CHECK_EQUAL(mode_of(ban_path), 0600U);
    BOOST_REQUIRE_EQUAL(::chmod(ban_path.string().c_str(), 0640), 0);
    BOOST_REQUIRE(ban_db.Write(bans));
    BOOST_CHECK_EQUAL(mode_of(ban_path), 0640U);
    fs::remove(ban_path);

    CAddrDB addr_db;
    AddrMan addrman;
    const fs::path peers_path = GetDataDir() / "peers.dat";
    fs::remove(peers_path);
    BOOST_REQUIRE(addr_db.Write(addrman));
    BOOST_CHECK_EQUAL(mode_of(peers_path), 0600U);
    BOOST_REQUIRE_EQUAL(::chmod(peers_path.string().c_str(), 0640), 0);
    BOOST_REQUIRE(addr_db.Write(addrman));
    BOOST_CHECK_EQUAL(mode_of(peers_path), 0640U);
    fs::remove(peers_path);
}
#endif

BOOST_AUTO_TEST_CASE(caddrdb_read_corrupted)
{
    // Test that the de-serialization of corrupted addrman throws an exception.
    CDataStream ssPeers1 = MakeCorruptAddrmanStream();
    bool exceptionThrown = false;
    AddrMan addrman1;
    BOOST_CHECK(addrman1.size() == 0);
    try {
        unsigned char pchMsgTmp[4];
        ssPeers1 >> pchMsgTmp;
        ssPeers1 >> addrman1;
    } catch (const std::exception& e) {
        exceptionThrown = true;
    }
    // Even through de-serialization failed addrman is not left in a clean state.
    BOOST_CHECK(addrman1.size() == 1);
    BOOST_CHECK(exceptionThrown);

    // Test that CAddrDB::Read leaves addrman in a clean state if de-serialization fails.
    CDataStream ssPeers2 = MakeCorruptAddrmanStream();

    AddrMan addrman2;
    CAddrDB adb;
    BOOST_CHECK(addrman2.size() == 0);
    adb.Read(addrman2, ssPeers2);
    BOOST_CHECK(addrman2.size() == 0);
}

// The PeerManager tip-relay handler (issue #3125 C8) must no-op safely on a
// quiescent node: a null tip (defensive guard) and a non-best tip -- the
// best-chain gate that suppresses relay when SetBestChain's trust-regression
// path reorganizes back to the previous tip yet still emits UpdatedBlockTip
// with the losing block. The fixture's g_connman has zero nodes, so a passing
// gate would also no-op; what this exercises is the gate/guard path itself
// under the handler's cs_main lock annotation.
BOOST_AUTO_TEST_CASE(peerman_updatedblocktip_relay_gates)
{
    BOOST_REQUIRE(g_peerman);

    LOCK(cs_main);

    g_peerman->UpdatedBlockTip(nullptr, nullptr, false);

    const uint256 not_best_hash = uint256S("0xdeadbeef");
    CBlockIndex index;
    index.phashBlock = &not_best_hash;
    BOOST_REQUIRE(index.GetBlockHash() != hashBestChain);

    g_peerman->UpdatedBlockTip(&index, nullptr, false);
}

//! DeferredRelay exists so an announcement can be decided while cs_wallet is
//! held and made after it unlocks (#3391). The lock ordering itself is not
//! reachable from a unit test; the bookkeeping that makes it safe is.
//!
//! Flushing must empty the queue rather than merely walk it, because the
//! destructor flushes as well: a caller that flushes explicitly -- as
//! ResendWalletTransactions does, to announce before its erase pass retakes
//! cs_wallet -- would otherwise announce everything a second time on scope exit.
BOOST_AUTO_TEST_CASE(deferred_relay_empties_on_flush_and_is_idempotent)
{
    CMutableTransaction mtx;
    mtx.vin.resize(1);
    mtx.vin[0].prevout = COutPoint(uint256S("0x01"), 0);
    mtx.vout.resize(1);
    mtx.vout[0].nValue = 1 * COIN;
    const CTransaction tx(mtx);

    DeferredRelay relay;
    BOOST_CHECK(relay.empty());

    relay.AddTransaction(tx, tx.GetHash());
    BOOST_CHECK(!relay.empty());

    relay.Flush();
    BOOST_CHECK(relay.empty());

    // Flush() announces, which caches the serialized transaction in the
    // process-global mapRelay. This suite has no state guard, so drop it again
    // rather than leave it available to a later getdata case.
    RemoveFromRelayMemory(tx.GetHash());

    // The second flush stands in for the destructor running after the explicit
    // one above.
    relay.Flush();
    BOOST_CHECK(relay.empty());

    relay.AddPSGT(uint256S("0x02"));
    BOOST_CHECK(!relay.empty());

    relay.Flush();
    BOOST_CHECK(relay.empty());
}

// A VERSION message as a peer sends it, header and checksum included, built as
// CNode::EndMessage() builds one, in the stream version a new connection
// starts with. The peer passes the handshake's other checks: a client (not
// NODE_NETWORK, so it is not asked for blocks) at height 1 (so -autoban lets
// it through), with a non-routable address and the nonce 1, which skips the
// check for a connection to ourselves.
static SerializeData VersionMessage(int64_t peer_time)
{
    CDataStream ss(SER_NETWORK, INIT_PROTO_VERSION);
    ss << CMessageHeader(NetMsgType::ARIES, 0);
    ss << PROTOCOL_VERSION << (uint64_t)NODE_NONE << peer_time << CAddress() << CAddress() << (uint64_t)1
       << std::string("/net_tests/") << 1;

    const unsigned int size = ss.size() - CMessageHeader::HEADER_SIZE;
    memcpy(&ss[CMessageHeader::MESSAGE_SIZE_OFFSET], &size, sizeof(size));
    const uint256 hash = Hash(Span{ss}.subspan(CMessageHeader::HEADER_SIZE));
    memcpy(&ss[CMessageHeader::CHECKSUM_OFFSET], &hash, 4);

    return SerializeData(ss.begin(), ss.end());
}

// A peer's time is compared with ours when its VERSION was received, not when
// the message handler gets to it: while a node catches up, a VERSION can wait
// behind a block backlog, and the wait must not count as a difference between
// the clocks. The peer's clock is 30 s ahead. The message is received, the
// clock moves on by the wait, and then the message is processed. The 600 s
// wait is longer than the 8-minute window; the peer is accepted because the
// check uses the receive time.
BOOST_AUTO_TEST_CASE(version_time_checks_use_the_receive_time)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    const int64_t received = 1700000000;

    for (const int64_t wait : {0, 300, 600}) {
        SetMockTime(received);
        // The peer is not a local of this function. ThreadSanitizer knows a mutex
        // by its address and is not told when a local one goes out of scope, so a
        // local peer's locks can be taken for those of an object that an earlier
        // case had at the same place on the stack.
        const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                                  CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                                  "", true);
        CNode& node = *peer;
        // The handler answers with our own VERSION and a VERACK. With the
        // socket closed, SocketSendData() drops them rather than pass
        // INVALID_SOCKET to send(). Closing marks the node for disconnection,
        // and ProcessMessages() skips a node so marked, so clear the mark.
        node.CloseSocketDisconnect();
        node.fDisconnect = false;
        const SerializeData message = VersionMessage(received + 30);

        LOCK(node.cs_vRecvMsg);
        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));

        SetMockTime(received + wait);
        g_peerman->ProcessMessages(&node);

        // The handler sets nVersion only once the time check has passed.
        BOOST_CHECK_MESSAGE(node.nVersion == PROTOCOL_VERSION, "wait " << wait << ": negotiated version " << node.nVersion.load());
        BOOST_CHECK_MESSAGE(node.nTimeOffset == 30, "wait " << wait << ": time offset " << node.nTimeOffset.load());
    }

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A message as a peer sends it, header and checksum included.
static SerializeData WireMessage(const char* command, const CDataStream& payload)
{
    CDataStream ss(SER_NETWORK, INIT_PROTO_VERSION);
    ss << CMessageHeader(command, 0);
    ss.write(Span{payload});

    const unsigned int size = ss.size() - CMessageHeader::HEADER_SIZE;
    memcpy(&ss[CMessageHeader::MESSAGE_SIZE_OFFSET], &size, sizeof(size));
    const uint256 hash = Hash(Span{ss}.subspan(CMessageHeader::HEADER_SIZE));
    memcpy(&ss[CMessageHeader::CHECKSUM_OFFSET], &hash, 4);

    return SerializeData(ss.begin(), ss.end());
}

// Takes the messages queued for a peer off its send queue, as the socket does,
// and gives the command and the payload of each in the order they were queued.
static std::vector<std::pair<std::string, SerializeData>> TakeSent(CNode& node)
{
    std::vector<std::pair<std::string, SerializeData>> sent;

    LOCK(node.cs_vSend);

    for (const SerializeData& message : node.vSendMsg) {
        BOOST_REQUIRE(message.size() >= CMessageHeader::HEADER_SIZE);

        const char* const command = CharCast(UCharCast(message.data())) + CMessageHeader::MESSAGE_START_SIZE;

        sent.emplace_back(std::string(command, strnlen(command, CMessageHeader::COMMAND_SIZE)),
                          SerializeData(message.begin() + CMessageHeader::HEADER_SIZE, message.end()));
    }

    node.vSendMsg.clear();
    node.nSendSize = 0;
    node.nSendOffset = 0;

    return sent;
}

// The entries of a getdata are served while the peer's send queue is under
// -maxsendbuffer. The rest stay on the peer and are served, in the order asked,
// as the queue is taken, and a message that came after the getdata is not
// handled until they are gone. The peer here has no socket, so what the
// handler queues for it stays in its send queue until the test takes it.
BOOST_AUTO_TEST_CASE(getdata_entries_wait_for_room_in_the_send_queue_in_the_order_asked)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);
    // In units of 1000 bytes.
    gArgs.ForceSetArg("-maxsendbuffer", "1");

    // The peer is not a local of this function. ThreadSanitizer knows a mutex
    // by its address and is not told when a local one goes out of scope, so a
    // local peer's locks can be taken for those of an object that an earlier
    // case had at the same place on the stack.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    LOCK(node.cs_vRecvMsg);

    const SerializeData version = VersionMessage(1700000000);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
    g_peerman->ProcessMessages(&node);
    BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    TakeSent(node);

    // Transactions in relay memory, which a getdata is served from. Together
    // they are several times the send queue's limit.
    const size_t entries = 100;
    std::vector<CInv> request;
    std::vector<SerializeData> transactions;

    for (size_t i = 0; i < entries; ++i) {
        CMutableTransaction mtx;
        mtx.nLockTime = i + 1;
        const CTransaction tx(mtx);

        CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
        ss << tx;
        RelayTransaction(tx, tx.GetHash(), ss);

        request.emplace_back(MSG_TX, tx.GetHash());
        transactions.emplace_back(ss.begin(), ss.end());
    }

    const uint64_t nonce = 7;
    CDataStream getdata_payload(SER_NETWORK, INIT_PROTO_VERSION);
    getdata_payload << request;
    CDataStream ping_payload(SER_NETWORK, INIT_PROTO_VERSION);
    ping_payload << nonce;

    for (const SerializeData& message : {WireMessage(NetMsgType::GETDATA, getdata_payload),
                                         WireMessage(NetMsgType::PING, ping_payload)}) {
        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));
    }

    // The first pass serves entries up to the limit. The rest are held, and
    // the ping waits behind them.
    g_peerman->ProcessMessages(&node);

    std::vector<std::pair<std::string, SerializeData>> sent = TakeSent(node);

    BOOST_CHECK(!sent.empty());
    BOOST_CHECK(sent.size() < entries);
    BOOST_CHECK_EQUAL(node.vRecvGetData.size(), entries - sent.size());
    BOOST_CHECK_EQUAL(node.vRecvMsg.size(), 1U);

    // A pass that serves nothing although the send queue has room: the entries
    // are still held, so the ping is still not handled.
    const size_t held = node.vRecvGetData.size();

    SetShutdownInProgress(true);
    g_peerman->ProcessMessages(&node);
    SetShutdownInProgress(false);

    BOOST_CHECK(TakeSent(node).empty());
    BOOST_CHECK_EQUAL(node.vRecvGetData.size(), held);
    BOOST_CHECK_EQUAL(node.vRecvMsg.size(), 1U);

    // Each later pass serves more as the queue is taken, and then the ping.
    for (size_t pass = 0; pass < entries && (!node.vRecvGetData.empty() || !node.vRecvMsg.empty()); ++pass) {
        g_peerman->ProcessMessages(&node);

        for (auto& message : TakeSent(node)) {
            sent.push_back(std::move(message));
        }
    }

    BOOST_CHECK(node.vRecvGetData.empty());
    BOOST_CHECK(node.vRecvMsg.empty());
    BOOST_REQUIRE_EQUAL(sent.size(), entries + 1);

    for (size_t i = 0; i < entries; ++i) {
        BOOST_CHECK_MESSAGE(sent[i].first == NetMsgType::TX && sent[i].second == transactions[i],
                            "reply " << i << " is not the transaction asked for in that place");
    }

    BOOST_CHECK_EQUAL(sent.back().first, NetMsgType::PONG);
    BOOST_CHECK(sent.back().second == SerializeData(ping_payload.begin(), ping_payload.end()));

    for (const CInv& inv : request) {
        RemoveFromRelayMemory(inv.hash);
    }

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// The receive version of a peer applies to the messages that wait in its queue.
// Setting the version the peer has already leaves the queue alone.
BOOST_AUTO_TEST_CASE(the_receive_version_goes_to_the_queue_only_when_it_changes)
{
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;

    LOCK(node.cs_vRecvMsg);

    node.vRecvMsg.emplace_back(SER_NETWORK, INIT_PROTO_VERSION);
    node.vRecvMsg.emplace_back(SER_NETWORK, INIT_PROTO_VERSION);
    node.SetRecvVersion(PROTOCOL_VERSION);

    for (const CNetMessage& message : node.vRecvMsg) {
        BOOST_CHECK_EQUAL(message.vRecv.GetVersion(), PROTOCOL_VERSION);
    }

    node.vRecvMsg.back().SetVersion(INIT_PROTO_VERSION);
    node.SetRecvVersion(PROTOCOL_VERSION);

    BOOST_CHECK_EQUAL(node.vRecvMsg.front().vRecv.GetVersion(), PROTOCOL_VERSION);
    BOOST_CHECK_EQUAL(node.vRecvMsg.back().vRecv.GetVersion(), INIT_PROTO_VERSION);
}

// A transaction from a peer is dropped before validation while the memory pool
// holds it, and validated when the pool does not.
BOOST_AUTO_TEST_CASE(a_transaction_the_pool_holds_is_dropped_before_it_is_validated)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard(grc_test::StateGuard::MEMPOOL);
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);
    g_banman->ClearBanned();

    // An address that is not local, so that the peer can be scored.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("160.176.192.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    LOCK(node.cs_vRecvMsg);

    const SerializeData version = VersionMessage(1700000000);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
    g_peerman->ProcessMessages(&node);
    BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    TakeSent(node);

    // Version 1 is not a version a loose transaction may have.
    CMutableTransaction mtx;
    mtx.nVersion = 1;
    mtx.nTime = 1700000000;
    mtx.vin.emplace_back(COutPoint(uint256S("0x01"), 0));
    mtx.vout.emplace_back(COIN, CScript() << OP_1);
    const CTransaction tx(mtx);

    CDataStream payload(SER_NETWORK, INIT_PROTO_VERSION);
    payload << tx;
    const SerializeData message = WireMessage(NetMsgType::TX, payload);

    const auto score_added = [&node, &message]() EXCLUSIVE_LOCKS_REQUIRED(node.cs_vRecvMsg) {
        const int before = node.GetMisbehavior();

        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));
        g_peerman->ProcessMessages(&node);

        return node.GetMisbehavior() - before;
    };

    mempool.addUnchecked(tx.GetHash(),
                         CTxMemPoolEntry(tx, COIN, tx.nTime, 0, ::GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION)));

    BOOST_CHECK_EQUAL(score_added(), 0);
    BOOST_REQUIRE(node.vRecvMsg.empty());
    BOOST_CHECK(mempool.exists(tx.GetHash()));

    mempool.remove(tx);

    BOOST_CHECK_EQUAL(score_added(), 100);

    g_banman->ClearBanned();
    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// An inv that names orphan blocks asks the peer for the blocks before them
// while the peer's send queue is under -maxsendbuffer.
BOOST_AUTO_TEST_CASE(roots_of_orphan_blocks_are_asked_for_while_the_send_queue_has_room)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);

    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    LOCK(node.cs_vRecvMsg);

    const SerializeData version = VersionMessage(1700000000);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
    g_peerman->ProcessMessages(&node);
    BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    TakeSent(node);

    // Two orphan blocks with no parent in common.
    std::vector<uint256> orphans;

    for (const uint64_t parent : {101, 102}) {
        CBlock block;
        block.nVersion = 14;
        block.hashPrevBlock = uint256(parent);
        block.nTime = 1700000000;
        block.nBits = 0x1d00ffff;

        LOCK(cs_main);
        BOOST_REQUIRE(g_orphan_blocks.Add(block.GetHash(true), block, 1700000000));
        orphans.push_back(block.GetHash(true));
    }

    const auto send_inv = [&node, &orphans](const size_t entries) EXCLUSIVE_LOCKS_REQUIRED(node.cs_vRecvMsg) {
        std::vector<CInv> inventory;

        for (size_t i = 0; i < entries; ++i) {
            inventory.emplace_back(MSG_BLOCK, orphans[i % orphans.size()]);
        }

        CDataStream payload(SER_NETWORK, INIT_PROTO_VERSION);
        payload << inventory;
        const SerializeData message = WireMessage(NetMsgType::INV, payload);

        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));
        g_peerman->ProcessMessages(&node);
        BOOST_REQUIRE(node.vRecvMsg.empty());

        return TakeSent(node);
    };

    // With room in the queue each root is asked for.
    std::vector<std::pair<std::string, SerializeData>> sent = send_inv(2);

    BOOST_REQUIRE_EQUAL(sent.size(), 2U);
    BOOST_CHECK_EQUAL(sent[0].first, NetMsgType::GETBLOCKS);
    BOOST_CHECK_EQUAL(sent[1].first, NetMsgType::GETBLOCKS);

    // In units of 1000 bytes.
    gArgs.ForceSetArg("-maxsendbuffer", "1");

    sent = send_inv(20);
    BOOST_REQUIRE(!sent.empty());

    size_t bytes_before_the_last = 0;

    for (size_t i = 0; i + 1 < sent.size(); ++i) {
        bytes_before_the_last += CMessageHeader::HEADER_SIZE + sent[i].second.size();
    }

    BOOST_CHECK_LT(bytes_before_the_last, size_t{SendBufferSize()});

    WITH_LOCK(cs_main, g_orphan_blocks.Clear());
    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A getdata is answered with at most PSGTPool::MAX_ENTRIES PSGTs. The count is
// kept on the peer with the entries held, so it runs on through the passes that
// serve one getdata, and it starts from zero for the next getdata.
BOOST_AUTO_TEST_CASE(psgt_entries_of_a_getdata_are_counted_across_passes_and_from_zero_for_the_next)
{
    BOOST_REQUIRE(g_peerman);
    BOOST_REQUIRE_EQUAL(g_psgt_pool.Size(), 0U);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);
    // A node that is out of sync serves no PSGT.
    g_previous_block_time.store(GetAdjustedTime());
    // In units of 1000 bytes.
    gArgs.ForceSetArg("-maxsendbuffer", "1");

    // The peer is not a local of this function. ThreadSanitizer knows a mutex
    // by its address and is not told when a local one goes out of scope, so a
    // local peer's locks can be taken for those of an object that an earlier
    // case had at the same place on the stack.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    LOCK(node.cs_vRecvMsg);

    const SerializeData version = VersionMessage(1700000000);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
    g_peerman->ProcessMessages(&node);
    BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    TakeSent(node);

    // One pooled revision. Its bytes are not a PSGT: a getdata is served from
    // the bytes the pool stores, and they are not decoded on the way out. A few
    // replies of this size are over the send queue's limit.
    PSGTPoolEntry entry;
    entry.serialized.assign(400, 0x5a);
    entry.revision_hash = Hash(entry.serialized);
    entry.image = CScriptID(uint160(std::vector<unsigned char>(20, 0x21)));
    entry.tx_hash = uint256(std::vector<unsigned char>(32, 0x43));
    entry.time_received = GetAdjustedTime();
    entry.valid_keys_per_input.push_back({CKeyID(uint160(std::vector<unsigned char>(20, 0x65)))});
    entry.valid_sigs = 1;
    entry.sigs_required = 2;
    entry.sigs_total = 3;

    const CInv revision(MSG_PSGT, entry.revision_hash);

    CDataStream reply_payload(SER_NETWORK, PROTOCOL_VERSION);
    reply_payload << entry.serialized;
    const SerializeData reply(reply_payload.begin(), reply_payload.end());

    std::string reject_reason;
    BOOST_REQUIRE_MESSAGE(g_psgt_pool.Add(std::move(entry), reject_reason) == PSGTPoolAddResult::ACCEPTED_NEW,
                          reject_reason);

    const auto receive_getdata = [&node](const std::vector<CInv>& request) EXCLUSIVE_LOCKS_REQUIRED(node.cs_vRecvMsg) {
        CDataStream payload(SER_NETWORK, INIT_PROTO_VERSION);
        payload << request;

        const SerializeData message = WireMessage(NetMsgType::GETDATA, payload);
        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));
    };

    const auto check_replies = [&reply](const std::vector<std::pair<std::string, SerializeData>>& sent) {
        for (size_t i = 0; i < sent.size(); ++i) {
            BOOST_CHECK_MESSAGE(sent[i].first == NetMsgType::PSGT && sent[i].second == reply,
                                "reply " << i << " is not the pooled revision");
        }
    };

    // More entries for the one revision than a getdata is answered with.
    const size_t limit = PSGTPool::MAX_ENTRIES;
    const size_t asked = limit + 50;

    receive_getdata(std::vector<CInv>(asked, revision));

    // The first pass serves entries up to the send queue's limit and holds
    // the rest. The count of those served is on the peer.
    g_peerman->ProcessMessages(&node);

    std::vector<std::pair<std::string, SerializeData>> sent = TakeSent(node);

    BOOST_CHECK(!sent.empty());
    BOOST_CHECK(sent.size() < limit);
    BOOST_CHECK_EQUAL(node.vRecvGetData.size(), asked - sent.size());
    BOOST_CHECK_EQUAL(node.nGetDataPsgtServed, sent.size());

    // The later passes go on from that count: the getdata is answered with
    // the limit and no more, however many passes it takes.
    for (size_t pass = 0; pass < asked && !node.vRecvGetData.empty(); ++pass) {
        g_peerman->ProcessMessages(&node);

        for (auto& message : TakeSent(node)) {
            sent.push_back(std::move(message));
        }
    }

    BOOST_CHECK(node.vRecvGetData.empty());
    BOOST_CHECK(node.vRecvMsg.empty());
    BOOST_CHECK_EQUAL(sent.size(), limit);
    check_replies(sent);

    // The next getdata is counted from zero.
    receive_getdata(std::vector<CInv>(2, revision));
    g_peerman->ProcessMessages(&node);

    sent = TakeSent(node);

    BOOST_CHECK(node.vRecvGetData.empty());
    BOOST_CHECK_EQUAL(sent.size(), 2U);
    check_replies(sent);

    g_psgt_pool.Clear();
    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A request queued for a scraper part is sent only while the part is needed: a
// manifest here references it and its data has not arrived. The requests here
// have no record in the map of request times. The request for the needed part
// is sent all the same, and the other two are taken off the queue unsent.
BOOST_AUTO_TEST_CASE(a_queued_request_for_a_part_is_sent_only_while_the_part_is_needed)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);

    // Allocated, not a local, for the reason given in the case above.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    {
        LOCK(node.cs_vRecvMsg);

        const SerializeData version = VersionMessage(1700000000);
        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
        g_peerman->ProcessMessages(&node);
        BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    }

    auto manifest = std::shared_ptr<CScraperManifest>(new CScraperManifest());

    // A part the manifest references whose data has not arrived.
    const uint256 missing = Hash(std::string("a part that has not arrived"));
    manifest->addPart(missing);

    // A part the manifest references whose data is here.
    CDataStream data(SER_NETWORK, PROTOCOL_VERSION);
    data << std::string("a part that is here");
    BOOST_REQUIRE_EQUAL(manifest->addPartData(std::move(data)), 1);

    const uint256 held = WITH_LOCK(CSplitBlob::cs_mapParts, return WITH_LOCK(manifest->cs_manifest,
                                                                             return manifest->vParts[1]->hash));

    // A part that nothing references.
    const uint256 unreferenced = Hash(std::string("a part nothing references"));

    BOOST_REQUIRE(CSplitBlob::PartNeeded(missing));
    BOOST_REQUIRE(!CSplitBlob::PartNeeded(held));
    BOOST_REQUIRE(!CSplitBlob::PartNeeded(unreferenced));

    // One request for each, due now.
    for (const uint256& hash : {held, unreferenced, missing}) {
        node.mapAskFor.insert(std::make_pair(int64_t{0}, CInv(MSG_PART, hash)));
    }

    {
        // The locks the message handler calls SendMessages with.
        LOCK2(cs_main, node.cs_vSend);

        TakeSent(node);
        g_peerman->SendMessages(&node, false);
    }

    BOOST_CHECK(node.mapAskFor.empty());

    std::vector<CInv> asked;

    for (const auto& message : TakeSent(node)) {
        if (message.first != NetMsgType::GETDATA) continue;

        std::vector<CInv> entries;
        CDataStream payload(SER_NETWORK, PROTOCOL_VERSION);
        payload.write(Span{message.second});
        payload >> entries;

        asked.insert(asked.end(), entries.begin(), entries.end());
    }

    BOOST_REQUIRE_EQUAL(asked.size(), 1U);
    BOOST_CHECK(asked.front().type == MSG_PART);
    BOOST_CHECK(asked.front().hash == missing);

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A key the scraper registry holds as an authorized scraper, until the object
// goes.
class AuthorizedScraper
{
public:
    AuthorizedScraper()
    {
        m_key.MakeNewKey(true);

        CMutableTransaction mtx;
        mtx.vContracts.push_back(GRC::MakeContract<GRC::ScraperEntryPayload>(
            uint32_t {3}, GRC::ContractAction::ADD, uint32_t {2}, m_key.GetPubKey().GetID(),
            GRC::ScraperEntryStatus::AUTHORIZED));
        m_tx = CTransaction(mtx);

        LOCK(cs_main);
        GRC::GetScraperRegistry().Add({m_tx.vContracts[0], m_tx, &m_index});
    }

    AuthorizedScraper(const AuthorizedScraper&) = delete;
    AuthorizedScraper& operator=(const AuthorizedScraper&) = delete;

    CKey& Key() { return m_key; }

private:
    grc_test::RegistryReset m_scrapers{GRC::ContractType::SCRAPER};
    CKey m_key;
    CTransaction m_tx;
    CBlockIndex m_index{};
};

// The layout of a manifest. The beacon list begins at part 0. Each project has
// the part it begins at and how many parts come after that one.
struct ManifestLayout
{
    //! How many parts of the beacon list come after part 0.
    unsigned int beacon_list_parts_after{0};
    std::vector<std::pair<int, unsigned int>> projects;
};

// A manifest published as a scraper publishes one: each part goes in as data
// while the publish is in progress, and addManifest() signs the manifest and
// puts it in the manifest map. The manifest is taken out of the map when the
// object goes. The constructor checks nothing, so that it always completes and
// the destructor always runs; a case checks Published() first. The manifest is
// named as a scraper names one, with the address of its key, unless the case
// gives another name. It is in the layout a scraper publishes, one part for the
// beacon list and then one for each project, unless the case gives another
// layout.
class PublishedManifest
{
public:
    PublishedManifest(
        CKey& key,
        const std::vector<std::string>& parts,
        const int64_t time,
        const std::optional<std::string>& name = std::nullopt,
        const std::optional<ManifestLayout>& layout = std::nullopt)
        : m_manifest(std::make_shared<CScraperManifest>())
    {
        bool parts_added = true;

        for (const std::string& text : parts) {
            CDataStream part(SER_NETWORK, 1);
            part << text;

            if (m_manifest->addPartData(std::move(part), true) < 0) parts_added = false;
        }

        {
            LOCK(m_manifest->cs_manifest);

            m_manifest->sCManifestName = name
                ? *name
                : EncodeDestination(CTxDestination(key.GetPubKey().GetID()));
            m_manifest->nTime = time;
            m_manifest->BeaconList = 0;
            m_manifest->BeaconList_c = layout ? layout->beacon_list_parts_after : 0;

            ManifestLayout as_published;

            for (unsigned int n = 1; n < parts.size(); ++n) {
                as_published.projects.emplace_back(n, 0);
            }

            const ManifestLayout& used = layout ? *layout : as_published;

            for (size_t n = 0; n < used.projects.size(); ++n) {
                CScraperManifest::dentry project;
                project.project = "project " + ToString(n + 1);
                project.part1 = used.projects[n].first;
                project.partc = used.projects[n].second;
                project.LastModified = time;
                project.current = true;
                m_manifest->projects.push_back(project);
            }
        }

        LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

        m_published = parts_added && CScraperManifest::addManifest(m_manifest, key);

        if (m_published) m_hash = WITH_LOCK(m_manifest->cs_manifest, return *m_manifest->phash);
    }

    ~PublishedManifest()
    {
        if (!m_published) return;

        LOCK(CScraperManifest::cs_mapManifest);
        CScraperManifest::DeleteManifest(m_hash, true);
    }

    PublishedManifest(const PublishedManifest&) = delete;
    PublishedManifest& operator=(const PublishedManifest&) = delete;

    bool Published() const { return m_published; }
    //! The hash the manifest map holds the manifest under.
    const uint256& Hash() const { return m_hash; }
    const std::shared_ptr<CScraperManifest>& Manifest() const { return m_manifest; }

    //! The message a peer is sent for the manifest.
    CDataStream Message() const
    {
        LOCK2(CScraperManifest::cs_mapManifest, CSplitBlob::cs_mapParts);

        return CScraperManifest::SerializeForSend(m_manifest);
    }

private:
    std::shared_ptr<CScraperManifest> m_manifest;
    bool m_published{false};
    uint256 m_hash;
};

// A scraper keeps the manifest it publishes under the hash of the message a
// peer is sent for it, which is the hash the peer keeps the manifest under. So
// the publisher has the manifest already when a peer sends the message back.
BOOST_AUTO_TEST_CASE(a_published_manifest_is_kept_under_the_hash_of_the_message_sent_for_it)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);

    // Allocated, not a local, for the reason given in the cases above.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    const size_t manifests_before = WITH_LOCK(CScraperManifest::cs_mapManifest,
                                              return CScraperManifest::mapManifest.size());

    {
        AuthorizedScraper scraper;
        const PublishedManifest published(scraper.Key(), {"a beacon list part", "a project part"}, GetAdjustedTime());

        BOOST_REQUIRE(published.Published());

        CDataStream message = published.Message();
        const uint256 message_hash = Hash(message);

        BOOST_CHECK(published.Hash() == message_hash);

        {
            LOCK(CScraperManifest::cs_mapManifest);

            BOOST_CHECK_EQUAL(CScraperManifest::mapManifest.size(), manifests_before + 1);

            const auto entry = CScraperManifest::mapManifest.find(message_hash);

            BOOST_REQUIRE(entry != CScraperManifest::mapManifest.end());
            BOOST_CHECK(entry->second == published.Manifest());
        }

        // A peer sends the manifest back. The node has it, and takes no second
        // copy of it.
        BOOST_CHECK(!CScraperManifest::RecvManifest(&node, message));

        BOOST_CHECK_EQUAL(WITH_LOCK(CScraperManifest::cs_mapManifest, return CScraperManifest::mapManifest.size()),
                          manifests_before + 1);
    }

    BOOST_CHECK_EQUAL(WITH_LOCK(CScraperManifest::cs_mapManifest, return CScraperManifest::mapManifest.size()),
                      manifests_before);

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A scraper's manifest mostly repeats the parts of its last one. The manifest
// is complete as published, and the node counts it once for its scraper along
// with the one before.
BOOST_AUTO_TEST_CASE(a_published_manifest_that_repeats_a_held_part_is_complete)
{
    grc_test::StateGuard guard;

    SetMockTime(1700000000);

    AuthorizedScraper scraper;
    const std::string scraper_id = EncodeDestination(CTxDestination(scraper.Key().GetPubKey().GetID()));

    const PublishedManifest first(scraper.Key(), {"a beacon list part", "a project part"},
                                  GetAdjustedTime() - 600);
    const PublishedManifest second(scraper.Key(), {"a beacon list part", "a later project part"},
                                   GetAdjustedTime());

    BOOST_REQUIRE(first.Published());
    BOOST_REQUIRE(second.Published());

    BOOST_CHECK(WITH_LOCK(first.Manifest()->cs_manifest, return first.Manifest()->isComplete()));
    BOOST_CHECK(WITH_LOCK(second.Manifest()->cs_manifest, return second.Manifest()->isComplete()));

    LOCK(CScraperManifest::cs_mapManifest);

    const mmCSManifestsBinnedByScraper binned = BinCScraperManifestsByScraper();
    const auto bin = binned.find(scraper_id);

    BOOST_REQUIRE(bin != binned.end());
    BOOST_REQUIRE_EQUAL(bin->second.size(), 2U);

    // Newest first.
    auto entry = bin->second.begin();
    BOOST_CHECK(entry->second.first == second.Hash());
    ++entry;
    BOOST_CHECK(entry->second.first == first.Hash());
}

// A node announces a manifest to a peer that connects, and sends it when asked,
// only when it holds every part of it: the peer asks the node it took a manifest
// from for the parts. The node here holds one manifest it published, with its
// parts, and one it received with no part of it here.
BOOST_AUTO_TEST_CASE(a_manifest_is_announced_and_sent_only_with_all_of_its_parts_here)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);

    AuthorizedScraper scraper;

    // The message for a manifest whose publisher's copy is gone, and its parts
    // with it.
    CDataStream message(SER_NETWORK, PROTOCOL_VERSION);
    {
        const PublishedManifest gone(scraper.Key(), {"a beacon list part not here", "a project part not here"},
                                     GetAdjustedTime() - 600);
        BOOST_REQUIRE(gone.Published());

        message = gone.Message();
    }

    const uint256 incomplete_hash = Hash(message);

    // Takes the received manifest out of the map when the case ends, however it
    // ends.
    struct Removal
    {
        const uint256 hash;

        ~Removal()
        {
            LOCK(CScraperManifest::cs_mapManifest);
            CScraperManifest::DeleteManifest(hash, true);
        }
    } removal{incomplete_hash};

    BOOST_REQUIRE(CScraperManifest::RecvManifest(nullptr, message));

    const PublishedManifest complete(scraper.Key(), {"a beacon list part", "a project part"}, GetAdjustedTime());
    BOOST_REQUIRE(complete.Published());
    BOOST_REQUIRE(complete.Hash() != incomplete_hash);

    {
        LOCK(CScraperManifest::cs_mapManifest);

        const auto incomplete = CScraperManifest::mapManifest.find(incomplete_hash);

        BOOST_REQUIRE(incomplete != CScraperManifest::mapManifest.end());
        BOOST_REQUIRE(!WITH_LOCK(incomplete->second->cs_manifest, return incomplete->second->isComplete()));
        BOOST_REQUIRE(WITH_LOCK(complete.Manifest()->cs_manifest, return complete.Manifest()->isComplete()));
    }

    // A node that is out of sync sends no manifest.
    g_previous_block_time.store(GetAdjustedTime());

    // Allocated, not a local, for the reason given in the cases above.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    LOCK(node.cs_vRecvMsg);

    // The peer connects, and is announced what the node holds.
    const SerializeData version = VersionMessage(1700000000);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
    g_peerman->ProcessMessages(&node);
    BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    TakeSent(node);

    {
        LOCK(node.cs_inventory);

        const auto announced = [&node](const uint256& hash) EXCLUSIVE_LOCKS_REQUIRED(node.cs_inventory) {
            return std::count_if(node.vInventoryToSend.begin(), node.vInventoryToSend.end(), [&hash](const CInv& inv) {
                return inv.type == MSG_SCRAPERINDEX && inv.hash == hash;
            });
        };

        BOOST_CHECK_EQUAL(announced(complete.Hash()), 1);
        BOOST_CHECK_EQUAL(announced(incomplete_hash), 0);
    }

    // The peer asks for both.
    CDataStream getdata_payload(SER_NETWORK, INIT_PROTO_VERSION);
    getdata_payload << std::vector<CInv>{CInv(MSG_SCRAPERINDEX, incomplete_hash),
                                         CInv(MSG_SCRAPERINDEX, complete.Hash())};

    const SerializeData getdata = WireMessage(NetMsgType::GETDATA, getdata_payload);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(getdata.data())), getdata.size()));
    g_peerman->ProcessMessages(&node);

    std::vector<uint256> sent;

    for (const auto& reply : TakeSent(node)) {
        if (reply.first == NetMsgType::SCRAPERINDEX) sent.push_back(Hash(reply.second));
    }

    // The message sent hashes to the hash the peer asked for.
    BOOST_REQUIRE_EQUAL(sent.size(), 1U);
    BOOST_CHECK(sent.front() == complete.Hash());

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A scraper names a manifest with the address of the key it signs the manifest
// with. A node takes a manifest that is named so and refuses one that is not,
// in sync and out of sync. It does not score the peer that sent it. The key of
// a manifest is tested before its name.
BOOST_AUTO_TEST_CASE(a_manifest_is_taken_only_when_named_with_the_address_of_its_key)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);

    // Allocated, not a local, for the reason given in the cases above. The
    // address is not one of the node's own, so a score for the peer is kept.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("192.0.2.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    BOOST_REQUIRE(!node.addr.IsLocal());

    AuthorizedScraper scraper;

    CKey another_key;
    another_key.MakeNewKey(true);

    // The messages for three manifests, named as the case describes. The
    // publisher's copy of each is gone, and its parts with it.
    const auto message_for = [](CKey& key, const std::string& text, const std::optional<std::string>& name) {
        const PublishedManifest gone(key, {"a beacon list part " + text, "a project part " + text},
                                     GetAdjustedTime(), name);
        BOOST_REQUIRE(gone.Published());

        return gone.Message();
    };

    const std::string address = EncodeDestination(CTxDestination(scraper.Key().GetPubKey().GetID()));
    const std::string another_address = EncodeDestination(CTxDestination(another_key.GetPubKey().GetID()));

    const CDataStream named_with_its_address = message_for(scraper.Key(), "named with its address", std::nullopt);
    const CDataStream named_with_another_address = message_for(
        scraper.Key(), "named with another address", another_address);
    const CDataStream named_with_its_address_and_a_space = message_for(
        scraper.Key(), "named with its address and a space", address + " ");
    const CDataStream named_with_no_address = message_for(scraper.Key(), "named with no address", "a scraper");

    // A manifest of a key that is not an authorized scraper's.
    const CDataStream of_another_key = message_for(another_key, "of another key", address);

    const uint256 taken_hash = Hash(named_with_its_address);

    // Takes the received manifest out of the map when the case ends, however it
    // ends.
    struct Removal
    {
        const uint256 hash;

        ~Removal()
        {
            LOCK(CScraperManifest::cs_mapManifest);
            CScraperManifest::DeleteManifest(hash, true);
        }
    } removal{taken_hash};

    const auto manifests_held = [] {
        return WITH_LOCK(CScraperManifest::cs_mapManifest, return CScraperManifest::mapManifest.size());
    };
    const auto parts_held = [] {
        return WITH_LOCK(CSplitBlob::cs_mapParts, return CSplitBlob::mapParts.size());
    };

    const size_t manifests_before = manifests_held();
    const size_t parts_before = parts_held();

    for (const bool in_sync : {false, true}) {
        // A node that is in sync also tests that the key is an authorized
        // scraper's, which this one is.
        g_previous_block_time.store(in_sync ? GetAdjustedTime() : 0);
        BOOST_REQUIRE_EQUAL(OutOfSyncByAge(), !in_sync);

        for (const CDataStream* const message : {&named_with_another_address,
                                                 &named_with_its_address_and_a_space,
                                                 &named_with_no_address}) {
            CDataStream received(*message);

            BOOST_CHECK(!CScraperManifest::RecvManifest(&node, received));
            BOOST_CHECK_EQUAL(manifests_held(), manifests_before);
            BOOST_CHECK_EQUAL(parts_held(), parts_before);
            BOOST_CHECK_EQUAL(node.GetMisbehavior(), 0);
        }
    }

    // The node is in sync here.
    CDataStream received(named_with_its_address);

    BOOST_CHECK(CScraperManifest::RecvManifest(nullptr, received));
    BOOST_CHECK_EQUAL(manifests_held(), manifests_before + 1);
    BOOST_CHECK_EQUAL(parts_held(), parts_before + 2);

    {
        LOCK(CScraperManifest::cs_mapManifest);

        BOOST_CHECK_EQUAL(CScraperManifest::mapManifest.count(taken_hash), 1U);
    }

    // IsManifestAuthorized() sets the score for a manifest of a key that is not
    // an authorized scraper's, whatever the manifest is named.
    {
        CDataStream stream(of_another_key);
        const auto manifest = std::make_shared<CScraperManifest>();
        const unsigned int not_set = 12345;
        unsigned int banscore = not_set;

        LOCK2(CScraperManifest::cs_mapManifest, manifest->cs_manifest);

        BOOST_CHECK(!manifest->UnserializeCheck(stream, banscore));
        BOOST_CHECK_NE(banscore, not_set);
    }

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A scraper publishes a manifest in one layout: the beacon list is part 0
// alone, each project is the next part alone, in the order of the projects,
// and there is no other part. A node refuses a manifest in another layout, in
// sync and out of sync, and does not score the peer that sent it. It takes a
// manifest in that layout. The number of projects of a manifest is tested
// before its layout.
BOOST_AUTO_TEST_CASE(a_manifest_is_taken_only_in_the_layout_a_scraper_publishes)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);

    SetMockTime(1700000000);

    // Allocated, not a local, for the reason given in the cases above. The
    // address is not one of the node's own, so a score for the peer is kept.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("192.0.2.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    BOOST_REQUIRE(!node.addr.IsLocal());

    AuthorizedScraper scraper;

    // The message for a manifest of so many parts in a layout. The publisher's
    // copy of each is gone, and its parts with it.
    const auto message_for = [&scraper](const std::string& text, const size_t part_count,
                                        const std::optional<ManifestLayout>& layout) {
        std::vector<std::string> parts;

        for (size_t n = 0; n < part_count; ++n) {
            parts.push_back("part " + ToString(n) + " of a manifest " + text);
        }

        const PublishedManifest gone(scraper.Key(), parts, GetAdjustedTime(), std::nullopt, layout);
        BOOST_REQUIRE(gone.Published());

        return gone.Message();
    };

    // Each manifest in another layout names every one of its parts and no part
    // it does not have.
    const CDataStream as_published = message_for("as a scraper publishes it", 3, std::nullopt);
    const CDataStream with_three_parts_and_one_project = message_for(
        "with three parts and one project", 3, ManifestLayout{0, {{1, 1}}});
    const CDataStream with_a_beacon_list_of_two_parts = message_for(
        "with a beacon list of two parts", 3, ManifestLayout{1, {{1, 0}, {2, 0}}});
    const CDataStream with_a_project_of_two_parts = message_for(
        "with a project of two parts", 3, ManifestLayout{0, {{1, 1}, {2, 0}}});
    const CDataStream with_the_projects_in_another_order = message_for(
        "with the projects in another order", 3, ManifestLayout{0, {{2, 0}, {1, 0}}});
    const CDataStream with_two_projects_for_one_part = message_for(
        "with two projects for one part", 2, ManifestLayout{0, {{1, 0}, {1, 0}}});

    const uint256 taken_hash = Hash(as_published);

    // Takes the received manifest out of the map when the case ends, however it
    // ends.
    struct Removal
    {
        const uint256 hash;

        ~Removal()
        {
            LOCK(CScraperManifest::cs_mapManifest);
            CScraperManifest::DeleteManifest(hash, true);
        }
    } removal{taken_hash};

    const auto manifests_held = [] {
        return WITH_LOCK(CScraperManifest::cs_mapManifest, return CScraperManifest::mapManifest.size());
    };
    const auto parts_held = [] {
        return WITH_LOCK(CSplitBlob::cs_mapParts, return CSplitBlob::mapParts.size());
    };

    const size_t manifests_before = manifests_held();
    const size_t parts_before = parts_held();

    for (const bool in_sync : {false, true}) {
        // A node that is in sync also tests that the key is an authorized
        // scraper's, which this one is.
        g_previous_block_time.store(in_sync ? GetAdjustedTime() : 0);
        BOOST_REQUIRE_EQUAL(OutOfSyncByAge(), !in_sync);

        for (const CDataStream* const message : {&with_three_parts_and_one_project,
                                                 &with_a_beacon_list_of_two_parts,
                                                 &with_a_project_of_two_parts,
                                                 &with_the_projects_in_another_order,
                                                 &with_two_projects_for_one_part}) {
            CDataStream received(*message);

            BOOST_CHECK(!CScraperManifest::RecvManifest(&node, received));
            BOOST_CHECK_EQUAL(manifests_held(), manifests_before);
            BOOST_CHECK_EQUAL(parts_held(), parts_before);
            BOOST_CHECK_EQUAL(node.GetMisbehavior(), 0);
        }
    }

    // The node is in sync here.
    CDataStream received(as_published);

    BOOST_CHECK(CScraperManifest::RecvManifest(nullptr, received));
    BOOST_CHECK_EQUAL(manifests_held(), manifests_before + 1);
    BOOST_CHECK_EQUAL(parts_held(), parts_before + 3);

    {
        LOCK(CScraperManifest::cs_mapManifest);

        BOOST_CHECK_EQUAL(CScraperManifest::mapManifest.count(taken_hash), 1U);
    }

    // The number of projects is tested before the layout. A node that is in
    // sync sets the score for a manifest of more projects than it takes,
    // whatever layout the manifest is in.
    {
        ManifestLayout layout;

        for (int n = 1; n <= 60; ++n) {
            layout.projects.emplace_back(n, 0);
        }

        std::swap(layout.projects[0], layout.projects[1]);

        CDataStream stream = message_for("with too many projects in another order", 61, layout);
        const auto manifest = std::make_shared<CScraperManifest>();
        unsigned int banscore = 12345;

        LOCK2(CScraperManifest::cs_mapManifest, manifest->cs_manifest);

        BOOST_CHECK(!manifest->UnserializeCheck(stream, banscore));
        BOOST_CHECK_EQUAL(banscore, gArgs.GetArg("-banscore", 100));
    }

    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// A manifest that a scraper publishes is taken with the best block one below
// the v15 height and with the best block at it, in sync and out of sync.
BOOST_AUTO_TEST_CASE(a_published_manifest_is_taken_with_the_best_block_below_the_v15_height_and_at_it)
{
    grc_test::StateGuard guard;

    SetMockTime(1700000000);

    const int v15_height = 100;
    grc_test::V15HeightGuard v15(v15_height);

    AuthorizedScraper scraper;

    // Takes a received manifest out of the map when it goes, whether or not
    // the manifest was taken.
    struct Removal
    {
        const uint256 hash;

        ~Removal()
        {
            LOCK(CScraperManifest::cs_mapManifest);
            CScraperManifest::DeleteManifest(hash, true);
        }
    };

    const auto manifests_held = [] {
        return WITH_LOCK(CScraperManifest::cs_mapManifest, return CScraperManifest::mapManifest.size());
    };

    const size_t manifests_before = manifests_held();

    for (const int best_height : {v15_height - 1, v15_height}) {
        for (const bool in_sync : {false, true}) {
            BOOST_TEST_CONTEXT("the best block is at height " << best_height << ", in sync " << in_sync) {
                // The sync state of a scraper is in force for the block after
                // the best block. A node that is in sync also tests that the key
                // is an authorized scraper's, which this one is.
                WITH_LOCK(cs_main, nBestHeight = best_height);
                g_scraper_sync_in_force.store(IsV15Enabled(best_height + 1));
                g_previous_block_time.store(in_sync ? GetAdjustedTime() : 0);
                BOOST_REQUIRE_EQUAL(ScraperOutOfSync(), !in_sync);

                // The publisher's copy of the manifest is gone, and its parts
                // with it.
                const CDataStream as_published = [&scraper, best_height, in_sync] {
                    const std::string text = strprintf("taken at height %i, in sync %i", best_height, in_sync);
                    const PublishedManifest gone(
                        scraper.Key(), {"a beacon list part " + text, "a project part " + text}, GetAdjustedTime());
                    BOOST_REQUIRE(gone.Published());

                    return gone.Message();
                }();

                const Removal removal{Hash(as_published)};

                CDataStream received(as_published);

                BOOST_CHECK(CScraperManifest::RecvManifest(nullptr, received));
                BOOST_CHECK_EQUAL(manifests_held(), manifests_before + 1);

                LOCK(CScraperManifest::cs_mapManifest);

                BOOST_CHECK_EQUAL(CScraperManifest::mapManifest.count(removal.hash), 1U);
            }
        }
    }
}

// The receive limit is -maxreceivebuffer in thousands of bytes, 16,000 where none is given, and never less than the
// largest block and 100,000 bytes more: a block of any size a block can have is a message a peer can send.
BOOST_AUTO_TEST_CASE(the_receive_limit_is_its_setting_and_no_less_than_the_largest_block)
{
    BOOST_CHECK_EQUAL(DEFAULT_MAX_RECEIVE_BUFFER, 16000u);
    BOOST_CHECK_EQUAL(MIN_MAX_RECEIVE_BUFFER, 13100u);
    BOOST_CHECK_EQUAL(MIN_MAX_RECEIVE_BUFFER * 1000, MAX_BLOCK_SERIALIZED_SIZE + 100000);

    BOOST_REQUIRE(!gArgs.IsArgSet("-maxreceivebuffer"));
    BOOST_CHECK_EQUAL(ReceiveFloodSize(), 16000000u);

    const std::vector<std::pair<std::string, unsigned int>> settings = {
        {"5000", 13100000u},    // the default before this limit was raised
        {"13099", 13100000u},
        {"13100", 13100000u},
        {"13101", 13101000u},
        {"20000", 20000000u},
        {"0", 13100000u},
        {"-1", 13100000u},
        {"99999999999", 4294967000u},
    };

    for (const auto& [value, expected] : settings) {
        const grc_test::ForcedArgGuard setting("maxreceivebuffer", value);

        BOOST_CHECK_MESSAGE(ReceiveFloodSize() == expected,
                            "-maxreceivebuffer=" << value << " gives " << ReceiveFloodSize());
    }
}

// A peer over the receive limit is not read from until the node has caught up, and an unfinished message is not
// processed. So a message that could not complete within the limit would never be read to its end, and it is
// refused at its header, as one over the protocol's maximum is. The header's own bytes count with the message. A
// message that just fits is read to its end with nothing else waiting, and the peer is never paused on the way.
BOOST_AUTO_TEST_CASE(a_message_that_cannot_complete_within_the_receive_limit_is_refused_at_its_header)
{
    const grc_test::ForcedArgGuard setting("maxreceivebuffer", ToString(MIN_MAX_RECEIVE_BUFFER));

    const unsigned int largest = ReceiveFloodSize() - CMessageHeader::HEADER_SIZE;

    const auto header = [](const unsigned int size) {
        CDataStream ss(SER_NETWORK, INIT_PROTO_VERSION);
        ss << CMessageHeader(NetMsgType::BLOCK, size);

        return SerializeData(ss.begin(), ss.end());
    };

    const auto takes_header = [&header](const unsigned int size) {
        const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                                  CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE),
                                                  "", true);
        const SerializeData bytes = header(size);

        LOCK(peer->cs_vRecvMsg);
        return peer->ReceiveMsgBytes(CharCast(UCharCast(bytes.data())), bytes.size());
    };

    BOOST_CHECK(takes_header(MAX_BLOCK_SERIALIZED_SIZE));
    BOOST_CHECK(takes_header(largest));
    BOOST_CHECK(!takes_header(largest + 1));
    BOOST_CHECK(!takes_header(ReceiveFloodSize()));
    BOOST_CHECK(!takes_header(MAX_SIZE));

    // With the limit set above the protocol's maximum, that maximum decides, as before.
    {
        const grc_test::ForcedArgGuard above_the_maximum("maxreceivebuffer", "40000");

        BOOST_REQUIRE_GT(ReceiveFloodSize(), MAX_SIZE + CMessageHeader::HEADER_SIZE);
        BOOST_CHECK(takes_header(MAX_SIZE));
        BOOST_CHECK(!takes_header(MAX_SIZE + 1));
    }

    // The largest message, alone, in pieces of the size the socket handler reads.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE), "", true);
    CNode& node = *peer;
    const SerializeData start = header(largest);
    const std::vector<char> piece(0x10000, 0);

    LOCK(node.cs_vRecvMsg);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(start.data())), start.size()));

    bool paused = false;

    for (unsigned int left = largest; left > 0; ) {
        const unsigned int now = std::min<unsigned int>(left, piece.size());

        BOOST_REQUIRE(node.ReceiveMsgBytes(piece.data(), now));
        paused = paused || node.fPauseRecv;
        left -= now;
    }

    BOOST_CHECK(!paused);
    BOOST_REQUIRE_EQUAL(node.vRecvMsg.size(), 1u);
    BOOST_CHECK(node.vRecvMsg.front().complete());
    BOOST_CHECK_EQUAL(node.GetTotalRecvSize(), ReceiveFloodSize());
}

// A peer whose messages wait for the node to process them, past the receive limit, is not refused and not scored.
// The node stops reading from it (fPauseRecv, which keeps its socket out of the socket handler's wait for reading)
// and reads from it again once enough has been processed. The handler disconnects a peer whose bytes
// ReceiveMsgBytes() refuses, so what shows that the peer is kept is that every call here takes its bytes.
BOOST_AUTO_TEST_CASE(a_peer_over_the_receive_limit_is_paused_until_its_messages_are_processed)
{
    BOOST_REQUIRE(g_peerman);
    grc_test::StateGuard guard;
    const CMedianFilter<int> peer_block_counts = WITH_LOCK(cs_main, return cPeerBlockCounts);
    const grc_test::ForcedArgGuard setting("maxreceivebuffer", ToString(MIN_MAX_RECEIVE_BUFFER));

    SetMockTime(1700000000);

    // An address that can be scored: a local one never is.
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("192.0.2.1", 0)), NODE_NONE), "", true);
    CNode& node = *peer;
    node.CloseSocketDisconnect();
    node.fDisconnect = false;

    LOCK(node.cs_vRecvMsg);

    const SerializeData version = VersionMessage(1700000000);
    BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(version.data())), version.size()));
    g_peerman->ProcessMessages(&node);
    BOOST_REQUIRE(node.nVersion == PROTOCOL_VERSION);
    TakeSent(node);
    BOOST_REQUIRE(node.vRecvMsg.empty());
    BOOST_REQUIRE(!node.fPauseRecv);

    // Messages of a million bytes each, of a command the node does not know and so passes over.
    CDataStream payload(SER_NETWORK, INIT_PROTO_VERSION);
    payload.write(MakeByteSpan(std::vector<unsigned char>(1000000, 0x61)));
    const SerializeData message = WireMessage("notacommand", payload);
    const unsigned int each = message.size();

    BOOST_REQUIRE_EQUAL(each, 1000000u + CMessageHeader::HEADER_SIZE);

    unsigned int queued = 0;

    while (queued <= ReceiveFloodSize()) {
        BOOST_REQUIRE(!node.fPauseRecv);
        BOOST_REQUIRE(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));
        queued += each;
        BOOST_REQUIRE_EQUAL(node.GetTotalRecvSize(), queued);
    }

    // Fourteen of them are over 13,100,000 bytes; thirteen were not.
    BOOST_CHECK_EQUAL(queued, 14 * each);
    BOOST_CHECK(node.fPauseRecv);

    // Bytes given for a paused peer are still taken: the pause is the handler's, which does not read for one.
    BOOST_CHECK(node.ReceiveMsgBytes(CharCast(UCharCast(message.data())), message.size()));
    BOOST_CHECK(node.fPauseRecv);

    // The node catches up, and reads from the peer again.
    for (int pass = 0; pass < 20 && !node.vRecvMsg.empty(); ++pass) {
        g_peerman->ProcessMessages(&node);
        BOOST_CHECK_EQUAL(node.fPauseRecv.load(), node.GetTotalRecvSize() > ReceiveFloodSize());
    }

    BOOST_CHECK(node.vRecvMsg.empty());
    BOOST_CHECK(!node.fPauseRecv);
    BOOST_CHECK_EQUAL(node.GetMisbehavior(), 0);

    TakeSent(node);
    WITH_LOCK(cs_main, cPeerBlockCounts = peer_block_counts);
}

// The socket handler waits for something to read from a peer while the peer is under the receive limit, and for a
// chance to send while the node has something to send it: the two do not exclude each other, so that two nodes
// with much queued for each other both keep reading. A socket that is not read stays readable: were a paused peer's
// socket waited on for reading, the wait would return at once every time. An error on the socket is waited for in
// every state.
BOOST_AUTO_TEST_CASE(the_socket_handler_does_not_wait_to_read_from_a_paused_peer)
{
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("127.0.0.1", 0)), NODE_NONE), "", true);
    CNode& node = *peer;

    LOCK(node.cs_vSend);

    BOOST_REQUIRE(node.vSendMsg.empty());
    BOOST_REQUIRE(!node.fPauseRecv);
    BOOST_CHECK_EQUAL(node.SocketEventsWanted(), Sock::RECV | Sock::ERR);

    node.fPauseRecv = true;
    BOOST_CHECK_EQUAL(node.SocketEventsWanted(), Sock::ERR);

    // With something to send, the handler waits to send as well, and to read unless the peer is paused.
    node.vSendMsg.emplace_back(SerializeData(32));
    BOOST_CHECK_EQUAL(node.SocketEventsWanted(), Sock::SEND | Sock::ERR);

    node.fPauseRecv = false;
    BOOST_CHECK_EQUAL(node.SocketEventsWanted(), Sock::RECV | Sock::SEND | Sock::ERR);

    node.vSendMsg.clear();
    BOOST_CHECK_EQUAL(node.SocketEventsWanted(), Sock::RECV | Sock::ERR);
}

// What the handler does with the events on a peer's socket. Data is read. An error is read for as well, since the
// read is what gives the error, unless the peer is over the receive limit: that peer was not waited on for reading,
// and a read for it would take more from a peer the node holds too much from already. It is dropped.
BOOST_AUTO_TEST_CASE(the_socket_handler_drops_a_paused_peer_whose_socket_reports_an_error)
{
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("192.0.2.1", 0)), NODE_NONE), "", true);
    CNode& node = *peer;

    BOOST_REQUIRE(!node.fPauseRecv);
    BOOST_CHECK(node.RecvActionFor(0, 0, false) == CNode::RecvAction::NONE);
    BOOST_CHECK(node.RecvActionFor(Sock::SEND, 0, false) == CNode::RecvAction::NONE);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV, 0, false) == CNode::RecvAction::READ);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::SEND, 0, false) == CNode::RecvAction::READ);
    BOOST_CHECK(node.RecvActionFor(Sock::ERR, 0, false) == CNode::RecvAction::READ);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::ERR, 0, false) == CNode::RecvAction::READ);

    node.fPauseRecv = true;
    BOOST_CHECK(node.RecvActionFor(0, 0, false) == CNode::RecvAction::NONE);
    BOOST_CHECK(node.RecvActionFor(Sock::SEND, 0, false) == CNode::RecvAction::NONE);
    BOOST_CHECK(node.RecvActionFor(Sock::ERR, 0, false) == CNode::RecvAction::DROP);
    BOOST_CHECK(node.RecvActionFor(Sock::SEND | Sock::ERR, 0, false) == CNode::RecvAction::DROP);
    BOOST_CHECK(node.RecvActionFor(Sock::SEND | Sock::ERR, 100, true) == CNode::RecvAction::DROP);

    // The pause was set after the handler began to wait on this peer for reading: what it waited for is read.
    BOOST_CHECK(node.RecvActionFor(Sock::RECV, 0, false) == CNode::RecvAction::READ);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::ERR, 0, false) == CNode::RecvAction::READ);
}

// The handler sends to a peer before it reads from it. Where the send moved bytes and left more to send, the peer
// takes what it is sent slower than the node sends it, and the node does not read from it in that pass: what the
// peer has sent waits in the sockets' buffers, which is the transport's own flow control. An error is acted on
// all the same. Where nothing could be sent the node reads, so that two nodes with much queued for each other
// do not stop each other below the receive limit.
BOOST_AUTO_TEST_CASE(the_socket_handler_does_not_read_in_a_pass_where_a_send_left_data)
{
    const auto peer = std::make_unique<CNode>(INVALID_SOCKET,
                                              CAddress(CService(LookupNumeric("192.0.2.1", 0)), NODE_NONE), "", true);
    CNode& node = *peer;

    BOOST_REQUIRE(!node.fPauseRecv);

    // The send moved bytes and left more.
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::SEND, 100, true) == CNode::RecvAction::NONE);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::SEND, 1, true) == CNode::RecvAction::NONE);
    BOOST_CHECK(node.RecvActionFor(Sock::SEND, 100, true) == CNode::RecvAction::NONE);

    // The send emptied the queue, or there was none.
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::SEND, 100, false) == CNode::RecvAction::READ);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV, 0, false) == CNode::RecvAction::READ);

    // The send moved nothing and data is left: the peer's socket took none of it. The node reads, or two nodes
    // in that state would each wait for the other to read first.
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::SEND, 0, true) == CNode::RecvAction::READ);

    // An error is read for, as in a pass with no send.
    BOOST_CHECK(node.RecvActionFor(Sock::SEND | Sock::ERR, 100, true) == CNode::RecvAction::READ);
    BOOST_CHECK(node.RecvActionFor(Sock::RECV | Sock::SEND | Sock::ERR, 100, true) == CNode::RecvAction::READ);
}

#ifndef WIN32
// What a send reports to the handler: the bytes it moved, and whether more is left to send. The far end of the
// connection here reads nothing until it is told to, so the socket's buffer fills. Both ends are non-blocking, as
// the socket of an outbound peer is, so that a send that finds no room returns whatever the system makes of the
// send's own do-not-wait flag on a blocking socket.
BOOST_AUTO_TEST_CASE(a_send_reports_the_bytes_it_moved_and_whether_more_is_left)
{
    int fds[2];
    BOOST_REQUIRE_EQUAL(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    const Sock far_end(fds[1]);
    const auto peer = std::make_unique<CNode>(fds[0], CAddress(CService(LookupNumeric("192.0.2.1", 0)), NODE_NONE),
                                              "", true);
    CNode& node = *peer;

    sock_test::SetNonBlocking(fds[0]);
    sock_test::SetNonBlocking(fds[1]);

    // A small send buffer of a fixed size, so that the two large messages below are more than the socket takes
    // whatever the host's default is.
    const int send_buffer = 0x10000;
    BOOST_REQUIRE_EQUAL(::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer)), 0);

    LOCK(node.cs_vSend);

    const auto queue = [&node](const size_t size) EXCLUSIVE_LOCKS_REQUIRED(node.cs_vSend) {
        node.vSendMsg.emplace_back(SerializeData(size));
        node.nSendSize += size;
    };

    // What the far end has been sent and not yet read, read now.
    const auto far_end_reads = [&far_end]() {
        std::vector<char> buffer(0x10000);
        size_t total = 0;

        for (;;) {
            const int bytes = far_end.Recv(buffer.data(), buffer.size(), MSG_DONTWAIT);

            if (bytes <= 0) {
                return total;
            }

            total += bytes;
        }
    };

    // Nothing to send.
    BOOST_CHECK(SocketSendData(&node) == std::make_pair(size_t{0}, false));

    // A message the socket takes whole.
    queue(100);
    BOOST_CHECK(SocketSendData(&node) == std::make_pair(size_t{100}, false));
    BOOST_CHECK(node.vSendMsg.empty());
    BOOST_CHECK_EQUAL(far_end_reads(), 100U);

    // More than the socket takes: some of it is sent, and data is left.
    const size_t large = 4000000;

    queue(large);
    queue(large);

    const std::pair<size_t, bool> first = SocketSendData(&node);

    BOOST_CHECK_GT(first.first, 0U);
    BOOST_CHECK_LT(first.first, 2 * large);
    BOOST_CHECK(first.second);

    // The socket is full now. A send moves nothing, and data is still left: this is the pass in which the handler
    // reads.
    BOOST_CHECK(SocketSendData(&node) == std::make_pair(size_t{0}, true));

    // The far end reads, and the rest goes out. The last send leaves nothing.
    size_t sent = first.first;
    size_t read = 0;
    std::pair<size_t, bool> last = first;

    for (int pass = 0; pass < 100000 && last.second; ++pass) {
        read += far_end_reads();
        last = SocketSendData(&node);
        sent += last.first;
    }

    read += far_end_reads();

    BOOST_CHECK(!last.second);
    BOOST_CHECK_EQUAL(sent, 2 * large);
    BOOST_CHECK_EQUAL(read, 2 * large);
    BOOST_CHECK(node.vSendMsg.empty());
    BOOST_CHECK(!node.fDisconnect);

    // With no socket nothing moves, and the report still says whether data is left.
    node.CloseSocketDisconnect();
    BOOST_CHECK(SocketSendData(&node) == std::make_pair(size_t{0}, false));

    queue(100);
    BOOST_CHECK(SocketSendData(&node) == std::make_pair(size_t{0}, true));
}
#endif

BOOST_AUTO_TEST_SUITE_END()
