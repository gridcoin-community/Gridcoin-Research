// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_QMLPROVIDER_H
#define BITCOIN_QT_QUICK_QMLPROVIDER_H

#include <memory>

class AboutInfo;
class AddressBookAdapter;
class ClientStatus;
class Clipboard;
class DebugInfo;
class Diagnostics;
class GuiFrontEnd;
class PsgtPool;
class PsgtWorkbench;
class PollsAdapter;
class PollSubmitter;
class NetworkAdapter;
class RecentTransactions;
class ResearcherSetup;
class ResearcherSummary;
class SecurityAdapter;
class SendAdapter;
class SettingsAdapter;
class ShellAdapter;
class SplashAdapter;
class TransactionHistory;
class VotingSummary;
class WalletBackup;
class WalletOpGate;
class WalletPromptLatch;
class WalletSummary;

//! The process-wide provider of the module's singletons. It owns them, so they
//! outlive any engine; the singletons' create() functions hand QML the
//! installed provider's instances with C++ ownership.
class QmlProvider
{
public:
    //! Builds the singletons. Each provider has its own marker, so a test can
    //! tell which provider a QML expression reached.
    explicit QmlProvider(GuiFrontEnd& frontend);
    //! Uninstalls itself if it is the installed provider.
    ~QmlProvider();
    QmlProvider(const QmlProvider&) = delete;
    QmlProvider& operator=(const QmlProvider&) = delete;

    //! Makes `provider` the one the singletons' create() functions use; null
    //! uninstalls. GUI thread only.
    static void install(QmlProvider* provider);
    //! The installed provider, or null.
    static QmlProvider* installed();

    ShellAdapter& shell();
    SplashAdapter& splash();
    ClientStatus& clientStatus();
    WalletSummary& walletSummary();
    ResearcherSummary& researcherSummary();
    RecentTransactions& recentTransactions();
    TransactionHistory& transactionHistory();
    VotingSummary& votingSummary();
    PollsAdapter& polls();
    AboutInfo& aboutInfo();
    Clipboard& clipboard();
    WalletPromptLatch& walletPromptLatch();
    WalletOpGate& walletOps();
    PollSubmitter& pollActions();
    SendAdapter& sendAdapter();
    SettingsAdapter& settings();
    SecurityAdapter& security();
    PsgtWorkbench& psgtWorkbench();
    ResearcherSetup& researcherSetup();
    WalletBackup& walletBackup();
    NetworkAdapter& network();
    DebugInfo& debugInfo();
    Diagnostics& diagnostics();
    AddressBookAdapter& addressBook();
    PsgtPool& psgtPool();
    int marker() const;

private:
    int m_marker;
    std::unique_ptr<ShellAdapter> m_shell;
    std::unique_ptr<SplashAdapter> m_splash;
    std::unique_ptr<ClientStatus> m_client_status;
    std::unique_ptr<WalletSummary> m_wallet_summary;
    std::unique_ptr<ResearcherSummary> m_researcher_summary;
    std::unique_ptr<RecentTransactions> m_recent_transactions;
    std::unique_ptr<TransactionHistory> m_transaction_history;
    std::unique_ptr<VotingSummary> m_voting_summary;
    std::unique_ptr<PollsAdapter> m_polls;
    std::unique_ptr<AboutInfo> m_about_info;
    std::unique_ptr<Clipboard> m_clipboard;
    std::unique_ptr<WalletPromptLatch> m_wallet_prompt_latch;
    std::unique_ptr<WalletOpGate> m_wallet_ops;
    std::unique_ptr<PollSubmitter> m_poll_actions;
    std::unique_ptr<SendAdapter> m_send_adapter;
    std::unique_ptr<SettingsAdapter> m_settings;
    std::unique_ptr<SecurityAdapter> m_security;
    std::unique_ptr<PsgtWorkbench> m_psgt_workbench;
    std::unique_ptr<ResearcherSetup> m_researcher_setup;
    std::unique_ptr<WalletBackup> m_wallet_backup;
    std::unique_ptr<NetworkAdapter> m_network;
    std::unique_ptr<DebugInfo> m_debug_info;
    std::unique_ptr<Diagnostics> m_diagnostics;
    std::unique_ptr<AddressBookAdapter> m_address_book;
    std::unique_ptr<PsgtPool> m_psgt_pool;
};

#endif // BITCOIN_QT_QUICK_QMLPROVIDER_H
