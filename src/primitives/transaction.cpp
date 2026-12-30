// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2020 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <primitives/transaction.h>

#include <hash.h>
#include <logging.h>
#include <util.h>
#include <version.h>

CMutableTransaction::CMutableTransaction()
    : nVersion(CMutableTransaction::CURRENT_VERSION)
    , nTime(GetAdjustedTime())
    , nLockTime(0)
{
}

CMutableTransaction::CMutableTransaction(const CTransaction& tx, const bool with_section)
    : nVersion(tx.nVersion)
    , nTime(tx.nTime)
    , vin(tx.vin)
    , vout(tx.vout)
    , nLockTime(tx.nLockTime)
    , hashBoinc(tx.hashBoinc)
    , vContracts(tx.vContracts)
    , sig_section(with_section ? tx.sig_section : std::nullopt)
{
}

CMutableTransaction::CMutableTransaction(const CTransaction& tx)
    : CMutableTransaction(tx, true)
{
}

uint256 CMutableTransaction::GetHash() const
{
    return SerializeHash(*this);
}

uint256 CTransaction::ComputeHash() const
{
    return SerializeHash(*this);
}

CTransaction::CTransaction()
    : nVersion(CTransaction::CURRENT_VERSION)
    , nTime(GetAdjustedTime())
    , nLockTime(0)
    , hash(ComputeHash())
{
}

CTransaction::CTransaction(const CTransaction& tx)
    : nVersion(tx.nVersion)
    , nTime(tx.nTime)
    , vin(tx.vin)
    , vout(tx.vout)
    , nLockTime(tx.nLockTime)
    , hashBoinc(tx.hashBoinc)
    , vContracts(tx.vContracts)
    , sig_section(tx.sig_section)
    , hash(tx.hash)
{
}

CTransaction::CTransaction(CTransaction&& tx) noexcept
    : nVersion(tx.nVersion)
    , nTime(tx.nTime)
    , vin(std::move(const_cast<std::vector<CTxIn>&>(tx.vin)))
    , vout(std::move(const_cast<std::vector<CTxOut>&>(tx.vout)))
    , nLockTime(tx.nLockTime)
    , hashBoinc(std::move(const_cast<std::string&>(tx.hashBoinc)))
    , vContracts(std::move(const_cast<std::vector<GRC::Contract>&>(tx.vContracts)))
    , sig_section(std::move(const_cast<std::optional<TxSignatureSection>&>(tx.sig_section)))
    , hash(tx.hash)
{
}

CTransaction::CTransaction(const CMutableTransaction& tx)
    : nVersion(tx.nVersion)
    , nTime(tx.nTime)
    , vin(tx.vin)
    , vout(tx.vout)
    , nLockTime(tx.nLockTime)
    , hashBoinc(tx.hashBoinc)
    , vContracts(tx.vContracts)
    , sig_section(tx.sig_section)
    , hash(ComputeHash())
{
}

CTransaction::CTransaction(CMutableTransaction&& tx)
    : nVersion(tx.nVersion)
    , nTime(tx.nTime)
    , vin(std::move(tx.vin))
    , vout(std::move(tx.vout))
    , nLockTime(tx.nLockTime)
    , hashBoinc(std::move(tx.hashBoinc))
    , vContracts(std::move(tx.vContracts))
    , sig_section(std::move(tx.sig_section))
    , hash(ComputeHash())
{
}

std::string COutPoint::ToString() const
{
    return strprintf("COutPoint(%s, %u)", hash.ToString().substr(0,10), n);
}


std::string CTxIn::ToStringShort() const
{
    return strprintf(" %s %d", prevout.hash.ToString(), prevout.n);
}


std::string CTxIn::ToString() const
{
    std::string str;
    str += "CTxIn(";
    str += prevout.ToString();
    if (prevout.IsNull())
        str += strprintf(", coinbase %s", HexStr(scriptSig));
    else
        str += strprintf(", scriptSig=%s", scriptSig.ToString().substr(0,24));
    if (nSequence != std::numeric_limits<unsigned int>::max())
        str += strprintf(", nSequence=%u", nSequence);
    str += ")";
    return str;
}


std::string CTxOut::ToStringShort() const
{
    return strprintf(" out %s %s", FormatMoney(nValue), scriptPubKey.ToString(true));
}


std::string CTxOut::ToString() const
{
    if (IsEmpty()) return "CTxOut(empty)";
    return strprintf("CTxOut(nValue=%s, scriptPubKey=%s)", FormatMoney(nValue), scriptPubKey.ToString());
}


std::string CTransaction::ToStringShort() const
{
    std::string str;
    str += strprintf("%s %s", GetHash().ToString(), IsCoinBase()? "base" : (IsCoinStake()? "stake" : "user"));
    return str;
}


std::string CTransaction::ToString() const
{
    std::string str;
    str += IsCoinBase()? "Coinbase" : (IsCoinStake()? "Coinstake" : "CTransaction");
    str += strprintf("(hash=%s, nTime=%d, ver=%d, vin.size=%" PRIszu ", vout.size=%" PRIszu ", nLockTime=%d)\n",
        GetHash().ToString().substr(0,10),
        nTime,
        nVersion,
        vin.size(),
        vout.size(),
        nLockTime);
    for (unsigned int i = 0; i < vin.size(); i++)
        str += "    " + vin[i].ToString() + "\n";
    for (unsigned int i = 0; i < vout.size(); i++)
        str += "    " + vout[i].ToString() + "\n";
    return str;
}


void CTransaction::print() const
{
    LogPrintf("%s", ToString());
}


bool CTransaction::IsNewerThan(const CTransaction& old) const
{
    if (vin.size() != old.vin.size())
        return false;
    for (unsigned int i = 0; i < vin.size(); i++)
        if (vin[i].prevout != old.vin[i].prevout)
            return false;

    bool fNewer = false;
    unsigned int nLowest = std::numeric_limits<unsigned int>::max();
    for (unsigned int i = 0; i < vin.size(); i++)
    {
        if (vin[i].nSequence != old.vin[i].nSequence)
        {
            if (vin[i].nSequence <= nLowest)
            {
                fNewer = false;
                nLowest = vin[i].nSequence;
            }
            if (old.vin[i].nSequence < nLowest)
            {
                fNewer = true;
                nLowest = old.vin[i].nSequence;
            }
        }
    }
    return fNewer;
}

CMutableTransaction CMutableTransaction::BasePartOf(const CTransaction& tx)
{
    return CMutableTransaction(tx, false);
}

unsigned int GetSigSectionSize(const CTransaction& tx)
{
    if (!tx.sig_section.has_value()) {
        return 0;
    }

    return GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION)
        - GetSerializeSize(tx, SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION);
}
