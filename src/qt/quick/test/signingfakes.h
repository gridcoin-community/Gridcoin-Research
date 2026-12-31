// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_SIGNINGFAKES_H
#define BITCOIN_QT_QUICK_TEST_SIGNINGFAKES_H

#include "addressbookfakes.h"

#include <interfaces/wallet.h>
#include <qt/test/modelfakes.h>

#include <atomic>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! An address-book wallet that also scripts signMessage and verifyMessage, and
//! logs both with their arguments. A signature is refused, as by the wallet,
//! unless the wallet needs no passphrase or its capability is one for signing.
//! Every signMessage writes MARKER as the signature, whatever it returns.
class SigningFakeWallet : public AddressFakeWallet
{
public:
    static constexpr const char* MARKER{"bWFya2VyIHNpZ25hdHVyZQ=="};

    //! One logged call.
    struct MessageCall {
        bool verify{false};
        std::thread::id thread;
        std::string address;
        std::string message;
        std::vector<unsigned char> signature;
        //! The capability in the slot, and the ends logged, when it was made.
        std::optional<CapabilityKind> kind;
        int ends_before{0};
    };

    //! Waited on by both calls, after logging, when set.
    std::atomic<qt_test::FakeLatch*> m_message_latch{nullptr};
    std::atomic<interfaces::MessageSignStatus> m_sign_status{interfaces::MessageSignStatus::OK};
    std::atomic<interfaces::MessageVerifyStatus> m_verify_status{interfaces::MessageVerifyStatus::OK};
    //! The calls that have returned or thrown.
    std::atomic<int> m_message_returns{0};

    //! Makes both calls throw a std::runtime_error with `text`, after any wait.
    void setMessageThrow(const std::string& text)
    {
        std::lock_guard<std::mutex> lock(m_message_mutex);
        m_message_throw = text;
    }
    //! Every message call so far, in order.
    std::vector<MessageCall> messageLog() const
    {
        std::lock_guard<std::mutex> lock(m_message_mutex);
        return m_message_log;
    }
    std::size_t messageCalls() const { return messageLog().size(); }

    interfaces::MessageSignStatus signMessage(const std::string& address, const std::string& message,
                                              std::string& signature_out) override
    {
        const ReturnCount count(*this);
        EnterMessage({false, std::this_thread::get_id(), address, message, {}, capability(), endCalls()});
        signature_out = MARKER;
        const interfaces::WalletLockState state = lockState();
        const bool authorised = !state.crypted ||
                                (!state.locked && (!state.unlocked_for_staking_only ||
                                                   capability() == CapabilityKind::SignMessage));
        return authorised ? m_sign_status.load() : interfaces::MessageSignStatus::Refused;
    }
    interfaces::MessageVerifyStatus verifyMessage(const std::string& address, const std::string& message,
                                                  const std::vector<unsigned char>& signature) override
    {
        const ReturnCount count(*this);
        EnterMessage({true, std::this_thread::get_id(), address, message, signature, capability(), endCalls()});
        return m_verify_status;
    }

private:
    //! Counts a call as returned however it ends.
    struct ReturnCount {
        explicit ReturnCount(SigningFakeWallet& wallet_in) : wallet(wallet_in) {}
        ~ReturnCount() { ++wallet.m_message_returns; }
        ReturnCount(const ReturnCount&) = delete;
        ReturnCount& operator=(const ReturnCount&) = delete;

        SigningFakeWallet& wallet;
    };

    void EnterMessage(MessageCall call)
    {
        {
            std::lock_guard<std::mutex> lock(m_message_mutex);
            m_message_log.push_back(std::move(call));
        }
        if (qt_test::FakeLatch* latch = m_message_latch.load()) latch->wait();
        std::lock_guard<std::mutex> lock(m_message_mutex);
        if (m_message_throw) throw std::runtime_error(*m_message_throw);
    }

    mutable std::mutex m_message_mutex;
    std::vector<MessageCall> m_message_log;
    std::optional<std::string> m_message_throw;
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_SIGNINGFAKES_H
