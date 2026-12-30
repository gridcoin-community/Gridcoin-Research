// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <chainparams.h>
#include <clientversion.h>
#include <consensus/consensus.h>
#include <fs.h>
#include <node/blockstorage.h>
#include <primitives/block.h>
#include <primitives/sigsection.h>
#include <primitives/transaction.h>
#include <protocol.h>
#include <script/script.h>
#include <serialize.h>
#include <streams.h>
#include <util.h>

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

namespace {
//! A block of two transactions, the second with a signature section of `section_bytes` bytes or with none.
//! Reading a block from a file asks nothing of it but that it is written as a block.
CBlock BlockWithSection(const size_t section_bytes)
{
    CMutableTransaction first;
    first.vin.resize(1);
    first.vin[0].scriptSig = CScript() << 1 << OP_0;
    first.vout.resize(1);

    CMutableTransaction second;
    second.vin.resize(1);
    second.vin[0].prevout = COutPoint(first.GetHash(), 0);
    second.vout.resize(1);
    second.vout[0].nValue = 1;

    if (section_bytes > 0) {
        const std::vector<unsigned char> filler(section_bytes, 0x61);

        TxShownScriptAddress shown;
        shown.script = CScript(filler.begin(), filler.end());

        second.nVersion = 3;
        second.sig_section.emplace();
        second.sig_section->addresses.emplace_back(shown);
    }

    CBlock block;
    block.nVersion = 16;
    block.nTime = 1700000000;
    block.vtx = {CTransaction(first), CTransaction(second)};

    return block;
}

//! Write a file in block data file format with one record: the network's message start, `size` as the record's
//! size, and the block.
fs::path WriteRecord(const std::string& name, const unsigned int size, const CBlock& block)
{
    const fs::path path = GetDataDir() / name;

    fs::remove(path);

    CAutoFile file(fsbridge::fopen(path, "wb"), SER_DISK, CLIENT_VERSION);
    BOOST_REQUIRE(!file.IsNull());

    file << Params().MessageStart() << size << block;

    return path;
}

unsigned int DiskSize(const CBlock& block)
{
    return GetSerializeSize(block, SER_DISK, CLIENT_VERSION);
}
} // namespace

BOOST_AUTO_TEST_SUITE(blockstorage_tests)

//!
//! A reader of block data files takes a record whose size is no more than the largest block of any version.
//! From block version 15 a superblock is measured apart from the rest of its block, and from block version 16
//! its transactions' signature sections are too, so the largest block is the three bounds together. The reader
//! has no height at hand, so it holds a block of every version to the one bound.
//!
BOOST_AUTO_TEST_CASE(a_block_record_is_read_up_to_the_largest_block)
{
    BOOST_REQUIRE_EQUAL(MAX_BLOCK_SERIALIZED_SIZE, 13000000u);

    // A block of some 1.2 MB, nearly all of it a signature section.
    const CBlock large = BlockWithSection(1200000);
    BOOST_REQUIRE_GT(DiskSize(large), MAX_BLOCK_SIZE);

    const CBlock small = BlockWithSection(0);
    BOOST_REQUIRE_LT(DiskSize(small), 1000u);

    const auto reads = [](const fs::path& path, const CBlock& expected) {
        CBlock read;
        const bool ok = ReadFirstExternalBlock(path, read);

        fs::remove(path);

        return ok && read.GetHash(true) == expected.GetHash(true) && read.vtx.size() == expected.vtx.size()
               && read.vtx[1].GetHash() == expected.vtx[1].GetHash();
    };

    BOOST_CHECK(reads(WriteRecord("record_large.dat", DiskSize(large), large), large));
    BOOST_CHECK(reads(WriteRecord("record_small.dat", DiskSize(small), small), small));

    // The record's size is what is held to the bound. A size that no block has is refused whatever follows it,
    // and one that a block can have is taken.
    BOOST_CHECK(reads(WriteRecord("record_at_old_bound.dat", MAX_BLOCK_SIZE, small), small));
    BOOST_CHECK(reads(WriteRecord("record_over_old_bound.dat", MAX_BLOCK_SIZE + 1, small), small));
    BOOST_CHECK(reads(WriteRecord("record_at_bound.dat", MAX_BLOCK_SERIALIZED_SIZE, small), small));
    BOOST_CHECK(!reads(WriteRecord("record_over_bound.dat", MAX_BLOCK_SERIALIZED_SIZE + 1, small), small));
    BOOST_CHECK(!reads(WriteRecord("record_of_nothing.dat", 0, small), small));
}

BOOST_AUTO_TEST_SUITE_END()
