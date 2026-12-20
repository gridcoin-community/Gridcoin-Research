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
#include <string>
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

BOOST_AUTO_TEST_SUITE_END()
