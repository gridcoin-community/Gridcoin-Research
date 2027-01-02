// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TEST_PSGTFAKES_H
#define BITCOIN_QT_QUICK_TEST_PSGTFAKES_H

#include <interfaces/psgt.h>
#include <qt/test/modelfakes.h>

#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace qml_test {

//! A scripted interfaces::PSGTPoolContext. It logs every workbench call with
//! its thread and its bytes, and each of the pool's reads with its thread, and
//! can hold one kind of call at a latch. It takes any bytes for a PSGT, and a
//! description's txid is the bytes as text, so a report shows which PSGT it is
//! about. Set the canned answers while no call runs; setPool() works at any
//! time.
class ScriptedPSGTPool : public interfaces::PSGTPoolContext
{
public:
    enum class Method { Decode, Describe, Sign, Combine, PoolStatus, HasSignature, Submit, Finalize, Entries, MustSign, SignEntry, RemoveEntry, EntryPsgt };
    using Rows = std::vector<interfaces::PSGTPoolRow>;

    struct Call {
        Method method;
        std::thread::id thread;
        //! The PSGTs the call was given: one, combinePSGTs()'s list, or none
        //! for poolStatus().
        std::vector<interfaces::PSGTBytes> psgts;
        //! The revision walletMustSignRevision() was asked about.
        std::string revision;
        //! The image a call about one pooled entry was given.
        std::string image;
    };

    // The canned answers. A sign or a combine that succeeds without a PSGT of
    // its own answers with SIGNED or COMBINED.
    std::string m_decode_error;
    //! The PSGT a decode gives, as the node's own form of it; the bytes it was
    //! given when empty.
    std::string m_canonical;
    //! Not empty: a description fails with this reason.
    std::string m_describe_error;
    interfaces::PSGTDescription m_description;
    interfaces::PSGTSignResult m_sign;
    interfaces::PSGTCombineResult m_combine;
    interfaces::PSGTPoolStatus m_status;
    bool m_has_signature{false};
    interfaces::PSGTSubmitResult m_submit;
    interfaces::PSGTFinalizeResult m_finalize;
    //! What signPoolEntry() answers, with its reason and transaction id.
    interfaces::PSGTSignStatus m_entry_status{interfaces::PSGTSignStatus::SIGNED_AND_RELAYED};
    std::string m_entry_error;
    std::string m_entry_txid;
    //! The PSGT poolEntryPsgt() gives; none for an entry that is gone.
    std::string m_entry_psgt;

    static interfaces::PSGTBytes Bytes(const std::string& text)
    {
        return interfaces::PSGTBytes(text.begin(), text.end());
    }

    //! Every call of `method` waits on `latch` after it is logged.
    void hold(Method method, qt_test::FakeLatch& latch)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_held = method;
        m_latch = &latch;
    }

    //! The pool: entries() answers with each of `reads` in turn, and with the
    //! last one from then on. A held read takes its answer when it is let go.
    void setPool(const std::vector<Rows>& reads)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pools.assign(reads.begin(), reads.end());
    }

    std::vector<Call> log() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_log;
    }
    //! The methods called so far, in order.
    std::vector<Method> methods() const
    {
        std::vector<Method> methods;
        for (const Call& call : log()) methods.push_back(call.method);
        return methods;
    }
    int count(Method method) const
    {
        int calls = 0;
        for (const Call& call : log()) {
            if (call.method == method) ++calls;
        }
        return calls;
    }
    void clearLog()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_log.clear();
    }

    interfaces::PSGTDecodeResult decodePSGT(const interfaces::PSGTBytes& bytes) override
    {
        Enter(Method::Decode, {bytes});
        interfaces::PSGTDecodeResult result;
        result.ok = m_decode_error.empty();
        result.error = m_decode_error;
        if (result.ok) result.psgt = m_canonical.empty() ? bytes : Bytes(m_canonical);
        return result;
    }
    interfaces::PSGTDescription describePSGT(const interfaces::PSGTBytes& bytes) override
    {
        Enter(Method::Describe, {bytes});
        interfaces::PSGTDescription result = m_description;
        result.valid = m_describe_error.empty();
        result.error = m_describe_error;
        result.txid = std::string(bytes.begin(), bytes.end());
        return result;
    }
    interfaces::PSGTSignResult signPSGT(const interfaces::PSGTBytes& bytes) override
    {
        Enter(Method::Sign, {bytes});
        interfaces::PSGTSignResult result = m_sign;
        if (result.ok && result.psgt.empty()) result.psgt = Bytes("SIGNED");
        return result;
    }
    interfaces::PSGTCombineResult combinePSGTs(const std::vector<interfaces::PSGTBytes>& psgts) override
    {
        Enter(Method::Combine, psgts);
        interfaces::PSGTCombineResult result = m_combine;
        if (result.ok && result.psgt.empty()) result.psgt = Bytes("COMBINED");
        return result;
    }
    interfaces::PSGTPoolStatus poolStatus() override
    {
        Enter(Method::PoolStatus, {});
        return m_status;
    }
    bool walletHasSignature(const interfaces::PSGTBytes& bytes) override
    {
        Enter(Method::HasSignature, {bytes});
        return m_has_signature;
    }
    interfaces::PSGTSubmitResult submitPSGTToPool(const interfaces::PSGTBytes& bytes) override
    {
        Enter(Method::Submit, {bytes});
        return m_submit;
    }
    interfaces::PSGTFinalizeResult finalizeToRawTxHex(const interfaces::PSGTBytes& bytes) override
    {
        Enter(Method::Finalize, {bytes});
        return m_finalize;
    }

    std::vector<interfaces::PSGTPoolRow> entries() override
    {
        Enter(Method::Entries, {});
        std::lock_guard<std::mutex> lock(m_mutex);
        Rows rows = m_pools.front();
        if (m_pools.size() > 1) m_pools.pop_front();
        return rows;
    }
    //! As the node answers: about the pool as it is, so false for a revision
    //! that is not in the next entries() list.
    bool walletMustSignRevision(const std::string& revision) override
    {
        Enter(Method::MustSign, {}, revision);
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const interfaces::PSGTPoolRow& row : m_pools.front()) {
            if (row.revision_hex == revision) return row.relevance == interfaces::PSGTRelevance::MINE_AWAITING_YOU;
        }
        return false;
    }

    interfaces::PSGTSignStatus signPoolEntry(const std::string& image, std::string& error, std::string& txid) override
    {
        Enter(Method::SignEntry, {}, {}, image);
        error = m_entry_error;
        txid = m_entry_txid;
        return m_entry_status;
    }
    bool removePoolEntry(const std::string& image) override
    {
        Enter(Method::RemoveEntry, {}, {}, image);
        return true;
    }
    interfaces::PSGTBytes poolEntryPsgt(const std::string& image) override
    {
        Enter(Method::EntryPsgt, {}, {}, image);
        return Bytes(m_entry_psgt);
    }

private:
    void Enter(Method method, std::vector<interfaces::PSGTBytes> psgts, const std::string& revision = {}, const std::string& image = {})
    {
        qt_test::FakeLatch* latch = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_log.push_back(Call{method, std::this_thread::get_id(), std::move(psgts), revision, image});
            if (method == m_held) latch = m_latch;
        }
        if (latch) latch->wait();
    }

    mutable std::mutex m_mutex;
    std::vector<Call> m_log;
    //! Never empty; it starts as one read of an empty pool.
    std::deque<Rows> m_pools = std::deque<Rows>(1);
    Method m_held{Method::Decode};
    qt_test::FakeLatch* m_latch{nullptr};
};

} // namespace qml_test

#endif // BITCOIN_QT_QUICK_TEST_PSGTFAKES_H
