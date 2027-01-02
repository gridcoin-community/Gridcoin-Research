// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/qmlprovider.h>

#include <qt/quick/aboutinfo.h>
#include <qt/quick/addressbookadapter.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/psgtpooladapter.h>
#include <qt/quick/psgtworkbench.h>
#include <qt/quick/pollsadapter.h>
#include <qt/quick/pollsubmitter.h>
#include <qt/quick/debuginfo.h>
#include <qt/quick/diagnosticsadapter.h>
#include <qt/quick/networkadapter.h>
#include <qt/quick/recenttransactions.h>
#include <qt/quick/researchersetup.h>
#include <qt/quick/researchersummary.h>
#include <qt/quick/securityadapter.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/settingsadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/splashadapter.h>
#include <qt/quick/transactionhistory.h>
#include <qt/quick/votingsummary.h>
#include <qt/quick/walletbackup.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/quick/walletsummary.h>

#include <atomic>

namespace {
//! The next provider's marker; each provider takes one.
std::atomic<int> g_next_marker{1001};
//! The installed provider (GUI thread only).
QmlProvider* g_installed = nullptr;
} // namespace

QmlProvider::QmlProvider(GuiFrontEnd& frontend)
    : m_marker(g_next_marker++),
      m_shell(std::make_unique<ShellAdapter>(frontend, m_marker)),
      m_splash(std::make_unique<SplashAdapter>(m_marker))
{
    // The status adapters are built here, in the body, so one can take
    // another that is declared after it: the clipboard comes first.
    m_clipboard = std::make_unique<Clipboard>(m_marker);
    m_client_status = std::make_unique<ClientStatus>(m_marker);
    m_wallet_summary = std::make_unique<WalletSummary>(m_marker, *m_clipboard);
    m_researcher_summary = std::make_unique<ResearcherSummary>(m_marker);
    m_recent_transactions = std::make_unique<RecentTransactions>(m_marker);
    m_transaction_history = std::make_unique<TransactionHistory>(m_marker);
    m_voting_summary = std::make_unique<VotingSummary>(m_marker);
    m_polls = std::make_unique<PollsAdapter>(m_marker);
    m_about_info = std::make_unique<AboutInfo>(m_marker);
    // The wallet-operation gate keeps a reference to the prompt latch, which
    // `SecurityAdapter`'s passphrase prompts take too, so the latch comes
    // first.
    m_wallet_prompt_latch = std::make_unique<WalletPromptLatch>();
    m_wallet_ops = std::make_unique<WalletOpGate>(m_marker, *m_wallet_prompt_latch);
    m_poll_actions = std::make_unique<PollSubmitter>(m_marker, *m_wallet_ops);
    m_send_adapter = std::make_unique<SendAdapter>(m_marker, *m_wallet_ops);
    m_settings = std::make_unique<SettingsAdapter>(m_marker, *m_shell, *m_wallet_ops);
    m_security = std::make_unique<SecurityAdapter>(m_marker, frontend, *m_shell);
    m_researcher_setup = std::make_unique<ResearcherSetup>(m_marker, *m_shell);
    m_psgt_workbench = std::make_unique<PsgtWorkbench>(m_marker, *m_wallet_ops, *m_clipboard);
    m_network = std::make_unique<NetworkAdapter>(m_marker);
    m_debug_info = std::make_unique<DebugInfo>(m_marker, *m_shell);
    m_diagnostics = std::make_unique<Diagnostics>(m_marker);
    m_wallet_backup = std::make_unique<WalletBackup>(m_marker, *m_shell, *m_wallet_ops);
    m_address_book = std::make_unique<AddressBookAdapter>(m_marker, *m_wallet_ops);
    m_psgt_pool = std::make_unique<PsgtPool>(m_marker, *m_wallet_ops, *m_psgt_workbench);
}

QmlProvider::~QmlProvider()
{
    if (installed() == this) install(nullptr);
}

void QmlProvider::install(QmlProvider* provider)
{
    g_installed = provider;
}

QmlProvider* QmlProvider::installed()
{
    return g_installed;
}

ShellAdapter& QmlProvider::shell()
{
    return *m_shell;
}

SplashAdapter& QmlProvider::splash()
{
    return *m_splash;
}

ClientStatus& QmlProvider::clientStatus()
{
    return *m_client_status;
}

WalletSummary& QmlProvider::walletSummary()
{
    return *m_wallet_summary;
}

ResearcherSummary& QmlProvider::researcherSummary()
{
    return *m_researcher_summary;
}

RecentTransactions& QmlProvider::recentTransactions()
{
    return *m_recent_transactions;
}

TransactionHistory& QmlProvider::transactionHistory()
{
    return *m_transaction_history;
}

VotingSummary& QmlProvider::votingSummary()
{
    return *m_voting_summary;
}

PollsAdapter& QmlProvider::polls()
{
    return *m_polls;
}

AboutInfo& QmlProvider::aboutInfo()
{
    return *m_about_info;
}

Clipboard& QmlProvider::clipboard()
{
    return *m_clipboard;
}

WalletPromptLatch& QmlProvider::walletPromptLatch()
{
    return *m_wallet_prompt_latch;
}

WalletOpGate& QmlProvider::walletOps()
{
    return *m_wallet_ops;
}

PollSubmitter& QmlProvider::pollActions()
{
    return *m_poll_actions;
}

SendAdapter& QmlProvider::sendAdapter()
{
    return *m_send_adapter;
}

SettingsAdapter& QmlProvider::settings()
{
    return *m_settings;
}

SecurityAdapter& QmlProvider::security()
{
    return *m_security;
}

PsgtWorkbench& QmlProvider::psgtWorkbench()
{
    return *m_psgt_workbench;
}

ResearcherSetup& QmlProvider::researcherSetup()
{
    return *m_researcher_setup;
}

NetworkAdapter& QmlProvider::network()
{
    return *m_network;
}

DebugInfo& QmlProvider::debugInfo()
{
    return *m_debug_info;
}

Diagnostics& QmlProvider::diagnostics()
{
    return *m_diagnostics;
}

WalletBackup& QmlProvider::walletBackup()
{
    return *m_wallet_backup;
}

AddressBookAdapter& QmlProvider::addressBook()
{
    return *m_address_book;
}

PsgtPool& QmlProvider::psgtPool()
{
    return *m_psgt_pool;
}

int QmlProvider::marker() const
{
    return m_marker;
}
