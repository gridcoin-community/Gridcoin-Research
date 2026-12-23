// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <crypto/common.h>
#include <fs.h>
#include <key.h>
#include <key_io.h>
#include <test/state_guard.h>
#include <util.h>
#include <wallet/db.h>
#include <wallet/wallet.h>
#include <wallet/walletdb.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifndef WIN32
#include <sys/stat.h>
#endif

namespace {
//! A fresh, empty data directory with -datadir pointing at it, for one case, as init_tests has
//! it. The guard, constructed before -datadir is set, restores the fixture's settings when the
//! case ends.
struct ScratchDataDir
{
    fs::path path{fs::temp_directory_path() / fs::unique_path("wallet_db_tests_%%%%-%%%%-%%%%")};
    grc_test::StateGuard guard;

    ScratchDataDir()
    {
        fs::create_directories(path);
        gArgs.ForceSetArg("-datadir", path.string());
        gArgs.ClearPathCache();
    }

    ~ScratchDataDir()
    {
        gArgs.ClearPathCache();
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
};
} // namespace

BOOST_AUTO_TEST_SUITE(wallet_db_tests)

// Berkeley DB takes narrow paths: the environment's home and log directories,
// and database file names relative to the home. The wallet gives it UTF-8
// (fs::path::string()), and on Windows the bundled copy reads that as UTF-8 only
// because it is built with UNICODE (src/bdb53/CMakeLists.txt). Built without it,
// it read every path in the system code page, so this environment failed to
// open and the database file got another name. The names mix a character that
// code page 1252 has, a CJK pair, and one outside the BMP.
BOOST_AUTO_TEST_CASE(environment_and_database_open_under_non_ascii_names)
{
    const fs::path dir = GetDataDir() / "wallet_db_tests_t\xC3\xABst_\xE6\x97\xA5\xE6\x9C\xAC_\xF0\x9F\x98\x80";
    const std::string file = "w\xC3\xABllet_\xE6\x97\xA5\xE6\x9C\xAC_\xF0\x9F\x98\x80.dat";
    fs::create_directories(dir);
    {
        CDBEnv env;
        BOOST_REQUIRE(env.Open(dir));

        Db db(&env.dbenv, 0);
        BOOST_REQUIRE_EQUAL(db.open(nullptr, file.c_str(), "main", DB_BTREE, DB_CREATE | DB_AUTO_COMMIT, 0), 0);
        char key[] = "key";
        char value[] = "value";
        Dbt k(key, sizeof(key));
        Dbt v(value, sizeof(value));
        BOOST_CHECK_EQUAL(db.put(nullptr, &k, &v, 0), 0);
        BOOST_CHECK_EQUAL(db.close(0), 0);

        env.Close();
    }

    // The files are where the wallet's own fs::path calls look for them.
    BOOST_CHECK(fs::is_regular_file(dir / file));
    BOOST_CHECK(fs::is_directory(dir / "database"));
    BOOST_CHECK(!fs::is_empty(dir / "database"));

    // CDBEnv::Open() never closes its error file (db.log), and Windows does not
    // delete an open file, so the directory may have to stay until the process
    // exits. It is inside the test's own data directory.
    boost::system::error_code ec;
    fs::remove_all(dir, ec);
}

#ifndef WIN32
// The file Berkeley DB writes for CDB::Rewrite (encryption, keypool rewrite) takes the mode of
// the wallet file it replaces before it is moved into place. The in-memory wallet database of
// the test environment cannot run a rewrite on a file, so the step Rewrite calls is checked on
// two files. Production change that would fail this: Rewrite not carrying the wallet file's
// permissions onto the file BDB created.
BOOST_AUTO_TEST_CASE(rewrite_keeps_the_mode_of_the_wallet_file)
{
    const fs::path dir = GetDataDir() / "wallet_db_tests_rewrite_mode";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path wallet = dir / "wallet.dat";
    const fs::path rewritten = dir / "wallet.dat.rewrite";
    for (const fs::path& path : {wallet, rewritten}) {
        fsbridge::ofstream out(path, std::ios::binary);
        out << "bdb";
    }
    BOOST_REQUIRE_EQUAL(::chmod(wallet.c_str(), 0640), 0);
    // What BDB gives a file it creates with the environment's mode.
    BOOST_REQUIRE_EQUAL(::chmod(rewritten.c_str(), 0600), 0);

    BOOST_CHECK(CDB::KeepRewrittenFilePermissions(wallet, rewritten));

    struct stat st;
    BOOST_REQUIRE_EQUAL(::stat(rewritten.c_str(), &st), 0);
    // mode_t is 16 bits on macOS, where the masked mode is an int; compare it unsigned.
    BOOST_CHECK_EQUAL(static_cast<unsigned>(st.st_mode & 07777), 0640U);
    BOOST_REQUIRE_EQUAL(::stat(wallet.c_str(), &st), 0);
    BOOST_CHECK_EQUAL(static_cast<unsigned>(st.st_mode & 07777), 0640U);

    // No wallet file: nothing to keep, and not a failure.
    fs::remove(wallet);
    BOOST_CHECK(CDB::KeepRewrittenFilePermissions(wallet, rewritten));

    fs::remove_all(dir);
}
#endif

// The salvage writes the records it keeps to a file of its own, which takes the wallet's name
// only when it holds them. A transaction keeps the lock of every page it writes until it ends,
// and the environment a node opens locks at most 10000 pages at a time (set_lk_max_objects).
// The salvage wrote every record in one transaction: past some 40000 records of the size of a
// wallet transaction, every write failed, and a file with only part of the wallet took the
// wallet's name. A wallet file of a key and 80000 address book records with labels of 700
// characters is salvaged here in that environment, and the new file holds every record.
// Production change that would fail this: the salvage writing its records in one transaction.
BOOST_AUTO_TEST_CASE(salvage_writes_every_record_of_a_large_wallet)
{
    ScratchDataDir datadir;
    const std::string file = "wallet.dat";
    constexpr size_t names = 80000;

    CDBEnv env;
    BOOST_REQUIRE(env.Open(GetDataDir()));

    CKey key;
    key.MakeNewKey(true);
    {
        Db db(&env.dbenv, 0);
        BOOST_REQUIRE_EQUAL(db.open(nullptr, file.c_str(), "main", DB_BTREE, DB_CREATE | DB_AUTO_COMMIT, 0), 0);

        // Each write is a transaction of its own.
        size_t failed = 0;
        const auto put = [&](CDataStream& record_key, CDataStream& value) {
            Dbt k(record_key.data(), record_key.size());
            Dbt v(value.data(), value.size());
            if (db.put(nullptr, &k, &v, 0) != 0) ++failed;
        };

        // The key, as CWalletDB::WriteKey writes it. A salvage that keeps no key keeps nothing.
        CDataStream key_key(SER_DISK, CLIENT_VERSION);
        CDataStream key_value(SER_DISK, CLIENT_VERSION);
        key_key << std::string("key") << key.GetPubKey();
        key_value << key.GetPrivKey();
        put(key_key, key_value);

        for (uint32_t i = 0; i < names; ++i) {
            uint160 id;
            WriteLE32(id.begin(), i);
            CDataStream name_key(SER_DISK, CLIENT_VERSION);
            CDataStream name_value(SER_DISK, CLIENT_VERSION);
            name_key << std::string("name") << EncodeDestination(CKeyID(id));
            name_value << strprintf("%0700u", i);
            put(name_key, name_value);
        }
        BOOST_REQUIRE_EQUAL(failed, 0U);
        BOOST_REQUIRE_EQUAL(db.close(0), 0);
    }

    BOOST_REQUIRE(CWalletDB::Recover(env, file, /*damaged=*/false));
    BOOST_CHECK(!fs::exists(GetDataDir() / (file + ".salvage")));

    std::map<std::string, size_t> counts;
    {
        Db db(&env.dbenv, 0);
        BOOST_REQUIRE_EQUAL(db.open(nullptr, file.c_str(), "main", DB_BTREE, DB_RDONLY, 0), 0);
        Dbc* cursor = nullptr;
        BOOST_REQUIRE_EQUAL(db.cursor(nullptr, &cursor, 0), 0);
        Dbt k;
        Dbt v;
        int read = 0;
        while ((read = cursor->get(&k, &v, DB_NEXT)) == 0) {
            const unsigned char* data = static_cast<const unsigned char*>(k.get_data());
            CDataStream record_key(std::vector<unsigned char>(data, data + k.get_size()), SER_DISK, CLIENT_VERSION);
            std::string type;
            record_key >> type;
            ++counts[type];
        }
        BOOST_CHECK_EQUAL(read, DB_NOTFOUND);
        BOOST_REQUIRE_EQUAL(cursor->close(), 0);
        BOOST_REQUIRE_EQUAL(db.close(0), 0);
    }
    BOOST_CHECK_EQUAL(counts["key"], 1U);
    BOOST_CHECK_EQUAL(counts["name"], names);
    BOOST_CHECK_EQUAL(counts.size(), 2U);

    env.Close();
}

// The fixes that the cases from here on test are in the bundled Berkeley DB. A build with
// SYSTEM_BDB=ON links the system's, which does not have them.
#ifndef SYSTEM_BDB

// The verify that every start runs on the wallet file marks where each item of a btree page
// begins and ends, in a table with one entry for each byte of the page. It checks an item's
// length against the page size, which leaves out the item's header and its alignment, and it
// marked the end at the item's whole size. So the end of an item whose data runs to the end of
// the page, which only a damaged file has, was marked a few entries past the table. Here the
// length of an item is set so, in the file. Such a page passed the verify, and passes it still.
// With the old mark, a plain run aborted in glibc's free of the table ("free(): invalid next
// size"), and Valgrind (memcheck), which the CI Valgrind job runs this suite under, reports the
// write. Production change that would fail this: the end mark in __bam_vrfy_inp
// (src/bdb53/src/btree/bt_verify.c) without its bound.
BOOST_AUTO_TEST_CASE(verify_marks_no_item_end_past_its_page_table)
{
    ScratchDataDir datadir;
    const std::string file = "wallet.dat";
    const std::string marker = "the item whose data is made to run to the end of its page";

    {
        CDBEnv env;
        BOOST_REQUIRE(env.Open(GetDataDir()));
        Db db(&env.dbenv, 0);
        BOOST_REQUIRE_EQUAL(db.open(nullptr, file.c_str(), "main", DB_BTREE, DB_CREATE | DB_AUTO_COMMIT, 0), 0);
        std::string key = marker;
        std::string value = "value";
        Dbt k(key.data(), key.size());
        Dbt v(value.data(), value.size());
        BOOST_REQUIRE_EQUAL(db.put(nullptr, &k, &v, 0), 0);
        BOOST_REQUIRE_EQUAL(db.close(0), 0);
        env.Close();
    }

    const fs::path path = GetDataDir() / file;
    std::vector<unsigned char> bytes;
    {
        fsbridge::ifstream in(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // Berkeley DB writes its pages in the byte order of the host.
    const auto u16_at = [&bytes](size_t at) {
        uint16_t value;
        std::memcpy(&value, &bytes[at], sizeof(value));
        return value;
    };
    // The page size is at bytes 20-23 of the metadata page, the first page.
    uint32_t page_size = 0;
    BOOST_REQUIRE(bytes.size() >= 24);
    std::memcpy(&page_size, &bytes[20], sizeof(page_size));
    BOOST_REQUIRE(page_size >= 512 && bytes.size() % page_size == 0);

    // A btree leaf page (type 5 at byte 25) lists its items' offsets from byte 26, and an item is
    // its length (bytes 0-1), its type (byte 2, 1 for key or data) and its data. The marker's
    // item is the first on its page, so it sits at the end of the page in its size: the length,
    // the header and the alignment to four bytes. Its length is set to that size, so its data
    // runs to the end of the page and its whole size, as the verify reckons it, past it.
    size_t set = 0;
    for (size_t page = page_size; page < bytes.size(); page += page_size) {
        if (bytes[page + 25] != 5) continue;
        for (uint16_t i = 0; i < u16_at(page + 20); ++i) {
            const uint16_t offset = u16_at(page + 26 + 2 * i);
            if (offset + 3 + marker.size() > page_size) continue;
            const uint16_t length = u16_at(page + offset);
            if (bytes[page + offset + 2] != 1 || length != marker.size()
                || std::memcmp(&bytes[page + offset + 3], marker.data(), marker.size()) != 0) {
                continue;
            }
            const uint16_t size = static_cast<uint16_t>((length + 3 + 3) & ~3U);
            const uint32_t end = uint32_t{offset} + size;
            BOOST_REQUIRE_EQUAL(end, page_size);
            std::memcpy(&bytes[page + offset], &size, sizeof(size));
            ++set;
        }
    }
    BOOST_REQUIRE_EQUAL(set, 1U);
    {
        fsbridge::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        BOOST_REQUIRE(out.good());
    }

    CDBEnv env;
    BOOST_REQUIRE(env.Open(GetDataDir()));
    {
        Db db(&env.dbenv, 0);
        BOOST_CHECK_EQUAL(db.verify(file.c_str(), nullptr, nullptr, 0), 0);
    }
    env.Close();
}

namespace {
//! What the pairing cases below salvage: a file of records over several leaf pages, at any page
//! size from 4096 bytes to the largest, 64 KiB.
constexpr size_t PAIRING_RECORDS = 400;

std::string PairingKey(size_t i) { return strprintf("record %04u", i); }

//! The value starts with bytes that read as a tree of duplicates, for a slot to point at. An item
//! is its length (bytes 0-1), its type (byte 2) and its data, and starts at a multiple of four,
//! so the second byte of the value is at one as well. From there, an item that is a tree of
//! duplicates has its type (2) at byte 2 and its page number, 0 here, at bytes 4-7.
std::string PairingValue(size_t i)
{
    return std::string("\0\0\0\x02\0\0\0\0\0", 9) + strprintf("%0700u", i);
}

void WritePairingRecords(const std::string& file)
{
    CDBEnv env;
    BOOST_REQUIRE(env.Open(GetDataDir()));
    Db db(&env.dbenv, 0);
    BOOST_REQUIRE_EQUAL(db.open(nullptr, file.c_str(), "main", DB_BTREE, DB_CREATE | DB_AUTO_COMMIT, 0), 0);
    size_t failed = 0;
    for (size_t i = 0; i < PAIRING_RECORDS; ++i) {
        std::string key = PairingKey(i);
        std::string value = PairingValue(i);
        Dbt k(key.data(), key.size());
        Dbt v(value.data(), value.size());
        if (db.put(nullptr, &k, &v, 0) != 0) ++failed;
    }
    BOOST_REQUIRE_EQUAL(failed, 0U);
    BOOST_REQUIRE_EQUAL(db.close(0), 0);
    env.Close();
}

//! The bytes of the file, and where the first leaf page of its records starts that has room for
//! two slots behind its entries and has leaf pages behind it.
struct PairingFile
{
    fs::path path;
    std::vector<unsigned char> bytes;
    uint32_t page{0}; //!< The number of the leaf page.
    size_t at{0};     //!< Where the leaf page starts.

    explicit PairingFile(const std::string& file) : path(GetDataDir() / file)
    {
        fsbridge::ifstream in(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());

        // The page size is at bytes 20-23 of the metadata page, the first page.
        uint32_t page_size = 0;
        BOOST_REQUIRE(bytes.size() >= 24);
        std::memcpy(&page_size, &bytes[20], sizeof(page_size));
        BOOST_REQUIRE(page_size >= 4096 && bytes.size() % page_size == 0);

        // A btree leaf page (type 5 at byte 25) has the count of its entries at bytes 20-21, the
        // offset of its lowest item at bytes 22-23, and its entries' offsets from byte 26: a
        // key, its value, the next key. The first two pages list the file's databases.
        size_t leaves_behind = 0;
        for (uint32_t i = 2; i < bytes.size() / page_size; ++i) {
            const size_t start = size_t{i} * page_size;
            if (bytes[start + 25] != 5) continue;
            if (page != 0) {
                ++leaves_behind;
            } else if (U16(start + 20) >= 2 && U16(start + 20) % 2 == 0
                       && 26 + 2 * (size_t{U16(start + 20)} + 2) <= U16(start + 22)) {
                page = i;
                at = start;
            }
        }
        BOOST_REQUIRE(page != 0);
        BOOST_REQUIRE(leaves_behind > 0);
    }

    //! Berkeley DB writes its pages in the byte order of the host.
    uint16_t U16(size_t pos) const
    {
        uint16_t value;
        std::memcpy(&value, &bytes[pos], sizeof(value));
        return value;
    }

    uint16_t Entries() const { return U16(at + 20); }
    size_t Slot(size_t i) const { return at + 26 + 2 * i; }

    //! The data of the item that a slot of the leaf page points at.
    std::string Item(size_t slot) const
    {
        const size_t item = at + U16(Slot(slot));
        return std::string(reinterpret_cast<const char*>(&bytes[item + 3]), U16(item));
    }

    void Write() const
    {
        fsbridge::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        BOOST_REQUIRE(out.good());
    }
};

//! Salvages the file and returns how many of its records did not come back with their own value.
//! The record odd_key is looked for with odd_value instead.
size_t MissingAfterSalvage(const std::string& file, bool aggressive, const std::string& odd_key,
                           const std::string& odd_value)
{
    CDBEnv env;
    BOOST_REQUIRE(env.Open(GetDataDir()));
    std::vector<CDBEnv::KeyValPair> rows;
    env.Salvage(file, aggressive, rows);
    env.Close();

    std::set<std::pair<std::string, std::string>> found;
    for (const CDBEnv::KeyValPair& row : rows) {
        found.emplace(std::string(row.first.begin(), row.first.end()),
                      std::string(row.second.begin(), row.second.end()));
    }
    // The key whose value the salvage could not read is there, so it got to what the case made.
    BOOST_CHECK(found.count({odd_key, "UNKNOWN_DATA"}));

    size_t missing = 0;
    for (size_t i = 0; i < PAIRING_RECORDS; ++i) {
        const std::string key = PairingKey(i);
        if (!found.count({key, key == odd_key ? odd_value : PairingValue(i)})) ++missing;
    }
    return missing;
}
} // namespace

// An aggressive salvage reads the slots of a btree leaf page past its entries too, and prints a
// key or a value for each, which CDBEnv::Salvage reads back in pairs. Such a slot is left from
// an earlier use of the page and can point into the middle of an item. Where the bytes there
// read as a tree of duplicates (type 2) and the page number in them is in the file,
// __db_salvage_duptree finds no such tree. It printed nothing then, so the key before it had no
// value, every pair behind it was made of one record's value and the next one's key, and the
// wallet's salvage dropped those as records of no type, private keys among them.
// Here such a slot is written behind the entries of a leaf page, once with page number 0 and
// once with the number of that page. The salvage returns every record with its value.
// Production change that would fail this: __db_salvage_duptree (src/bdb53/src/db/db_vrfy.c)
// printing nothing where it finds no tree of duplicates and its caller has printed the key.
BOOST_AUTO_TEST_CASE(aggressive_salvage_keeps_pairs_past_a_slot_with_no_duplicate_tree)
{
    for (const bool leaf_number : {false, true}) {
        BOOST_TEST_CONTEXT("page number " << (leaf_number ? "of a leaf page" : "0")) {
            ScratchDataDir datadir;
            const std::string file = "wallet.dat";
            WritePairingRecords(file);

            PairingFile pages(file);
            const uint16_t key_offset = pages.U16(pages.Slot(0));
            const uint16_t value_offset = pages.U16(pages.Slot(1));
            const uint16_t tree_offset = value_offset + 4;
            BOOST_REQUIRE_EQUAL(value_offset % 4, 0);
            BOOST_REQUIRE_EQUAL(int{pages.bytes[pages.at + tree_offset + 2]}, 2);
            if (leaf_number) {
                std::memcpy(&pages.bytes[pages.at + tree_offset + 4], &pages.page, sizeof(pages.page));
            }
            std::memcpy(&pages.bytes[pages.Slot(pages.Entries())], &key_offset, sizeof(key_offset));
            std::memcpy(&pages.bytes[pages.Slot(pages.Entries() + 1)], &tree_offset, sizeof(tree_offset));
            pages.Write();

            BOOST_CHECK_EQUAL(MissingAfterSalvage(file, /*aggressive=*/true, pages.Item(0), pages.Item(1)), 0U);
        }
    }
}

// Berkeley DB deletes a record in two steps: it flags the record's value as deleted, and takes
// the key and the value off the page when the cursor closes. A salvage that is not aggressive
// passes over a flagged item. In a file left between the two steps it printed the key and not
// the value, so every pair behind it was out of step, as above, and it reported no error.
// Here the value of the first record of a leaf page is flagged. The salvage returns every other
// record with its value.
// Production change that would fail this: __bam_salvage (src/bdb53/src/btree/bt_verify.c)
// printing nothing for a flagged value whose key it has printed.
BOOST_AUTO_TEST_CASE(salvage_keeps_pairs_past_a_value_flagged_as_deleted)
{
    ScratchDataDir datadir;
    const std::string file = "wallet.dat";
    WritePairingRecords(file);

    PairingFile pages(file);
    unsigned char& type = pages.bytes[pages.at + pages.U16(pages.Slot(1)) + 2];
    BOOST_REQUIRE_EQUAL(int{type}, 1);
    type |= 0x80;
    pages.Write();

    BOOST_CHECK_EQUAL(MissingAfterSalvage(file, /*aggressive=*/false, pages.Item(0), "UNKNOWN_DATA"), 0U);
}
#endif // SYSTEM_BDB

BOOST_AUTO_TEST_SUITE_END()
