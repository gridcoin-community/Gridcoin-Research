// Copyright (c) 2014-2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "chainparamsbase.h"
#include "dbwrapper.h"
#include "fs.h"
#include "test/state_guard.h"
#include "util/system.h"
#include "validation.h"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

extern leveldb::DB* txdb;

// CTxDB reads inside an open batch are documented as consistent with the
// batch: Read() consults the pending writes first and answers "absent" for a
// key the batch deletes. Exists() has the same contract, and these cases hold
// it to that in the one shape that matters: a key whose committed copy is
// still on disk while the batch holds a Delete for it. That is exactly the
// state of a transaction's index entry midway through DisconnectBlocksBatch.

BOOST_AUTO_TEST_SUITE(dbwrapper_tests)

BOOST_AUTO_TEST_CASE(exists_honours_a_batched_delete_of_a_committed_key)
{
    CTxDB txdb("r+");
    std::pair<std::string, int> key("dbwrapper_tests", 1);
    const int value = 42;

    // Committed copy on disk.
    BOOST_REQUIRE(txdb.WriteGenericSerializable(key, value));
    BOOST_REQUIRE(txdb.ExistsGenericSerializable(key));

    // Delete it inside a batch: the disk copy is still there, and Exists()
    // used to fall through to it and report the key present.
    BOOST_REQUIRE(txdb.TxnBegin());
    BOOST_REQUIRE(txdb.EraseGenericSerializable(key));
    BOOST_CHECK(!txdb.ExistsGenericSerializable(key));

    int read_back = 0;
    BOOST_CHECK(!txdb.ReadGenericSerializable(key, read_back));

    // Abandoning the batch brings the committed copy back into view.
    BOOST_REQUIRE(txdb.TxnAbort());
    BOOST_CHECK(txdb.ExistsGenericSerializable(key));

    BOOST_REQUIRE(txdb.EraseGenericSerializable(key));
    BOOST_CHECK(!txdb.ExistsGenericSerializable(key));
}

// Pins the scanner's last-entry-wins order rather than the fix above: the old
// fall-through also answered "absent" here, because nothing was on disk.
BOOST_AUTO_TEST_CASE(exists_follows_a_key_written_then_deleted_in_one_batch)
{
    CTxDB txdb("r+");
    std::pair<std::string, int> key("dbwrapper_tests", 2);
    const int value = 7;

    BOOST_REQUIRE(!txdb.ExistsGenericSerializable(key));

    BOOST_REQUIRE(txdb.TxnBegin());
    BOOST_REQUIRE(txdb.WriteGenericSerializable(key, value));
    BOOST_CHECK(txdb.ExistsGenericSerializable(key));

    // The scanner walks the whole batch, so the later Delete wins.
    BOOST_REQUIRE(txdb.EraseGenericSerializable(key));
    BOOST_CHECK(!txdb.ExistsGenericSerializable(key));
    BOOST_REQUIRE(txdb.TxnAbort());

    BOOST_CHECK(!txdb.ExistsGenericSerializable(key));
}

namespace {

//! Points the process at an empty data directory of its own, with no database
//! open, for one case. The shared in-memory database is set aside and never
//! closed: it cannot be opened again.
class OwnDatabaseDir
{
public:
    explicit OwnDatabaseDir(const std::string& name)
        : m_saved_txdb(txdb)
        , m_saved_datadir(gArgs.GetArg("-datadir", ""))
    {
        const fs::path root = fs::path(m_saved_datadir) / name;
        const std::string network = BaseParams().DataDir();

        // Under Wine, GetDataDir() is empty when it has to create the directory
        // itself, so create both levels here.
        fs::create_directories(root);
        if (!network.empty()) fs::create_directories(root / network);

        txdb = nullptr;
        gArgs.ForceSetArg("-datadir", root.string());
        gArgs.ClearPathCache();

        // A throw from here would skip the destructor, so restore first.
        const bool usable = !GetDataDir().empty();
        if (!usable) Restore();
        BOOST_REQUIRE_MESSAGE(usable, "the case's data directory resolves empty");
    }

    ~OwnDatabaseDir()
    {
        if (txdb) CTxDB("r+").Close();
        Restore();
    }

    OwnDatabaseDir(const OwnDatabaseDir&) = delete;
    OwnDatabaseDir& operator=(const OwnDatabaseDir&) = delete;

private:
    leveldb::DB* m_saved_txdb;
    std::string m_saved_datadir;

    void Restore()
    {
        txdb = m_saved_txdb;
        gArgs.ForceSetArg("-datadir", m_saved_datadir);
        gArgs.ClearPathCache();
    }
};

//! One open and Close() of the database. LevelDB turns the log of the session
//! before into a table of its own when it opens, so the records written in one
//! session end up in one table, and tables sort by session.
template <typename Write>
void Session(Write write)
{
    CTxDB db("cr+");
    write(db);
    db.Close();
}

fs::path DatabasePath()
{
    return GetDataDir() / "txleveldb";
}

std::vector<fs::path> Tables()
{
    std::vector<fs::path> tables;

    for (fs::directory_iterator it(DatabasePath()), end; it != end; ++it) {
        if (it->path().extension() == ".ldb") tables.push_back(it->path());
    }

    std::sort(tables.begin(), tables.end());

    return tables;
}

//! Zeroes a table's footer and keeps the table's size. The database still
//! opens, because LevelDB opens a table on its first use, and every read that
//! needs the table fails.
void Damage(const fs::path& table)
{
    constexpr int FOOTER_SIZE = 48;
    const std::string zeros(FOOTER_SIZE, '\0');
    const uintmax_t size = fs::file_size(table);

    fs::fstream file(table, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(-FOOTER_SIZE, std::ios::end);
    file.write(zeros.data(), zeros.size());
    file.close();

    BOOST_REQUIRE(!file.fail());
    BOOST_REQUIRE_EQUAL(fs::file_size(table), size);
}

const std::string BLOCK_DATA = "stands for block data";

fs::path BlockFile()
{
    return GetDataDir() / "blk0001.dat";
}

void WriteBlockFile()
{
    fs::ofstream file(BlockFile(), std::ios::binary);
    file << BLOCK_DATA;
}

//! The block file's contents, or an empty string when it does not exist.
std::string ReadBlockFile()
{
    fs::ifstream file(BlockFile(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

//! The text of the exception that opening the database throws, or an empty
//! string when it opens.
std::string OpenError()
{
    try {
        CTxDB db("cr+");
    } catch (const std::runtime_error& e) {
        return e.what();
    }

    return "";
}

//! Block index records of blocks without a parent, in the order the database
//! keeps them, which is by hash.
std::vector<CDiskBlockIndex> BlockRecords(unsigned int count)
{
    std::vector<CDiskBlockIndex> records(count);

    for (unsigned int i = 0; i < count; ++i) {
        records[i].nVersion = 8;
        records[i].nNonce = i + 1;
    }

    std::sort(records.begin(), records.end(), [](const CDiskBlockIndex& a, const CDiskBlockIndex& b) {
        return a.GetBlockHash() < b.GetBlockHash();
    });

    return records;
}

//! Writes five block index records and the best chain record in three sessions:
//! the version, the best chain, its index record and the next record; the middle
//! record; the last two.
void WriteChainInThreeTables(const std::vector<CDiskBlockIndex>& records)
{
    BOOST_REQUIRE_EQUAL(records.size(), 5U);

    Session([&](CTxDB& db) {
        BOOST_REQUIRE(db.WriteHashBestChain(records[0].GetBlockHash()));
        BOOST_REQUIRE(db.WriteBlockIndex(records[0]));
        BOOST_REQUIRE(db.WriteBlockIndex(records[1]));
    });
    Session([&](CTxDB& db) {
        BOOST_REQUIRE(db.WriteBlockIndex(records[2]));
    });
    Session([&](CTxDB& db) {
        BOOST_REQUIRE(db.WriteBlockIndex(records[3]));
        BOOST_REQUIRE(db.WriteBlockIndex(records[4]));
    });
    Session([](CTxDB&) {});

    BOOST_REQUIRE_EQUAL(Tables().size(), 3U);
}

} // anonymous namespace

// A version record that cannot be read used to pass for version 0, and the
// database and every block file were deleted.
BOOST_AUTO_TEST_CASE(an_unreadable_version_is_refused_and_the_block_files_stay)
{
    OwnDatabaseDir dir("unreadable_version");

    WriteBlockFile();
    Session([](CTxDB&) {});
    Session([](CTxDB&) {});

    BOOST_REQUIRE_EQUAL(Tables().size(), 1U);
    for (const fs::path& table : Tables()) Damage(table);

    // The whole text, because a version that failed to read is 0, and the refusal
    // of a low version would otherwise pass for this one.
    const std::string expected = "the database in " + DatabasePath().string()
        + " could not be read; the block files were not changed";

    BOOST_CHECK_EQUAL(OpenError(), expected);
    BOOST_CHECK_EQUAL(ReadBlockFile(), BLOCK_DATA);
    BOOST_CHECK(fs::is_directory(DatabasePath()));

    // The refused database was closed, so the next use is refused too.
    BOOST_CHECK_EQUAL(OpenError(), expected);
}

BOOST_AUTO_TEST_CASE(a_version_lower_than_any_release_wrote_is_refused)
{
    OwnDatabaseDir dir("low_version");

    WriteBlockFile();
    Session([](CTxDB& db) { BOOST_REQUIRE(db.WriteVersion(180014)); });

    BOOST_CHECK(OpenError().find("180014") != std::string::npos);
    BOOST_CHECK_EQUAL(ReadBlockFile(), BLOCK_DATA);
    BOOST_CHECK(fs::is_directory(DatabasePath()));
    BOOST_CHECK(OpenError().find("180014") != std::string::npos);
}

// The load cases below call the member CTxDB::LoadBlockIndex() and never the free
// LoadBlockIndex(), which writes a genesis block into an empty index and leaves
// state behind that no guard restores.

BOOST_AUTO_TEST_CASE(load_fails_when_the_best_chain_record_is_unreadable)
{
    grc_test::StateGuard state(grc_test::StateGuard::CHAIN);
    OwnDatabaseDir dir("unreadable_best_chain");

    Session([](CTxDB&) {});
    Session([](CTxDB& db) { BOOST_REQUIRE(db.WriteHashBestChain(BlockRecords(1)[0].GetBlockHash())); });
    Session([](CTxDB&) {});

    BOOST_REQUIRE_EQUAL(Tables().size(), 2U);
    Damage(Tables()[1]);

    LOCK(cs_main);
    BOOST_REQUIRE(pindexGenesisBlock == nullptr);
    BOOST_REQUIRE(mapBlockIndex.empty());

    CTxDB db("cr+");
    BOOST_CHECK(!db.LoadBlockIndex());
}

// One record without a best chain is what a first start leaves when it is cut
// short between the two writes, and that database may still take a new chain.
BOOST_AUTO_TEST_CASE(load_fails_on_two_block_records_without_a_best_chain)
{
    grc_test::StateGuard state(grc_test::StateGuard::CHAIN);
    OwnDatabaseDir dir("no_best_chain");

    LOCK(cs_main);
    BOOST_REQUIRE(pindexGenesisBlock == nullptr);
    BOOST_REQUIRE(mapBlockIndex.empty());

    const std::vector<CDiskBlockIndex> records = BlockRecords(2);
    CTxDB db("cr+");

    BOOST_REQUIRE(db.WriteBlockIndex(records[0]));
    BOOST_CHECK(db.LoadBlockIndex());

    // A record of another kind, right after the block index records, is not
    // counted as one of them.
    BOOST_REQUIRE(db.WriteGenericData("another record", "x"));
    BOOST_CHECK(db.LoadBlockIndex());

    BOOST_REQUIRE(db.WriteBlockIndex(records[1]));
    BOOST_CHECK(!db.LoadBlockIndex());
}

BOOST_AUTO_TEST_CASE(load_fails_when_the_best_chain_value_is_not_a_hash)
{
    grc_test::StateGuard state(grc_test::StateGuard::CHAIN);
    OwnDatabaseDir dir("short_best_chain");

    LOCK(cs_main);
    BOOST_REQUIRE(pindexGenesisBlock == nullptr);
    BOOST_REQUIRE(mapBlockIndex.empty());

    CTxDB db("cr+");
    uint256 unused;

    BOOST_REQUIRE(db.WriteGenericData("hashBestChain", "x"));
    BOOST_REQUIRE(db.ExistsGenericSerializable(std::string("hashBestChain")));
    BOOST_REQUIRE(!db.ReadHashBestChain(unused));

    BOOST_CHECK(!db.LoadBlockIndex());
}

// The best chain record is absent and no read of it fails, so only the status of
// the seek for block index records shows the unreadable table.
BOOST_AUTO_TEST_CASE(load_fails_when_the_only_block_record_is_unreadable)
{
    grc_test::StateGuard state(grc_test::StateGuard::CHAIN);
    OwnDatabaseDir dir("unreadable_block_record");

    Session([](CTxDB&) {});
    Session([](CTxDB& db) { BOOST_REQUIRE(db.WriteBlockIndex(BlockRecords(1)[0])); });
    Session([](CTxDB&) {});

    BOOST_REQUIRE_EQUAL(Tables().size(), 2U);
    Damage(Tables()[1]);

    LOCK(cs_main);
    BOOST_REQUIRE(pindexGenesisBlock == nullptr);
    BOOST_REQUIRE(mapBlockIndex.empty());

    CTxDB db("cr+");
    BOOST_REQUIRE(!db.ExistsGenericSerializable(std::string("hashBestChain")));

    BOOST_CHECK(!db.LoadBlockIndex());
}

BOOST_AUTO_TEST_CASE(load_fails_when_part_of_the_block_index_is_unreadable)
{
    grc_test::StateGuard state(grc_test::StateGuard::CHAIN);
    OwnDatabaseDir dir("partial_block_index");

    WriteChainInThreeTables(BlockRecords(5));
    Damage(Tables()[1]);

    LOCK(cs_main);
    BOOST_REQUIRE(pindexGenesisBlock == nullptr);
    BOOST_REQUIRE(mapBlockIndex.empty());

    CTxDB db("cr+");
    BOOST_CHECK(!db.LoadBlockIndex());
}

// Guards: what the refusals above must leave as it was.
BOOST_AUTO_TEST_CASE(a_healthy_database_opens_and_loads)
{
    grc_test::StateGuard state(grc_test::StateGuard::CHAIN);
    OwnDatabaseDir dir("healthy");

    const std::vector<CDiskBlockIndex> records = BlockRecords(5);

    WriteBlockFile();
    WriteChainInThreeTables(records);

    LOCK(cs_main);
    BOOST_REQUIRE(pindexGenesisBlock == nullptr);
    BOOST_REQUIRE(mapBlockIndex.empty());

    CTxDB db("cr+");
    BOOST_CHECK(db.LoadBlockIndex());
    BOOST_CHECK_EQUAL(mapBlockIndex.size(), records.size());
    BOOST_CHECK(hashBestChain == records[0].GetBlockHash());
    BOOST_CHECK_EQUAL(ReadBlockFile(), BLOCK_DATA);
}

BOOST_AUTO_TEST_CASE(an_empty_directory_gets_the_current_version)
{
    OwnDatabaseDir dir("empty");

    for (int open = 0; open < 2; ++open) {
        CTxDB db("cr+");
        int version = 0;

        BOOST_CHECK(db.ReadVersion(version));
        BOOST_CHECK_EQUAL(version, 180015);

        db.Close();
    }
}

BOOST_AUTO_TEST_SUITE_END()
