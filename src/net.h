// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2012 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.
#ifndef BITCOIN_NET_H
#define BITCOIN_NET_H

#include <deque>
#include <array>
#include <boost/thread.hpp>
#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#include "consensus/consensus.h"
#include "netbase.h"
#include "mruset.h"
#include "limitedmap.h"
#include "protocol.h"
#include "streams.h"
#include "addrman.h"
#include "util/sock.h"

#ifndef WIN32
#include <arpa/inet.h>
#endif

class CNode;
class CBlockIndex;
class CBlockLocator;
extern CCriticalSection cs_main;
// Duplicate extern of the chain.h declaration; both must carry the
// GUARDED_BY annotation so cross-TU readers via net.h see the contract.
extern int nBestHeight GUARDED_BY(cs_main);


/** Time between pings automatically sent out for latency probing and keepalive (in seconds). */
static const int PING_INTERVAL = 2 * 60;
/** Time after which to disconnect, after waiting for a ping response (or inactivity). */
static const int TIMEOUT_INTERVAL = 20 * 60;
extern int MAX_OUTBOUND_CONNECTIONS;
extern int PEER_TIMEOUT;
//! Peer-address lifespan in days (-addrlifespan): addresses older than this
//! are not relayed. Defined in net.cpp (moved from main.cpp, issue #3125 C9).
extern unsigned int nNodeLifespan;

typedef int64_t NodeId;

//! The default of -maxreceivebuffer, in thousands of bytes.
static const unsigned int DEFAULT_MAX_RECEIVE_BUFFER = 16 * 1000;
//! The least the receive limit is, in thousands of bytes, whatever -maxreceivebuffer says: the largest block and
//! 100,000 bytes more, so that a block of any size a block can have is a message a peer can send.
static const unsigned int MIN_MAX_RECEIVE_BUFFER = (MAX_BLOCK_SERIALIZED_SIZE + 100000) / 1000;

//! The most bytes of messages a peer has sent and this node has not yet processed before the node stops reading
//! from that peer until it has caught up.
inline unsigned int ReceiveFloodSize()
{
    return 1000 * static_cast<unsigned int>(std::clamp<int64_t>(
        gArgs.GetArg("-maxreceivebuffer", DEFAULT_MAX_RECEIVE_BUFFER),
        MIN_MAX_RECEIVE_BUFFER, std::numeric_limits<unsigned int>::max() / 1000));
}
inline unsigned int SendBufferSize() { return 1000*gArgs.GetArg("-maxsendbuffer", 1*1000); }

void AddOneShot(std::string strDest);
bool GetMyExternalIP(CNetAddr& ipRet);
void AddressCurrentlyConnected(const CService& addr);
void MapPort();
unsigned short GetListenPort();
bool BindListenPort(const CService &bindAddr, std::string& strError=REF(std::string()));
void StartNode(void* parg);
bool StopNode();

//! Whether inbound P2P listening is disabled (-listen=0). State lives in
//! net.cpp; extracted from the former util.h fNoListen global so util.h is
//! stateless. Set once from init.
bool IsListenDisabled();
void SetListenDisabled(bool disabled);

struct LocalServiceInfo {
    int nScore;
    int nPort;
};

extern CCriticalSection cs_mapLocalHost;
extern std::map<CNetAddr, LocalServiceInfo> mapLocalHost GUARDED_BY(cs_mapLocalHost);

enum
{
    LOCAL_NONE,   // unknown
    LOCAL_IF,     // address a local interface listens on
    LOCAL_BIND,   // address explicit bound to
    LOCAL_UPNP,   // address reported by UPnP
    LOCAL_HTTP,   // address reported by whatismyip.com and similar
    LOCAL_MANUAL, // address explicitly specified (-externalip=)

    LOCAL_MAX
};

bool IsLimited(enum Network net);
bool IsLimited(const CNetAddr& addr);
bool AddLocal(const CService& addr, int nScore = LOCAL_NONE);
bool AddLocal(const CNetAddr& addr, int nScore = LOCAL_NONE);
bool SeenLocal(const CService& addr);
bool IsLocal(const CService& addr);
bool GetLocal(CService& addr, const CNetAddr* paddrPeer = nullptr);
bool IsReachable(const CNetAddr &addr);
void SetReachable(enum Network net, bool fFlag = false);
CAddress GetLocalAddress(const CNetAddr* paddrPeer = nullptr);
void AdvertiseLocal(CNode *pnode = nullptr);

enum
{
    MSG_TX = 1,
    MSG_BLOCK,
    MSG_PART,
    MSG_SCRAPERINDEX,
    MSG_PSGT,
};


extern bool fDiscover;
extern ServiceFlags nLocalServices;
extern ThreadHandler* netThreads;


extern CCriticalSection cs_vAddedNodes;
extern std::vector<std::string> vAddedNodes GUARDED_BY(cs_vAddedNodes);


class CNodeStats
{
public:
    NodeId id;
    uint64_t nServices;
    CAddress addr;
    int64_t nLastSend;
    int64_t nLastRecv;
    uint64_t nSendBytes;
    uint64_t nRecvBytes;
    int64_t nTimeConnected;
    int64_t nTimeOffset;
    std::string addrName;
    int nVersion;
    std::string strSubVer;
    bool fInbound;
    int nStartingHeight;
    int nMisbehavior;
    double dPingTime;
    double dMinPing;
    double dPingWait;
	std::string addrLocal;
	int nTrust;
};




class CNetMessage {
public:
    bool in_data;                   // parsing header (false) or data (true)

    CDataStream hdrbuf;             // partially received header
    CMessageHeader hdr;             // complete header
    unsigned int nHdrPos;

    CDataStream vRecv;              // received message data
    unsigned int nDataPos;

    int64_t nTime;                  // time (in microseconds, mockable) of message receipt.

    CNetMessage(int nTypeIn, int nVersionIn) : hdrbuf(nTypeIn, nVersionIn), vRecv(nTypeIn, nVersionIn) {
        hdrbuf.resize(24);
        in_data = false;
        nHdrPos = 0;
        nDataPos = 0;
        nTime = 0;
    }

    bool complete() const
    {
        if (!in_data)
            return false;
        return (hdr.nMessageSize == nDataPos);
    }

    void SetVersion(int nVersionIn)
    {
        hdrbuf.SetVersion(nVersionIn);
        vRecv.SetVersion(nVersionIn);
    }

    int readHeader(const char *pch, unsigned int nBytes);
    int readData(const char *pch, unsigned int nBytes);
};





/** Information about a peer */
class CNode
{
public:
    // socket
    // From the version message; written and read as the comment at nVersion
    // below sets out.
    std::atomic<uint64_t> nServices{0};
    // RAII socket wrapper (issue #2558 PR 5a), replacing the raw SOCKET
    // hSocket. The socket-handler thread reads it (to poll/recv/send) while
    // CloseSocketDisconnect may reset it from another thread, so it is guarded;
    // callers take a shared_ptr copy under the lock via GetSock() and operate
    // on that local copy, keeping the fd alive for the duration of a recv/send.
    mutable Mutex m_sock_mutex;
    std::shared_ptr<Sock> m_sock GUARDED_BY(m_sock_mutex);
    CCriticalSection cs_vSend;
    CDataStream ssSend GUARDED_BY(cs_vSend);
    size_t nSendSize GUARDED_BY(cs_vSend); // total size of all vSendMsg entries
    size_t nSendOffset GUARDED_BY(cs_vSend); // offset inside the first vSendMsg already sent
    std::atomic<uint64_t> nSendBytes {0};
    std::deque<SerializeData> vSendMsg GUARDED_BY(cs_vSend);

    CCriticalSection cs_vRecvMsg;
    std::deque<CNetMessage> vRecvMsg GUARDED_BY(cs_vRecvMsg);
    std::atomic<uint64_t> nRecvBytes {0};
    int nRecvVersion GUARDED_BY(cs_vRecvMsg);
    //! Whether what the peer has sent and this node has not yet processed is over the receive limit
    //! (ReceiveFloodSize()). While it is, the socket handler does not read from the peer. Written with
    //! cs_vRecvMsg held, where bytes are added to the queue and where processed messages are taken off it
    //! (UpdateRecvPause()), and read by the socket handler without it.
    std::atomic<bool> fPauseRecv {false};

    // These three were plain int64_t historically (Bitcoin-Core-inherited).
    // ThreadSocketHandler2's inactivity-check loop reads them racily against
    // the message-handler / connection-accept paths that write them; TSan
    // surfaced races in SocketSendData and in ThreadSocketHandler2's
    // inactivity check (net.cpp) and elsewhere tracking the same addresses.
    // Atomicising matches the pattern already used for nSendBytes /
    // nRecvBytes / nTimeOffset directly above.
    std::atomic<int64_t> nLastSend{0};
    std::atomic<int64_t> nLastRecv{0};
    std::atomic<int64_t> nTimeConnected{0};
    int64_t nNextRebroadcastTime;
    std::atomic<int64_t> nTimeOffset{0};
    CAddress addr;
    std::string addrName;
    // addrLocal is the local address as seen by this peer (sent by them in
    // their VERSION message). It is written once on the message-handler
    // thread that processes that VERSION, and read concurrently by the GUI
    // peers-table refresh (under m_nodes_mutex) and by net.cpp helpers
    // (GetLocalAddress / IsPeerAddrLocalGood). The pre-existing pattern
    // covered the readers (which hold m_nodes_mutex) but not the writer (which
    // holds cs_vRecvMsg, a different mutex), surfaced as TSan G4/G5 races
    // in CNetAddr::IsValid via CNode::copyStats.
    //
    // Use the GetAddrLocal()/SetAddrLocal() accessors below rather than
    // touching the field directly.
    mutable CCriticalSection cs_addrLocal;
    CService addrLocal GUARDED_BY(cs_addrLocal);

    // The fields the version message carries (nServices, nVersion, the
    // subversion, nStartingHeight, nTrust, fClient, nTimeOffset) are written
    // once, by the message-handler thread that processes that message, under
    // that node's cs_vRecvMsg alone. They are read from other threads under
    // other locks or none: copyStats() for getpeerinfo and the GUI's peer
    // table (RPC and GUI threads, under m_nodes_mutex), RelayInventory() and
    // UpdatedBlockTip() (whichever thread relays), and
    // AskForOutstandingBlocks() (RPC). The scalars are
    // atomics. The subversion is a std::string, which read during its
    // assignment is not a stale value but a freed buffer, so it is behind
    // m_subver_mutex, with GetSubVer()/SetSubVer() below. The handler reads
    // the whole message into locals, validates them, and publishes them at
    // one site, nVersion last: the paths that treat a peer as past its
    // handshake test nVersion, so a peer whose nVersion they find set has the
    // rest set too.
    std::atomic<int> nVersion{0};
    mutable Mutex m_subver_mutex;
    std::string m_subver GUARDED_BY(m_subver_mutex);
    std::atomic<int> nTrust{0};
	////////////////////////


	//Block Flood attack Halford
	int64_t nLastOrphan;
	int nOrphanCount;
	int nOrphanCountViolations;


    // Fixed at construction, like fInbound: ConnectNode() publishes the node
    // in m_nodes, where every thread can see it, before it returns.
    const bool fOneShot;
    std::atomic<bool> fClient{false}; // set by the version message; see nVersion
    bool fInbound;
    // Atomic: written by ThreadOpenConnections2 (OpenNetworkConnection sets true
    // after a successful outbound connection) and read by both
    // ThreadSocketHandler2 (close-side bookkeeping) and the message-handler
    // thread (first-messages "remember this address" path). No common lock --
    // sibling of the same CNode-scalar pattern atomicised for G6-G10.
    std::atomic<bool> fNetworkNode;
    // The handshake's other gate, set last by the version handler; atomic as
    // nVersion is, so a reader on another thread sees it whole.
    std::atomic<bool> fSuccessfullyConnected{false};
    std::atomic_bool fDisconnect;
    CSemaphoreGrant grantOutbound;
protected:

    // Denial-of-service detection/prevention. The misbehavior score map and its
    // address-keyed accessors moved to net_processing (issue #2558 PR 2c); the
    // thin Misbehaving()/GetMisbehavior() wrappers below forward to them.

public:
    //! The entries of a getdata that have not been served yet, in the order
    //! they were asked for. The message handler serves them as the send queue
    //! has room and handles no further message from the peer until they are
    //! gone, so they are the entries of one getdata: at most MAX_INV_SZ.
    std::deque<CInv> vRecvGetData GUARDED_BY(cs_vRecvMsg);
    //! How many PSGT entries of that getdata have been served.
    size_t nGetDataPsgtServed GUARDED_BY(cs_vRecvMsg){0};

    uint256 hashContinue;
    CBlockIndex* pindexLastGetBlocksBegin;
    uint256 hashLastGetBlocksEnd;
    std::atomic<int> nStartingHeight{-1}; // from the version message; see nVersion

    // flood relay
    std::vector<CAddress> vAddrToSend;
    mruset<CAddress> setAddrKnown;
    bool fGetAddr;
    uint256 hashCheckpointKnown; // ppcoin: known sent sync-checkpoint

    // inventory based relay
    CCriticalSection cs_inventory;
    mruset<CInv> setInventoryKnown GUARDED_BY(cs_inventory);
    std::vector<CInv> vInventoryToSend GUARDED_BY(cs_inventory);
    std::multimap<int64_t, CInv> mapAskFor;

    // Ping time measurement:
    // The pong reply we're expecting, or 0 if no pong expected. Set on the
    // ping-send path in SendMessages and cleared on the PONG receive path in
    // ProcessMessage; read raw from ThreadSocketHandler2's timeout check. The
    // companion nPingUsecTime / nMinPingUsecTime below were already atomic;
    // atomicising these two closes the matching races (TSan: the PONG branch
    // of ProcessMessage in net_processing.cpp and the ping-timeout check in
    // ThreadSocketHandler2 in net.cpp).
    std::atomic<uint64_t> nPingNonceSent{0};
    // Time (in usec) the last ping was sent, or 0 if no ping was ever sent.
    std::atomic<int64_t> nPingUsecStart{0};
    // Last measured round-trip time.
    std::atomic<int64_t> nPingUsecTime{0};
    // Best measured round-trip time.
    std::atomic<int64_t> nMinPingUsecTime{std::numeric_limits<int64_t>::max()};

    // The random nonce this connection puts in its outgoing VERSION message
    // (issue #3067). Carried per-CNode so self-connection detection compares an
    // incoming VERSION's nonce against the nonce WE sent on each connection
    // (CConnman::CheckIncomingNonce), rather than a single process-global nonce
    // that concurrent outbound handshakes could overwrite. Set in PushVersion;
    // read on the message-handler thread under m_nodes_mutex, hence atomic.
    std::atomic<uint64_t> nLocalHostNonce{0};

    // Whether a ping is requested.
    bool fPingQueued;

    CNode(SOCKET hSocketIn, CAddress addrIn, std::string addrNameIn = "", bool fInboundIn=false, bool fOneShotIn=false) : m_sock(std::make_shared<Sock>(hSocketIn)), ssSend(SER_NETWORK, INIT_PROTO_VERSION), fOneShot(fOneShotIn), setAddrKnown(5000)
    {
        nRecvVersion = INIT_PROTO_VERSION;
        nLastSend = 0;
        nLastRecv = 0;
        nTimeConnected = GetAdjustedTime();
        nNextRebroadcastTime = GetAdjustedTime();
        addr = addrIn;
        addrName = addrNameIn == "" ? addr.ToStringIPPort() : addrNameIn;
        fInbound = fInboundIn;
        fNetworkNode = false;
        fDisconnect = false;
        nSendSize = 0;
        nSendOffset = 0;
        hashContinue.SetNull();
        pindexLastGetBlocksBegin = 0;
        hashLastGetBlocksEnd.SetNull();
        fGetAddr = false;
		//Orphan Attack
		nLastOrphan=0;
		nOrphanCount=0;
		nOrphanCountViolations=0;
        hashCheckpointKnown.SetNull();
        setInventoryKnown.max_size(SendBufferSize() / 1000);
        nPingNonceSent = 0;
        nPingUsecStart = 0;
        nLocalHostNonce = 0; // overwritten by PushVersion (issue #3067)
        fPingQueued = false;

        // Be shy and don't send version until we hear
        if (hSocketIn != INVALID_SOCKET && !fInbound)
            PushVersion();
    }

    ~CNode()
    {
        // m_sock's destructor closes the underlying socket (issue #2558 PR 5a).
    }

private:

    CNode(const CNode&);
    void operator=(const CNode&);

    NodeId GetNewNodeId();

    const NodeId id = GetNewNodeId();
    // In newer Bitcoin, this is in the connection manager class.
    // For us, we will put it here for the time being.
    static std::atomic<NodeId> nLastNodeId;

    // Network usage totals
    static std::atomic<uint64_t> nTotalBytesRecv;
    static std::atomic<uint64_t> nTotalBytesSent;


public:

    NodeId GetId() const {
        return id;
    }

    unsigned int GetTotalRecvSize() EXCLUSIVE_LOCKS_REQUIRED(cs_vRecvMsg)
    {
        unsigned int total = 0;
        for (auto const& msg : vRecvMsg)
            total += msg.vRecv.size() + CMessageHeader::HEADER_SIZE;
        return total;
    }

    bool ReceiveMsgBytes(const char *pch, unsigned int nBytes) EXCLUSIVE_LOCKS_REQUIRED(cs_vRecvMsg);

    //! Set fPauseRecv from what the queue holds now. Called where bytes were added to the queue and where
    //! processed messages were taken off it.
    void UpdateRecvPause() EXCLUSIVE_LOCKS_REQUIRED(cs_vRecvMsg);

    //! The events the socket handler waits for on this peer's socket. An error, always. A chance to send while
    //! there is something to send. Something to read unless the peer is over the receive limit (fPauseRecv),
    //! whether or not there is something to send: two nodes that each waited to send before they read would stop
    //! each other once both had more queued than the sockets' buffers take. Below the receive limit they do
    //! not. A socket that is not read stays readable, so a peer over the limit is left out of the wait for
    //! reading, or the handler would not wait at all.
    Sock::Event SocketEventsWanted() const EXCLUSIVE_LOCKS_REQUIRED(cs_vSend);

    //! What the socket handler does with a peer whose socket reported an event.
    enum class RecvAction {
        NONE, //!< Nothing to read.
        READ, //!< Read what the socket holds.
        DROP, //!< Disconnect the peer.
    };

    //! What the handler does for the events that occurred on this peer's socket. A peer over the receive limit
    //! was not waited on for reading, so what its socket reports is an error: the connection has failed or
    //! closed, or, where the system reports it so, urgent data waits. To read for it would take more from a peer
    //! the node already holds too much from, with no bound, so that peer is dropped. Any other peer is read on
    //! an error as on data, and the read gives the error.
    //!
    //! The handler sends before it reads, and says here what its send to this peer in this pass did: the bytes
    //! it moved, and whether more is left to send. Where it moved bytes and left more, the peer takes what it
    //! is sent slower than the node sends it, and data from it is not read in this pass. Where it moved nothing
    //! the peer is read, so that two nodes with much queued for each other do not stop each other. An error is
    //! acted on all the same.
    RecvAction RecvActionFor(Sock::Event occurred, size_t bytes_sent, bool data_left) const;

    void SetRecvVersion(int nVersionIn) EXCLUSIVE_LOCKS_REQUIRED(cs_vRecvMsg)
    {
        // The messages in the queue have the current version already.
        if (nVersionIn == nRecvVersion) return;

        nRecvVersion = nVersionIn;
        for (auto &msg : vRecvMsg)
            msg.SetVersion(nVersionIn);
    }

    void AddAddressKnown(const CAddress& addr)
    {
        setAddrKnown.insert(addr);
    }

    void PushAddress(const CAddress& addr)
    {
        // Known checking here is only to save space from duplicates.
        // SendMessages will filter it again for knowns that were added
        // after addresses were pushed.
        if (addr.IsValid() && !setAddrKnown.count(addr) && vAddrToSend.size() < 10000)
            vAddrToSend.push_back(addr);
    }


    void AddInventoryKnown(const CInv& inv)
    {
        {
            LOCK(cs_inventory);
            setInventoryKnown.insert(inv);
        }
    }

    void PushInventory(const CInv& inv)
    {
        {
            LOCK(cs_inventory);
            if (!setInventoryKnown.count(inv) && vInventoryToSend.size() < 10000)
                vInventoryToSend.push_back(inv);
        }
    }


    void BeginMessage(const char* pszCommand) EXCLUSIVE_LOCKS_REQUIRED(cs_vSend)
    {
        // Invariant: ssSend is empty between messages. EndMessage() clears it
        // after queueing, and PushMessage() calls AbortMessage() on any
        // exception; every caller holds cs_vSend. Guards against a new caller
        // that begins a message without ending or aborting the previous one.
        assert(ssSend.size() == 0);
        ssSend << CMessageHeader(pszCommand, 0);
    }

    void AbortMessage() EXCLUSIVE_LOCKS_REQUIRED(cs_vSend)
    {
        ssSend.clear();

        LogPrint(BCLog::LogFlags::NOISY, "(aborted)");
    }

    void EndMessage() EXCLUSIVE_LOCKS_REQUIRED(cs_vSend);

    void PushVersion();

    template<typename T>
    void PushFields(T field) EXCLUSIVE_LOCKS_REQUIRED(cs_vSend)
    {
        ssSend << field;
    }

    template<typename T, typename... Tfields>
    void PushFields(T field, Tfields... fields) EXCLUSIVE_LOCKS_REQUIRED(cs_vSend)
    {
        ssSend << field;
        PushFields(fields...);
    }

    void PushMessage(const char* pszCommand)
    {
        LOCK(cs_vSend);

        try
        {
            BeginMessage(pszCommand);
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    template<typename... Args>
    void PushMessage(const char* pszCommand, Args... args)
    {
        LOCK(cs_vSend);

        try
        {
            BeginMessage(pszCommand);
            PushFields(args...);
            EndMessage();
        }
        catch (...)
        {
            AbortMessage();
            throw;
        }
    }

    void PushGetBlocks(CBlockIndex* pindexBegin, uint256 hashEnd);
    void CloseSocketDisconnect();

    //! Thread-safe accessor for the socket (issue #2558 PR 5a). Returns a
    //! shared_ptr copy (possibly null, after disconnect). Hold the returned
    //! copy across a send/recv so the fd cannot be closed underneath you.
    std::shared_ptr<Sock> GetSock() const LOCKS_EXCLUDED(m_sock_mutex)
    {
        LOCK(m_sock_mutex);
        return m_sock;
    }

    //! Close the underlying socket immediately. Used by the shutdown-time
    //! CNetCleanup sweep; the socket-handler path uses CloseSocketDisconnect.
    void CloseSocket() LOCKS_EXCLUDED(m_sock_mutex)
    {
        LOCK(m_sock_mutex);
        m_sock.reset();
    }

    // Denial-of-service detection/prevention
    // The idea is to detect peers that are behaving
    // badly and disconnect/ban them, but do it in a
    // one-coding-mistake-won't-shatter-the-entire-network
    // way.
    // IMPORTANT:  There should be nothing I can give a
    // node that it will forward on that will make that
    // node's peers drop it. If there is, an attacker
    // can isolate a node and/or try to split the network.
    // Dropping a node for sending stuff that is invalid
    // now but might be valid in a later version is also
    // dangerous, because it can cause a network split
    // between nodes running old code and nodes running
    // new code.
    // static void ClearBanned(); // needed for unit testing
    // static bool IsBanned(CNetAddr ip);
    bool Misbehaving(int howmuch); // 1 == a little, 100 == a lot

    int GetMisbehavior() const;

    // Thread-safe accessors for addrLocal. See the comment on the field
    // above for the locking rationale.
    CService GetAddrLocal() const LOCKS_EXCLUDED(cs_addrLocal);
    void SetAddrLocal(const CService& addrLocalIn) LOCKS_EXCLUDED(cs_addrLocal);

    // The peer's subversion string, from its version message, copied out under
    // m_subver_mutex. See the comment at nVersion.
    std::string GetSubVer() const LOCKS_EXCLUDED(m_subver_mutex);
    void SetSubVer(const std::string& subver) LOCKS_EXCLUDED(m_subver_mutex);

    void copyStats(CNodeStats &stats);

	// Network stats
    static void RecordBytesRecv(uint64_t bytes);
    static void RecordBytesSent(uint64_t bytes);

    static uint64_t GetTotalBytesRecv();
    static uint64_t GetTotalBytesSent();

};

// Sends what is queued for the peer, as far as its socket takes it. Gives the bytes it moved and whether more
// is left to send.
//
// Declared after CNode because the lock expression of its annotation needs the
// complete CNode type. CNode::EndMessage(), which calls it, is defined below so
// that the call is checked against the annotation.
std::pair<size_t, bool> SocketSendData(CNode *pnode) EXCLUSIVE_LOCKS_REQUIRED(pnode->cs_vSend);

inline void CNode::EndMessage()
{
    if (ssSend.size() == 0)
        return;

    // Set the size
    unsigned int nSize = ssSend.size() - CMessageHeader::HEADER_SIZE;
    memcpy((char*)&ssSend[CMessageHeader::MESSAGE_SIZE_OFFSET], &nSize, sizeof(nSize));

    // Set the checksum
    uint256 hash = Hash(Span{ssSend}.subspan(CMessageHeader::HEADER_SIZE));
    unsigned int nChecksum = 0;
    memcpy(&nChecksum, &hash, sizeof(nChecksum));
    // Invariant: a non-empty ssSend starts with the header BeginMessage()
    // wrote. Guards against a change that ends a message BeginMessage() did
    // not begin.
    assert(ssSend.size () >= CMessageHeader::CHECKSUM_OFFSET + sizeof(nChecksum)); // LINT-OK-ASSERT: moved unchanged from the class body; an EndMessage() without its BeginMessage() is a programming error
    memcpy((char*)&ssSend[CMessageHeader::CHECKSUM_OFFSET], &nChecksum, sizeof(nChecksum));

    LogPrint(BCLog::LogFlags::NOISY, "(%d bytes)", nSize);

    // Copy the message before queueing it, so that a failed allocation
    // leaves the queue as it was rather than holding an empty message
    // (PushMessage() aborts the message and rethrows).
    SerializeData data(ssSend.begin(), ssSend.end());
    std::deque<SerializeData>::iterator it = vSendMsg.insert(vSendMsg.end(), std::move(data));
    ssSend.clear();
    nSendSize += it->size();

    // If write queue empty, attempt "optimistic write"
    if (it == vSendMsg.begin())
        SocketSendData(this);
}

//! Interface for message-processing callbacks driven by the connection manager
//! (issue #2558 PR 8a). PeerManagerImpl implements it; CConnman drives it via
//! Options::m_msgproc in PR 8c. Kept minimal -- just the per-node message pump
//! that ThreadMessageHandler needs.
class NetEventsInterface
{
public:
    //! Process the next message from pfrom's receive queue. Returns false if the
    //! node should be disconnected.
    virtual bool ProcessMessages(CNode* pfrom) EXCLUSIVE_LOCKS_REQUIRED(pfrom->cs_vRecvMsg) = 0;

    //! Send queued messages / generate periodic ones for pto.
    virtual bool SendMessages(CNode* pto, bool fSendTrickle) = 0;

protected:
    //! Instances are owned and deleted through the concrete type (PeerManager),
    //! never through this interface.
    ~NetEventsInterface() = default;
};

//! Connection manager (issue #2558). Owns the connection list (m_nodes /
//! m_nodes_mutex), the address manager, and the net worker threads, and takes
//! over StartNode/StopNode -- now thin thread-entry forwarders -- via
//! Start()/Interrupt()/Stop(). The node-access API (GetNodeCount/GetNodeStats/
//! ForEachNode/DisconnectNode/...) operates over m_nodes under m_nodes_mutex, so
//! external callers never touch the connection list directly.
class CConnman
{
public:
    struct Options
    {
        int nMaxConnections = 0;
        int nMaxOutbound = 0;
        //! Message processor the connection manager drives (issue #2558 PR 8c).
        //! Set to g_peerman in AppInit2; null in contexts that never pump
        //! messages (e.g. the test fixture).
        NetEventsInterface* m_msgproc = nullptr;
    };

    CConnman(uint64_t seed0, uint64_t seed1, bool network_active = true);
    ~CConnman();

    void Init(const Options& opts) { m_options = opts; }
    bool Start();

    //! The message processor (NetEventsInterface) the net threads drive, or
    //! null if none is configured (issue #2558 PR 8c).
    NetEventsInterface* GetMessageProcessor() const { return m_options.m_msgproc; }

    //! Node-access API (issue #2558). Read-only views over the connection set so
    //! external callers never touch the connection list directly. Each method
    //! takes m_nodes_mutex internally.
    enum NumConnections {
        CONNECTIONS_NONE = 0,
        CONNECTIONS_IN   = (1U << 0),
        CONNECTIONS_OUT  = (1U << 1),
        CONNECTIONS_ALL  = (CONNECTIONS_IN | CONNECTIONS_OUT),
    };
    size_t GetNodeCount(NumConnections flags) const;
    void GetNodeStats(std::vector<CNodeStats>& vstats) const;

    //! Invoke func for every current node under m_nodes_mutex (issue #2558 PR 9b).
    //! Iterates all connected nodes (no fDisconnect filter), matching the
    //! direct m_nodes loops it replaces.
    //!
    //! LOCK RULE (#3400): callers announce transactions while holding
    //! cs_wallet, with or without cs_main (cs_wallet -> m_nodes_mutex ->
    //! cs_inventory). That is safe only while no thread that holds
    //! m_nodes_mutex waits for cs_wallet, either directly or on a lock whose
    //! holder is waiting for it. So func must not:
    //!
    //!   - take cs_wallet, directly or through anything it calls, signal
    //!     handlers included; or
    //!   - take a peer's cs_vSend (PushMessage and the Push* helpers built on
    //!     it). cs_vSend is not a leaf: ThreadMessageHandler holds it, with
    //!     cs_main, across SendMessages, whose wallet lookup takes cs_wallet.
    //!     A callback here waiting for that cs_vSend would close
    //!     cs_wallet -> m_nodes_mutex -> cs_vSend -> cs_wallet with any thread
    //!     relaying under cs_wallet, although no one thread holds two of them.
    //!     Push messages through ForEachNodeUnderLock instead.
    //!
    //! cs_inventory (PushInventory) is a leaf, so RelayInventory is safe under
    //! cs_wallet from any caller. Keep these properties rather than
    //! enumerating callers.
    void ForEachNode(const std::function<void(CNode*)>& func) const;

    //! Flag the matching node(s) for disconnection (issue #2558 PR 9b; moved
    //! off CNode's static helpers). Each takes m_nodes_mutex internally.
    bool DisconnectNode(const std::string& strNode);
    bool DisconnectNode(const CSubNet& subnet);
    bool DisconnectNode(const CNetAddr& addr);
    bool DisconnectNode(NodeId id);

    //! Open an outbound connection (reusing an existing one if already connected)
    //! and register the new CNode in m_nodes (issue #2558; was a net.cpp free
    //! function). Public because the addnode "onetry" RPC dials directly; the
    //! internal outbound machinery goes through OpenNetworkConnection. Returns a
    //! shared_ptr so the caller keeps the node alive while it finishes wiring it
    //! up, even if the reaper races to disconnect it (issue #3066).
    //! fOneShot is fixed on the node at construction, before it is published.
    std::shared_ptr<CNode> ConnectNode(CAddress addrConnect, const char* strDest = nullptr, bool fOneShot = false);

    //! Persistent added-node ("addnode add/remove/getaddednodeinfo") list
    //! (issue #2558 PR 9b2). Backed by the still-global vAddedNodes. AddNode
    //! returns false if already present; RemoveAddedNode false if not present.
    bool AddNode(const std::string& strNode);
    bool RemoveAddedNode(const std::string& strNode);
    std::vector<std::string> GetAddedNodes() const;

    //! Like ForEachNode, but for callers that already hold cs_main and whose
    //! callback reads cs_main-guarded state (issue #2558 PR 9c). Takes m_nodes_mutex
    //! internally, preserving the canonical cs_main -> m_nodes_mutex order.
    //!
    //! The only way to reach a peer's cs_vSend from a fan-out (ForEachNode's
    //! lock rule). The caller's cs_main excludes the message handler, which
    //! needs cs_main before it holds cs_vSend across SendMessages, so the
    //! callback cannot wait on a cs_vSend whose holder waits for cs_wallet.
    //! func must still not take cs_wallet.
    void ForEachNodeUnderLock(const std::function<void(CNode*)>& func) const EXCLUSIVE_LOCKS_REQUIRED(cs_main);

    //! Relay an inventory item to every node (issue #2558 PR 9c; replaces the
    //! free RelayInventory shim). When min_proto_version is set, only peers
    //! whose negotiated protocol version is at least that value are told --
    //! used for object types older peers cannot handle (e.g. MSG_PSGT, #2910).
    void RelayInventory(const CInv& inv, int min_proto_version = 0);

    //! Relay an address to a deterministic, limited subset of nodes (issue #2558
    //! PR 9c; moved from net_processing's ADDR handler).
    void RelayAddress(const CAddress& addr, bool fReachable);

    //! Self-connection check (issue #3067; replaces the single process-global
    //! nonce that was racy across simultaneous outbound handshakes). Returns
    //! false if `nonce` matches the nonce one of our own still-handshaking
    //! outbound connections sent -- i.e. the peer echoing it is ourselves --
    //! and true otherwise. Takes m_nodes_mutex internally.
    bool CheckIncomingNonce(uint64_t nonce) const;

    //! The address a peer last reported seeing us at (issue #2558 PR 9d; moved
    //! off the net global). Surfaced by the getinfo RPCs.
    CAddress GetAddrSeenByPeer() const;
    void SetAddrSeenByPeer(const CAddress& addr);

    //! Shared cache of the GETBLOCKS locator (issue #2558 PR 9d2; was a net.cpp
    //! global). Building a locator scans the chain, so the last one is reused
    //! when the same begin index is requested again. Returns a COPY: the cache
    //! is shared and updated under m_getblocks_cs, so a returned reference could
    //! dangle if another thread reassigned it mid-serialization.
    CBlockLocator GetBlockLocator(const CBlockIndex* pindexBegin);

    //! Whether UPnP port mapping is enabled (issue #2558 PR 9d3; was the net
    //! global fUseUPnP). Set from -upnp at startup and toggled at runtime by the
    //! Qt options dialog; read by the UPnP thread, so it is atomic.
    bool GetUseUPnP() const { return m_use_upnp; }
    void SetUseUPnP(bool use_upnp) { m_use_upnp = use_upnp; }

    //! The address manager, now owned by CConnman (issue #2558 PR 9d4; was the
    //! net global addrman). Loaded from / dumped to peers.dat around the net
    //! threads' lifetime.
    AddrMan& GetAddrMan() { return m_addrman; }

    void Interrupt();
    void Stop();

private:
    AddrMan m_addrman;
    //! Upstream feeds these to GetDeterministicRandomizer, which this port does
    //! not have yet. Retained so the seeds the caller already computes stay
    //! available to that when it lands, rather than being re-plumbed then.
    [[maybe_unused]] const uint64_t nSeed0, nSeed1;
    std::atomic<bool> fNetworkActive;
    Options m_options;

    //! Held for the whole of Start() and Stop(). Start() runs on its own thread
    //! (StartNode), so without it a shutdown that begins while Start() is still
    //! launching the net threads reads m_net_threads as Start() writes it, and a
    //! Start() that runs after Stop() launches threads nothing joins.
    Mutex m_start_stop_mutex;
    //! Set by Stop(). Start() checks this rather than ShutdownInProgress(),
    //! which it resets.
    bool m_stopped GUARDED_BY(m_start_stop_mutex){false};
    std::vector<std::thread> m_net_threads GUARDED_BY(m_start_stop_mutex);

    //! The connection list, owned by CConnman (issue #2558). Replaces the former
    //! file-global vNodes/cs_vNodes. RecursiveMutex is REQUIRED, not stylistic:
    //! DisconnectNode(const std::string&) holds m_nodes_mutex and then calls
    //! FindNode(), which re-acquires it -- a self-re-entry that self-deadlocks on a
    //! non-recursive Mutex. A future "modernize to Mutex" cleanup must first remove
    //! that re-entry (e.g. a FindNode_Unlocked helper). The lock occupies the exact
    //! graph slot the old cs_vNodes held: a leaf among the net locks (after cs_main,
    //! before the per-CNode cs_vSend/cs_vRecvMsg/cs_inventory leaves).
    mutable RecursiveMutex m_nodes_mutex;
    //! Connections are owned via shared_ptr (issue #3066): m_nodes holds the sole
    //! persistent owning reference, transient snapshots and the ConnectNode return
    //! value are shared_ptr copies, and the reaper deletes a node once it has been
    //! moved out of m_nodes and no other reference remains (use_count() == 1). This
    //! retires the manual AddRef/Release refcount and the explicit `delete pnode`.
    std::vector<std::shared_ptr<CNode>> m_nodes GUARDED_BY(m_nodes_mutex);

    //! The address a peer reports seeing us at (issue #2558 PR 9d). CAddress
    //! copy is not atomic, hence the mutex.
    mutable CCriticalSection m_addr_seen_by_peer_cs;
    CAddress m_addr_seen_by_peer GUARDED_BY(m_addr_seen_by_peer_cs) = CAddress(LookupNumeric("0.0.0.0", 0), nLocalServices);

    //! GETBLOCKS locator cache (issue #2558 PR 9d2). unique_ptr so net.h needs
    //! only a forward declaration of CBlockLocator (its full definition lives in
    //! primitives/block.h, which net.h need not include). Guarded because PushGetBlocks runs
    //! on the message-handler thread and from cs_main-holding callers.
    CCriticalSection m_getblocks_cs;
    const CBlockIndex* m_getblocks_pindex_begin GUARDED_BY(m_getblocks_cs) = nullptr;
    std::unique_ptr<CBlockLocator> m_getblocks_locator GUARDED_BY(m_getblocks_cs);

    //! UPnP-enabled flag (issue #2558 PR 9d3). Atomic: read by the UPnP thread,
    //! written from init (startup) and the Qt options dialog (runtime toggle).
    std::atomic<bool> m_use_upnp{false};

    //! Connection lookups (issue #2558; were net.cpp file-static FindNode). All
    //! callers are internal (ConnectNode / OpenNetworkConnection / DisconnectNode),
    //! so these stay private. Each takes m_nodes_mutex internally; the call from
    //! DisconnectNode(string) -- which already holds it -- is the recursive
    //! re-entry that requires m_nodes_mutex to be a RecursiveMutex.
    CNode* FindNode(const CNetAddr& ip);
    CNode* FindNode(const std::string& addrName);
    CNode* FindNode(const CService& addr);

    //! Drive an outbound dial (issue #2558; was a net.cpp free function). Internal
    //! only -- the outbound-connection threads call it; the RPC dials via the
    //! public ConnectNode.
    bool OpenNetworkConnection(const CAddress& addrConnect, CSemaphoreGrant* grantOutbound = nullptr, const char* strDest = nullptr, bool fOneShot = false);

    //! Service the pending one-shot (-seednode / addnode oneshot) queue (issue
    //! #2558; was a net.cpp file-static). Member because it dials via
    //! OpenNetworkConnection; called from ThreadOpenConnections2.
    void ProcessOneShot();

    //! Net worker-thread bodies (issue #2558). Now CConnman members so they touch
    //! m_nodes / m_nodes_mutex directly; launched from Start() as std::thread
    //! members bound to `this`. The wrapper form (RenameThread + try/catch) calls
    //! the ...2 worker form. ThreadDNSAddressSeed / ThreadMapPort / ThreadDumpAddress
    //! never touch the node list and remain free functions.
    void ThreadSocketHandler();
    void ThreadSocketHandler2();
    void ThreadOpenConnections();
    void ThreadOpenConnections2();
    void ThreadOpenAddedConnections();
    void ThreadOpenAddedConnections2();
    void ThreadMessageHandler();
    void ThreadMessageHandler2();
};

extern std::unique_ptr<CConnman> g_connman;

class CTransaction;


#endif
