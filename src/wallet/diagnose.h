// Copyright (c) 2014-2022 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_WALLET_DIAGNOSE_H
#define GRIDCOIN_WALLET_DIAGNOSE_H

#include "gridcoin/beacon.h"
#include "gridcoin/boinc.h"
#include "gridcoin/researcher.h"
#include "gridcoin/staking/difficulty.h"
#include "gridcoin/upgrade.h"
#include "net.h"
#include "util.h"
#include <atomic>
#include <boost/array.hpp>
#include <boost/asio.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/asio/system_timer.hpp>
#include <boost/bind/bind.hpp>
#include <boost/date_time/posix_time/posix_time.hpp>
#include <iomanip>
#include <numeric>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern std::atomic<int64_t> g_nTimeBestReceived;
extern std::unique_ptr<GRC::Upgrade> g_UpdateChecker;

class Researcher;
/**
 * This class monitors the tests, upon construction, it will register the test
 * upon destructor, it will mark the test complete
 * if all tests are complete, it will clean the map
 */

namespace DiagnoseLib {

//! Substitute a diagnostic template's positional placeholders the way
//! QString::arg() does, for walletdiagnose and the Diagnostics dialog alike:
//! each argument, in order, replaces every occurrence of the lowest-numbered
//! "%N" marker still present in the string. A marker is the whole number after
//! the '%', so %10 is not an occurrence of %1. Arguments beyond the markers are
//! dropped, and an argument is copied as it is. The diagnostic templates only
//! ever use "%1" with numeric arguments; an argument that itself contained "%N"
//! could be rescanned by a later argument (QString::arg tracks already-filled
//! positions), but no diagnostic produces such an argument.
std::string ArgSubstitute(std::string text, const std::vector<std::string>& args);

/**
 * This is the base class for all diagnostics than can be run
 * m_results: an enum to indicate warning, failed, or passed test
 * Note: Each derived class must declare its unique name using the member m_test_name,
 * the m_test_name will be used to check the test status
 */
class Diagnose
{
public:
    static bool m_researcher_mode;
    static bool m_hasEligibleProjects;
    static bool m_hasPoolProjects;
    static bool m_configured_for_noncruncher_mode;

    //! Held over one whole diagnostic run by both of its callers, walletdiagnose
    //! and the Diagnostics dialog's Node::runDiagnostics(): the tests'
    //! construction, every runCheck(), setResearcherModel() and the tests'
    //! destruction. The tests register in one static map, read each other
    //! through it and share the static mode flags and io_context, so two runs
    //! must not overlap. Taken before cs_main and cs_wallet: walletdiagnose
    //! takes cs_main under it for its state phase, and the checks take both
    //! themselves.
    static Mutex cs_diagnose_run;

    enum diagnoseResults { PASS,
                           WARNING,
                           FAIL,
                           NONE };
    enum TestNames {
        CheckConnectionCount, // This must remain first, because other tests depend on it.
        CheckOutboundConnectionCount,
        VerifyWalletIsSynced,
        CheckClientVersion,
        VerifyBoincPath,
        VerifyCPIDHasRAC,
        VerifyCPIDIsActive,
        VerifyCPIDValid,
        VerifyClock,
        VerifyTCPPort,
        CheckDifficulty,
        CheckETTS,
        TestSize // add any new test before this entry
    };

    /**
     * Which phase of a run a test belongs to. A run first runs the tests that
     * read no chain or researcher state (connection counts, client version,
     * clock, TCP port), some of which wait on the network, and then
     * setResearcherModel() and the tests for which this returns true, which
     * read the sync state, the BOINC files, the researcher, its beacon, the
     * difficulty or the stake estimate. walletdiagnose runs that second phase
     * under one cs_main hold. Both callers use this, so they cannot drift apart.
     */
    static bool RunsUnderCsMain(TestNames test)
    {
        switch (test) {
        case VerifyWalletIsSynced:
        case VerifyBoincPath:
        case VerifyCPIDHasRAC:
        case VerifyCPIDIsActive:
        case VerifyCPIDValid:
        case CheckDifficulty:
        case CheckETTS:
            return true;
        case CheckConnectionCount:
        case CheckOutboundConnectionCount:
        case CheckClientVersion:
        case VerifyClock:
        case VerifyTCPPort:
        case TestSize:
            return false;
        }
        return false;
    }

    explicit Diagnose(TestNames test)
    {
        m_results = NONE;
        m_results_string = "";
        m_test_name = test;

        registerTest(this);
    }

    virtual ~Diagnose()
    {
        LOCK(cs_diagnostictests);
        removeTestFromMap(m_test_name);
    }

    /**
     *  runCheck(): calls the function will run the test
     */
    virtual void runCheck() = 0;

    /**
     * Get the result of test enum name
     */
    virtual TestNames getTestName() { return m_test_name; }

    /**
     * Get the result of test , Fail, Warning, or Pass
     */
    virtual diagnoseResults getResults() { return m_results; }

    /**
     *  Get the string containing a tip for the test being done
     */
    virtual std::string getResultsTip() { return m_results_tip; }

    /**
     * Get the final result string
     */
    virtual std::string getResultsString() { return m_results_string; }

    /**
     * The result can contains arguments using "$1". The functions returns the strings that should replace the argument
     */
    virtual std::vector<std::string> getStringArgs() { return m_results_string_arg; }

    /**
     * The Tip can contains arguments using "$1". The functions returns the strings that should replace the argument
     */
    virtual std::vector<std::string> getTipArgs() { return m_results_tip_arg; }

    /**
     * Register a running test to the map so we can check if it is running or not.
     */
    static void registerTest(Diagnose* test)
    {
        LOCK(cs_diagnostictests);

        m_name_to_test_map[test->m_test_name] = test;

        assert(m_name_to_test_map.size() <= Diagnose::TestSize);
    };

    /**
     * Set the research mode the wallet is running
     */
    static void setResearcherModel()
    {
        GRC::ResearcherPtr researcher = GRC::Researcher::Get();
        bool configured_for_noncruncher_mode = false;
        if (GRC::Researcher::ConfiguredForNoncruncherMode()) {
            configured_for_noncruncher_mode = true;
        }

        m_hasEligibleProjects = researcher->Id().Which() == GRC::MiningId::Kind::CPID;
        m_hasPoolProjects = researcher->Projects().ContainsPool();
        m_researcher_mode = !(configured_for_noncruncher_mode || (!m_hasEligibleProjects && !m_hasPoolProjects));
    }

    /**
     * Get a pointer to the test object if it exists
     * return nullptr if no test available
     */
    static Diagnose* getTest(Diagnose::TestNames test_name)
    {
        LOCK(cs_diagnostictests);
        auto entry = m_name_to_test_map.find(test_name);
        if (entry != m_name_to_test_map.end()) {
            return entry->second;
        } else {
            return nullptr;
        }
    }

    /**
     * remove the test from the global map so it can not be tracked any more
     * make sure to call this function in the destructor of any test
     */
    static void removeTestFromMap(Diagnose::TestNames test_name)
    {
        LOCK(cs_diagnostictests);
        m_name_to_test_map.erase(test_name);
    }

protected:
    diagnoseResults m_results;                                                    //!< contains the final result of the test
    std::string m_results_tip;                                                    //!< A tip string that can be shown to the user in UI or the console
    std::string m_results_string;                                                 //!< The final string that contains description of the result
    std::vector<std::string> m_results_string_arg;                                //!< Some time the m_results_string can contain args to be substituted, like a number or string.
    std::vector<std::string> m_results_tip_arg;                                   //!< the data to be substituted in the tip string, similar to m_results_string_arg
    static CCriticalSection cs_diagnostictests;                                   //!< used to protect the critical sections, for multithreading
    TestNames m_test_name;                                                        //!< This must be defined for derived classes. Each derived class must declare the name of the test and add to the TestNames enum
    static std::unordered_map<Diagnose::TestNames, Diagnose*> m_name_to_test_map; //!< a map to save the test and a pointer to it. Some tests are related and need to access the results of each other.
    static boost::asio::io_context s_ioService;
};

/**
 * Diagnose class to check if wallet is synced and up to date
 */
class VerifyWalletIsSynced : public Diagnose
{
public:
    VerifyWalletIsSynced() : Diagnose {Diagnose::VerifyWalletIsSynced}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        if (g_nTimeBestReceived == 0 && OutOfSyncByAge()) {
            m_results = Diagnose::WARNING;
            m_results_tip = _("Your wallet is still in initial sync. If this is a sync from the beginning (genesis), the "
                              "sync process can take from 2 to 4 hours, or longer on a slow computer. If you have synced "
                              "your wallet before but you just started the wallet up, then wait a few more minutes and "
                              "retry the diagnostics again.");
        } else if (g_nTimeBestReceived > 0 && OutOfSyncByAge()) {
            m_results = Diagnose::FAIL;
            m_results_tip = _("Your wallet is out of sync with the network but was in sync before. If this fails there is "
                              "likely a severe problem that is preventing the wallet from syncing. If the lack of sync "
                              "is due to network connection issues, you will see failures on the network connection "
                              "test(s). If the network connections pass, but your wallet fails this test, and continues to "
                              "fail this test on repeated attempts with a few minutes in between, this could indicate a "
                              "more serious issue. In that case you should check the debug log to see if it sheds light "
                              "on the cause for no sync.");
        } else {
            m_results = Diagnose::PASS;
            m_results_tip = "";
        }
        m_results_string = "";
    }
    ~VerifyWalletIsSynced()
    {
    }
};

/**
 * Diagnose class to check the number of outbound connections to nodes
 */
class CheckOutboundConnectionCount : public Diagnose
{
public:
    CheckOutboundConnectionCount() : Diagnose {Diagnose::CheckOutboundConnectionCount}
    {
    }

    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // Outbound peer count via the CConnman node-access API (issue #2558
        // PR 9a); GetNodeCount(CONNECTIONS_OUT) counts the non-inbound nodes.
        int outbound_connections = g_connman
            ? (int)g_connman->GetNodeCount(CConnman::CONNECTIONS_OUT) : 0;

        if (outbound_connections < 1) {
            m_results_tip = _("Your outbound connection count is critically low. Please check your the config file and "
                              "ensure your addnode entries are up-to-date. If you recently started the wallet, you may "
                              "want to wait another few minutes for connections to build up and then test again. Please see "
                              "https://gridcoin.us/wiki/config-file.html and https://addnodes.cycy.me/.");
            m_results_string = _("Failed: Count = %1");
            m_results = Diagnose::FAIL;

            std::string ss = ToString(outbound_connections);
            m_results_string_arg.push_back(ss);

        } else if (outbound_connections < 3) {
            m_results_tip = _("Your outbound connection count is low. Please check your the config file and "
                              "ensure your addnode entries are up-to-date. If you recently started the wallet, you may "
                              "want to wait another few minutes for connections to build up and then test again. Please see "
                              "https://gridcoin.us/wiki/config-file.html and https://addnodes.cycy.me/.");
            m_results = Diagnose::WARNING;
        } else {
            m_results_tip = "";
            m_results_string = _("Passed: Count = %1");
            std::string ss = ToString(outbound_connections);
            m_results_string_arg.push_back(ss);
            m_results = Diagnose::PASS;
        }
    }
};

/**
 * Diagnose class to check total number of connections
 */
class CheckConnectionCount : public Diagnose
{
public:
    CheckConnectionCount() : Diagnose {Diagnose::CheckConnectionCount}, m_connections(0)
    {
    }

    size_t getConnectionsNum() { return m_connections; }

    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // Total peer count via the CConnman node-access API (issue #2558 PR 9a).
        m_connections = g_connman ? g_connman->GetNodeCount(CConnman::CONNECTIONS_ALL) : 0;

        size_t minimum_connections_to_stake = OnTestnet() ? 1 : 3;
        std::string s_connections = ToString(m_connections);

        if (m_connections <= 7 && m_connections >= minimum_connections_to_stake) {
            m_results_tip = _("Please check your network and also check the config file and ensure your addnode entries "
                              "are up-to-date. If you recently started the wallet, you may want to wait another few "
                              "minutes for connections to build up and test again. Please see "
                              "https://gridcoin.us/wiki/config-file.html and https://addnodes.cycy.me/.");
            m_results = Diagnose::WARNING;
            m_results_string = _("Warning: Count = %1 (Pass = 8+)");
            m_results_string_arg.push_back(s_connections);
        } else if (m_connections >= 8) {
            m_results_tip = "";
            m_results_string = _("Passed: Count = %1");
            m_results_string_arg.push_back(s_connections);
            m_results = Diagnose::PASS;

        } else {
            m_results_tip = _("You will not be able to stake because you have less than %1 connection(s). Please check "
                              "your network and also check the config file and ensure your addnode entries are up-to-date. "
                              "If you recently started the wallet, you may want to wait another few minutes for connections "
                              "to build up and then test again. Please see https://gridcoin.us/wiki/config-file.html and "
                              "https://addnodes.cycy.me/.");
            m_results = Diagnose::FAIL;
            m_results_string = _("Warning: Count = %1");
            m_results_string_arg.push_back(s_connections);
            m_results_tip_arg.push_back(ToString(minimum_connections_to_stake));
        }
    }

private:
    size_t m_connections;
};

/**
 * Diagnose class to check clock skew
 */
class VerifyClock : public Diagnose
{
private:
    std::vector<std::string> m_ntp_hosts = {"0.pool.ntp.org" , "1.pool.ntp.org", "2.pool.ntp.org", "3.pool.ntp.org"};
    boost::asio::ip::udp::socket m_udpSocket;
    boost::asio::system_timer m_timer;

    boost::array<unsigned char, 48> m_sendBuf = {0x1b, 0, 0, 0, 0, 0, 0, 0, 0};
    boost::array<unsigned char, 1024> m_recvBuf;
    bool m_startedTesting = false;

    void clkReportResults(const int64_t& time_offset, const bool& timeout_during_check = false);
    void sockRecvHandle(const boost::system::error_code& error, std::size_t bytes_transferred);
    void sockSendToHandle(const boost::system::error_code& error, std::size_t bytes_transferred);
    void timerHandle(const boost::system::error_code& error);
    void connectToNTPHost();

public:
    VerifyClock() : Diagnose {Diagnose::VerifyClock}, m_udpSocket(s_ioService), m_timer(s_ioService)
    {
    }
    ~VerifyClock() {}
    void runCheck()
    {
        // A regtest node has no business contacting outside hosts, and its clock
        // is not compared with anyone's. Reported as not run rather than passed.
        if (Params().IsMockableChain()) {
            m_results = Diagnose::NONE;
            m_results_string = _("Not run on regtest: this check queries public NTP servers.");
            m_results_tip = "";
            return;
        }

        class CheckConnectionCount* CheckConnectionCount_Test =
                static_cast<class CheckConnectionCount*>(getTest(Diagnose::CheckConnectionCount));

        if (CheckConnectionCount_Test && CheckConnectionCount_Test->getConnectionsNum() >= 5) {
            int64_t time_offset = 0;

            {
                LOCK(cs_main);
                time_offset = GetTimeOffset();
            }
            clkReportResults(time_offset);
        } else {
            m_timer.expires_at(std::chrono::system_clock::now() + std::chrono::seconds(10));
            m_timer.async_wait(boost::bind(&VerifyClock::timerHandle, this, boost::asio::placeholders::error));

            connectToNTPHost();

            s_ioService.restart();
            s_ioService.run();
        }
    }
};


/**
 * Diagnose class to check the version of the wallet
 */
class CheckClientVersion : public Diagnose
{
public:
    CheckClientVersion() : Diagnose {Diagnose::CheckClientVersion}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        std::string client_message;
        std::string change_log;
        GRC::Upgrade::UpgradeType upgrade_type {GRC::Upgrade::UpgradeType::Unknown};

        if (g_UpdateChecker->CheckForLatestUpdate(client_message, change_log, upgrade_type, false)
                && client_message.find("mandatory") != std::string::npos) {
            m_results_tip = _("There is a new mandatory version available and you should upgrade as soon as possible to "
                              "ensure your wallet remains in consensus with the network.");
            m_results = Diagnose::FAIL;

        } else if (g_UpdateChecker->CheckForLatestUpdate(client_message, change_log, upgrade_type, false)
                   && client_message.find("mandatory") == std::string::npos) {
            m_results_tip = _("There is a new leisure version available and you should upgrade as soon as practical.");
            m_results = Diagnose::WARNING;
        } else {
            m_results_tip = "";
            m_results = Diagnose::PASS;
        }
    }
};

/**
 * Diagnose class to verify the BOINC path is accessible and the client_state.xml file is readable.
 * Only run if the wallet is in research mode.
 */
class VerifyBoincPath : public Diagnose
{
public:
    VerifyBoincPath() : Diagnose {Diagnose::VerifyBoincPath}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // This test is only applicable if the wallet is in researcher mode.
        if (!m_researcher_mode) {
            m_results_tip = "";
            m_results_string = "";
            m_results = NONE;

            return;
        }

        // This is now similar to ReadClientStateXml in researcher.
        fs::path boincPath = GRC::GetBoincDataDir();
        std::string contents;

        bool access_error = false;

        try {
            contents = GetFileContents(boincPath / "client_state.xml");
        } catch (boost::filesystem::filesystem_error& e) {
            error("%s: %s", __func__, e.what());
            access_error = true;
        }

        // GetFileContents returns "-1" for a file that is missing or cannot be
        // opened, as ReadClientStateXml also tests.
        if (!access_error && contents != "-1") {
            m_results_tip = "";
            m_results_string = "";
            m_results = Diagnose::PASS;
        } else {
            m_results_tip = _("Check that BOINC is installed and that you have the correct path in the config file "
                              "if you installed it to a nonstandard location.");

            m_results_string = "";
            m_results = Diagnose::FAIL;
        }
    }
};

/**
 * Diagnose class to check the validity of the Boinc CPID. Only run if the wallet is in research mode.
 */
class VerifyCPIDValid : public Diagnose
{
public:
    VerifyCPIDValid() : Diagnose {Diagnose::VerifyCPIDValid}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // This test is only applicable if the wallet is in researcher mode.
        if (!m_researcher_mode) {
            m_results_tip = "";
            m_results_string = "";
            m_results = NONE;
            return;
        }

        if (m_hasEligibleProjects) {
            m_results = Diagnose::PASS;
        } else {
            if (g_nTimeBestReceived == 0 && OutOfSyncByAge()) {
                m_results_tip = _("Your wallet is not in sync and has not previously been in sync during this run, please "
                                  "wait for the wallet to sync and retest. If there are other failures preventing the "
                                  "wallet from syncing, please correct those items and retest to see if this test passes.");
                m_results_string = "";
                m_results = Diagnose::WARNING;

            } else {
                m_results_tip = _("Verify (1) that you have BOINC installed correctly, (2) that you have attached at least "
                                  "one whitelisted project, (3) that you advertised your beacon with the same email as you "
                                  "use for your BOINC project(s), and (4) that the CPID on the overview screen matches the "
                                  "CPID when you login to your BOINC project(s) online.");
                m_results_string = "";
                m_results = Diagnose::FAIL;
            }
        }
    }
};

/**
 * Diagnose class to check if the CPID has RAC. Only run if the wallet is in research mode.
 */
class VerifyCPIDHasRAC : public Diagnose
{
public:
    VerifyCPIDHasRAC() : Diagnose {Diagnose::VerifyCPIDHasRAC}
    {
    }

    bool hasActiveBeacon()
    {
        /**
         * find if there is Active beacon
         */

        LOCK(cs_main);

        const GRC::BeaconRegistry& beacons = GRC::GetBeaconRegistry();
        if (const GRC::CpidOption cpid = GRC::Researcher::Get()->Id().TryCpid()) {
            if (const GRC::BeaconOption beacon = beacons.Try(*cpid)) {
                if (!beacon->Expired(GetAdjustedTime())) {
                    return true;
                }
                for (const auto& beacon_ptr : beacons.FindPending(*cpid)) {
                    if (!beacon_ptr->Expired(GetAdjustedTime())) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // This test is only applicable if the wallet is in researcher mode.
        if (!m_researcher_mode) {
            m_results_tip = "";
            m_results_string = "";
            m_results = NONE;
            return;
        }

        if (hasActiveBeacon()) {
            m_results = Diagnose::PASS;
            m_results_tip = "";
            m_results_string = "";

        } else {
            if (g_nTimeBestReceived == 0 && OutOfSyncByAge()) {
                m_results_tip = _("Your wallet is not in sync and has not previously been in sync during this run, please "
                                  "wait for the wallet to sync and retest. If there are other failures preventing the "
                                  "wallet from syncing, please correct those items and retest to see if this test passes.");
                m_results_string = "";
                m_results = Diagnose::WARNING;

            } else {
                m_results_tip = _("Please ensure that you have followed the process to advertise and verify your beacon. "
                                  "You can use the research wizard (the beacon button on the overview screen).");
                m_results_string = "";
                m_results = Diagnose::FAIL;
            }
        }
    }
};

/**
 * Diagnose class to Check that CPID is active. Only run if the wallet is in research mode.
 */
class VerifyCPIDIsActive : public Diagnose
{
public:
    VerifyCPIDIsActive() : Diagnose {Diagnose::VerifyCPIDIsActive}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // This test is only applicable if the wallet is in researcher mode.
        if (!m_researcher_mode) {
            m_results_tip = "";
            m_results_string = "";
            m_results = NONE;
            return;
        }

        if (GRC::Researcher::Get()->HasRAC()) {
            m_results = Diagnose::PASS;
            m_results_tip = "";
            m_results_string = "";

        } else {
            if (g_nTimeBestReceived == 0 && OutOfSyncByAge()) {
                m_results_tip = _("Your wallet is not in sync and has not previously been in sync during this run, please "
                                  "wait for the wallet to sync and retest. If there are other failures preventing the "
                                  "wallet from syncing, please correct those items and retest to see if this test passes.");
                m_results_string = "";
                m_results = Diagnose::WARNING;
            } else {
                m_results_tip = _("Verify that you have actually completed workunits for the projects you have attached and "
                                  "that you have authorized the export of statistics. Please see "
                                  "https://gridcoin.us/guides/whitelist.htm.");
                m_results_string = "";
                m_results = Diagnose::FAIL;
            }
        }
    }
};

/**
 * Diagnose class to verify correct tcp ports are open.
 */
class VerifyTCPPort : public Diagnose
{
private:
    boost::asio::ip::tcp::socket m_tcpSocket;
    const std::string m_host;
    const boost::asio::ip::resolver_base::flags m_resolve_flags;
    void handle_connect(const boost::system::error_code& err);

    void TCPFinished();

public:
    //! \param host The port test site to connect to. Only tests pass anything else.
    //! \param resolve_flags Passed to the resolver. The default is what the plain
    //! resolve() call passes; a test passes numeric_host, which refuses a name
    //! without asking a resolver, to reach the failure path offline.
    explicit VerifyTCPPort(std::string host = "portquiz.net",
                           boost::asio::ip::resolver_base::flags resolve_flags = boost::asio::ip::resolver_base::flags())
        : Diagnose {Diagnose::VerifyTCPPort}, m_tcpSocket(s_ioService), m_host(std::move(host)),
          m_resolve_flags(resolve_flags)
    {
    }
    ~VerifyTCPPort() {}
    void runCheck()
    {
        s_ioService.restart();

        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // As VerifyClock: nothing on regtest should reach an outside host.
        if (Params().IsMockableChain()) {
            m_results = Diagnose::NONE;
            m_results_string = _("Not run on regtest: this check connects to an outside port test site.");
            m_results_tip = "";
            return;
        }

        auto CheckConnectionCount_Test = getTest(Diagnose::CheckConnectionCount);
        if (CheckConnectionCount_Test && CheckConnectionCount_Test->getResults() != Diagnose::NONE
                && CheckConnectionCount_Test->getResults() != Diagnose::FAIL) {
            m_results = Diagnose::PASS;
            return;
        }

        // The error_code overload: a host without working DNS is a failed check,
        // reported the same way as an unreachable site, not an exception out of
        // walletdiagnose or the Diagnostics dialog.
        boost::asio::ip::tcp::resolver resolver(s_ioService);
        boost::system::error_code resolve_error;
        auto resolved = resolver.resolve(m_host, "http", m_resolve_flags, resolve_error);

        if (resolve_error) {
            // The check reports only that the site cannot be reached; the log keeps the cause.
            LogPrintf("WARNING: VerifyTCPPort: cannot resolve %s: %s", m_host, resolve_error.message());
            handle_connect(boost::asio::error::host_unreachable);
            return;
        }

        // FIXME(div72): This whole portion was/is a BLOCKING asynchronous segment, what the hell.
        boost::asio::async_connect(m_tcpSocket, resolved, boost::bind(&VerifyTCPPort::handle_connect, this, boost::asio::placeholders::error));

        s_ioService.run();
    }
};

/**
 * Diagnose class to check if staking difficulty is low.
 */
class CheckDifficulty : public Diagnose
{
public:
    CheckDifficulty() : Diagnose {Diagnose::CheckDifficulty}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        double diff = 0;
        double scale_factor = 1.0;

        {
            LOCK(cs_main);

            scale_factor = OnTestnet() ? 0.1 : 1.0;

            diff = GRC::GetAverageDifficulty(80);
        }

        double fail_diff = scale_factor;
        double warn_diff = scale_factor * 5.0;

        // If g_nTimeBestReceived == 0, the wallet is still in the initial sync process. In that case use the failure
        // standard and just warn, with a different explanation.
        if (g_nTimeBestReceived == 0 && OutOfSyncByAge() && diff < fail_diff) {
            m_results_string = _("Warning: 80 block difficulty is less than %1.");
            std::string ss = ToString(fail_diff);
            m_results_string_arg.push_back(ss);

            m_results_tip = _("Your difficulty is low but your wallet is still in initial sync. Please recheck it later "
                              "to see if this passes.");
            m_results = Diagnose::WARNING;
        }
        // If the wallet has been in sync in the past in this run, then apply the normal standards, whether the wallet is
        // in sync or not right now.
        else if (g_nTimeBestReceived > 0 && diff < fail_diff) {
            m_results_string = _("Failed: 80 block difficulty is less than %1. This wallet is almost certainly forked.");

            std::string ss = ToString(fail_diff);
            m_results_string_arg.push_back(ss);

            m_results_tip = _("Your difficulty is extremely low and your wallet is almost certainly forked. Please ensure "
                              "you are running the latest version and try removing the blockchain database and resyncing "
                              "from genesis using the menu option. (Note this will take 2-4 hours.)");
            m_results = Diagnose::FAIL;
        } else if (g_nTimeBestReceived > 0 && diff < warn_diff) {
            m_results_string = _("Warning: 80 block difficulty is less than %1. This wallet is probably forked.");
            std::string ss = ToString(warn_diff);
            m_results_string_arg.push_back(ss);

            m_results_tip = _("Your difficulty is very low and your wallet is probably forked. Please ensure you are "
                              "running the latest version and try removing the blockchain database and resyncing from "
                              "genesis using the menu option. (Note this will take 2-4 hours.)");
            m_results = Diagnose::WARNING;
        } else {
            m_results_string = _("Passed: 80 block difficulty is %1.");
            std::string ss = ToString(diff);
            m_results_string_arg.push_back(ss);
            m_results = Diagnose::PASS;
        }
    }
};
/**
 * Diagnose class to check ETTS.
 *
 * This is only checked if wallet is in research mode because the purpose is to
 * alert the owner that his stake time is too long and therefore there is a chance
 * of research rewards loss between stakes due to the 180 day limit. This used to return a
 * fail if ETTS > 90.0 but now returns a warning because of the availability of MRC.
 */
class CheckETTS : public Diagnose
{
public:
    CheckETTS() : Diagnose {Diagnose::CheckETTS}
    {
    }
    void runCheck()
    {
        m_results_string_arg.clear();
        m_results_tip_arg.clear();

        // This test is only applicable if the wallet is in researcher mode.
        if (!m_researcher_mode) {
            m_results = Diagnose::NONE;
            return;
        }

        double diff;
        {
            LOCK(cs_main);
            diff = GRC::GetAverageDifficulty(80);
        }

        double ETTS = GRC::GetEstimatedTimetoStake(true, diff) / (24.0 * 60.0 * 60.0);
        std::string rounded_ETTS;

        // round appropriately for display.
        if (ETTS >= 100) {
            rounded_ETTS = RoundToString(ETTS, 0);
        } else if (ETTS >= 10) {
            rounded_ETTS = RoundToString(ETTS, 1);
        } else {
            rounded_ETTS = RoundToString(ETTS, 2);
        }

        if (g_nTimeBestReceived == 0 && OutOfSyncByAge()) {
            m_results_tip = _("Your wallet is not in sync and has not previously been in sync during this run, please "
                              "wait for the wallet to sync and retest. If there are other failures preventing the "
                              "wallet from syncing, please correct those items and retest to see if this test passes.");
            m_results = Diagnose::WARNING;
        } else {
            // ETTS of zero actually means no coins, i.e. infinite.
            if (ETTS == 0.0) {
                m_results_tip = _("You have no balance and will be unable to retrieve your research rewards when solo "
                                  "crunching by staking. You can use MRC to retrieve your rewards, or you should "
                                  "acquire GRC to stake so you can retrieve your research rewards. "
                                  "Please see https://gridcoin.us/guides/boinc-install.htm.");
                m_results_string = _("Warning: ETTS is infinite. No coins to stake - increase balance or use MRC");
                m_results = Diagnose::WARNING;
            } else if (ETTS > 90.0) {
                m_results_tip = _("Your balance is too low given the current network difficulty to stake in a reasonable "
                                  "period of time to retrieve your research rewards when solo crunching. You can use MRC "
                                  " to retrieve your rewards, or you should acquire more GRC to stake more often.");
                m_results_string = _("Warning: ETTS is > 90 days. It will take a very long time to receive your research "
                                     "rewards by staking - increase balance or use MRC");
                m_results = Diagnose::WARNING;
            } else if (ETTS > 45.0 && ETTS <= 90.0) {
                m_results_tip = _("Your balance is low given the current network difficulty to stake in a reasonable "
                                  "period of time to retrieve your research rewards when solo crunching. You should consider "
                                  "acquiring more GRC to stake more often, or else use MRC to retrieve your rewards.");
                m_results_string = _("Warning: 45 days < ETTS = %1 <= 90 days");
                m_results_string_arg.push_back(rounded_ETTS);
                m_results = Diagnose::WARNING;
            } else {
                m_results_string = _("Passed: ETTS = %1 <= 45 days");
                m_results_string_arg.push_back(rounded_ETTS);
                m_results = Diagnose::PASS;
            }
        }
    }
};
}; // namespace DiagnoseLib
#endif
