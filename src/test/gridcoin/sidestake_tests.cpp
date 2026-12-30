// Copyright (c) 2024 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <boost/test/unit_test.hpp>

#include "test/state_guard.h"

#include <chain.h>
#include <util.h>
#include <gridcoin/contract/contract.h>
#include <gridcoin/sidestake.h>
#include <interfaces/sidestake.h>
#include <key_io.h>
#include <node/ui_interface.h>
#include <streams.h>
#include <sync.h>
#include <version.h>

#include <boost/signals2/connection.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
//! Makes settings-file writes fail while it is alive. WriteSettingsFile() writes
//! the temporary file first, and a directory at that path cannot be opened as a
//! file, also as root and on Windows. Create it only after a successful write, so
//! no temporary file is in the way. The directory is removed on destruction.
class SettingsWriteBlocker
{
public:
    SettingsWriteBlocker()
    {
        BOOST_REQUIRE(gArgs.GetSettingsPath(&m_path, /*temp=*/true));
        fs::create_directories(m_path);
        BOOST_REQUIRE(fs::is_directory(m_path));
    }
    ~SettingsWriteBlocker()
    {
        try {
            fs::remove(m_path);
        } catch (...) {
        }
    }

private:
    fs::path m_path;
};
} // namespace

// Suite-level guard: the sidestake editors write read-write settings
// (sidestakeaddresses / allocations / descriptions) that nothing removes.
BOOST_AUTO_TEST_SUITE(sidestake_tests, *boost::unit_test::fixture<grc_test::StateGuard>())

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_trivial)
{
    GRC::Allocation allocation;

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 0);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 1);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), true);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), false);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_double_below_minimum)
{
    GRC::Allocation allocation((double) 0.0000499999);

    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), true);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), false);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_double_minimum)
{
    GRC::Allocation allocation((double) 0.0001);

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 1);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 10000);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), false);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), true);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_double)
{
    GRC::Allocation allocation((double) 0.0005);

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 1);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 2000);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), false);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), true);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_double_one_percent)
{
    GRC::Allocation allocation((double) 0.01);

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 1);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 100);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), false);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), true);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_double_just_below_unity)
{
    GRC::Allocation allocation((double) 0.9999);

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 9999);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 10000);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), false);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), true);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_double_maximum_before_multiplication)
{
    GRC::Allocation allocation((double) 1.0);

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 1);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 1);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
    BOOST_CHECK_EQUAL(allocation.IsZero(), false);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), true);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 1);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_Initialization_from_fraction)
{
    GRC::Allocation allocation(Fraction(2500, 10000));

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 2500);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 10000);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), false);
    BOOST_CHECK_EQUAL(allocation.IsZero(), false);
    BOOST_CHECK_EQUAL(allocation.IsPositive(), true);
    BOOST_CHECK_EQUAL(allocation.IsNonNegative(), true);
    BOOST_CHECK_EQUAL(allocation.ToCAmount(), (CAmount) 0);

    allocation.Simplify();

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 1);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 4);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_ToPercent)
{
    GRC::Allocation allocation((double) 0.0005);

    BOOST_CHECK(std::abs(allocation.ToPercent() - (double) 0.05) < 1e-08);
}

BOOST_AUTO_TEST_CASE(sidestake_Allocation_multiplication_and_derivation_of_allocation)
{
    // Multiplication is a very common operation with Allocations, because
    // the general pattern is to multiply the allocation times a CAmount rewards
    // to determine the rewards in Halfords (CAmount) to put on the output.

    // Allocations that are initialized from doubles are rounded to the nearest 1/10000. This is the worst case
    // therefore, in terms of numerator and denominator.
    GRC::Allocation allocation(0.9999);

    BOOST_CHECK_EQUAL(allocation.GetNumerator(), 9999);
    BOOST_CHECK_EQUAL(allocation.GetDenominator(), 10000);
    BOOST_CHECK_EQUAL(allocation.IsSimplified(), true);

    CAmount max_accrual = 16384 * COIN;

    CAmount actual_output = (allocation * max_accrual).ToCAmount();
    BOOST_CHECK_EQUAL(actual_output, int64_t {1638236160000});
}

// Single-field edits must leave the other fields exactly as STORED, not as the
// caller last observed them.
//
// The bug these guard against is silent: setAllocation/setDescription used to read
// the whole entry, rebuild it, and write it back through NonContractAdd(). The read
// and the write were separate acquisitions of the registry lock, so a
// LoadLocalSideStakesFromConfig() in between (RwSettingsUpdated, e.g. from the
// changesettings RPC) was reverted by the fields the caller never meant to touch --
// editing a description would quietly restore the old allocation. Nothing failed;
// the value just reappeared.
//
// WHAT THESE DO AND DO NOT COVER -- read this before trusting them.
//
// They pin the API contract: a single-field write leaves the other fields at their
// stored values, and reports false rather than creating an entry that is not there.
//
// They do NOT pin the property that actually closes the race, and neither does any
// other test in the tree. The fix is that the surviving fields are read inside the
// SAME cs_lock acquisition as the write; the bug was reading them in an earlier
// acquisition (FindLocal) and writing them back through NonContractAdd(). Those two
// implementations are indistinguishable to any single-threaded test, because they
// differ only in what they observe when something mutates the entry BETWEEN the read
// and the write. Reverting the fix leaves every one of these green.
//
// Closing that gap needs an injection point -- a test-only hook fired under cs_lock
// between the lookup and the write, so a test can simulate a
// LoadLocalSideStakesFromConfig() landing in the window. That was considered and
// deliberately rejected (2026-08-10): it means a std::function on a production
// registry, live in every build, that exists solely for one test. The race is a lost
// update on a hand-edit that collides with a concurrent changesettings, not a
// correctness or consensus issue, and the protection is a two-line locking property
// that is easy to read and hard to regress accidentally.
//
// So: if you are changing NonContractSetAllocation / NonContractSetDescription, note
// that the tests will NOT stop you reintroducing the race. Keep the surviving-field
// read inside the lock.
BOOST_AUTO_TEST_CASE(sidestake_NonContractSetAllocation_preserves_other_fields)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();
    // Built directly rather than decoded from a literal address (same idiom as
    // block_rewards_tests.cpp): these tests are about registry bookkeeping, not
    // address encoding, and a literal would bind them to whichever chain params
    // the test fixture happens to select.
    uint160 hash;
    *(hash.begin()) = 0x5a;
    const CTxDestination dest = CKeyID(hash);

    registry.NonContractAdd(GRC::LocalSideStake(dest,
                                                GRC::Allocation(0.10),
                                                "original description",
                                                GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE),
                            /*save_to_file=*/false);

    BOOST_REQUIRE(registry.NonContractSetAllocation(dest, GRC::Allocation(0.25), /*save_to_file=*/false));

    const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
    BOOST_REQUIRE_EQUAL(entries.size(), 1u);
    BOOST_CHECK_EQUAL(entries.front()->GetAllocation().ToPercent(), 25.0);
    BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "original description");

    registry.NonContractDelete(dest, /*save_to_file=*/false);
}

BOOST_AUTO_TEST_CASE(sidestake_NonContractSetDescription_preserves_other_fields)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();
    // Built directly rather than decoded from a literal address (same idiom as
    // block_rewards_tests.cpp): these tests are about registry bookkeeping, not
    // address encoding, and a literal would bind them to whichever chain params
    // the test fixture happens to select.
    uint160 hash;
    *(hash.begin()) = 0x5a;
    const CTxDestination dest = CKeyID(hash);

    registry.NonContractAdd(GRC::LocalSideStake(dest,
                                                GRC::Allocation(0.35),
                                                "before",
                                                GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE),
                            /*save_to_file=*/false);

    BOOST_REQUIRE(registry.NonContractSetDescription(dest, "after", /*save_to_file=*/false));

    const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
    BOOST_REQUIRE_EQUAL(entries.size(), 1u);
    BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "after");
    // The allocation must survive a description edit untouched.
    BOOST_CHECK_EQUAL(entries.front()->GetAllocation().ToPercent(), 35.0);

    registry.NonContractDelete(dest, /*save_to_file=*/false);
}

// Both setters report "no such entry" rather than creating one, so a caller whose
// lookup raced a delete gets INVALID_ADDRESS instead of silently resurrecting it.
BOOST_AUTO_TEST_CASE(sidestake_NonContractSet_returns_false_for_missing_entry)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();
    // Built directly rather than decoded from a literal address (same idiom as
    // block_rewards_tests.cpp): these tests are about registry bookkeeping, not
    // address encoding, and a literal would bind them to whichever chain params
    // the test fixture happens to select.
    uint160 hash;
    *(hash.begin()) = 0x5a;
    const CTxDestination dest = CKeyID(hash);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // ensure absent

    BOOST_CHECK(!registry.NonContractSetAllocation(dest, GRC::Allocation(0.5), /*save_to_file=*/false));
    BOOST_CHECK(!registry.NonContractSetDescription(dest, "x", /*save_to_file=*/false));
    BOOST_CHECK(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
}

// Editor-level behaviour: a single-field edit through the interface must leave the
// other field intact.
//
// WHAT THIS DOES NOT COVER, verified by experiment rather than assumed: it does NOT
// fail if setAllocation/setDescription regress to reading the entry and writing it
// back through NonContractAdd(). Those two implementations are observationally
// identical in a single thread -- the stale read only loses data when something
// mutates the entry BETWEEN the read and the write, and there is no injection point
// to force that interleaving here. Reverting the fix and re-running this case leaves
// it green.
//
// It still earns its place: it pins the end-state contract of the editors (a
// description edit does not disturb the allocation, and vice versa), which catches a
// regression that writes a wrong or default value for the untouched field. The
// read-under-lock property that actually closes the race is pinned by the
// registry-level cases above.
BOOST_AUTO_TEST_CASE(sidestake_editors_do_not_revert_the_field_not_being_edited)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash;
    *(hash.begin()) = 0x5b;
    const CTxDestination dest = CKeyID(hash);
    const std::string address = EncodeDestination(dest);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // start clean

    // The editors persist through SaveLocalSideStakesToConfig(), which needs a real
    // data directory, or GetDataDir() is empty and the settings write asserts.
    // TestingSetup creates -datadir; this makes sure of it rather than relying on
    // the shared fixture.
    const fs::path datadir = gArgs.GetArg("-datadir", "");
    BOOST_REQUIRE(!datadir.empty());
    fs::create_directories(datadir);
    gArgs.ClearPathCache();

    std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
    BOOST_REQUIRE(manager != nullptr);

    BOOST_REQUIRE(manager->addLocal(address, 10.0, "first description").status
                  == interfaces::SideStakeEditStatus::OK);

    // Editing the description must not disturb the allocation.
    BOOST_REQUIRE(manager->setDescription(address, "second description").status
                  == interfaces::SideStakeEditStatus::OK);
    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "second description");
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 10.0, 1e-6);
    }

    // Editing the allocation must not disturb the description.
    BOOST_REQUIRE(manager->setAllocation(address, 20.0).status
                  == interfaces::SideStakeEditStatus::OK);
    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 20.0, 1e-6);
        BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "second description");
    }

    registry.NonContractDelete(dest, /*save_to_file=*/false);
}

// The interface refuses a local side stake edit that would take the active
// total past 100%. The refusal is pinned with side staking enabled. With it
// off, the total counts only the active mandatory side stakes, so local
// entries are never refused for adding up past 100% among themselves.
namespace {
//! Side staking enabled, no mandatory side stake, and three local
//! destinations that are removed from the registry and from the read-write
//! settings however a case exits.
struct OverAllocationScope
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();
    grc_test::ForcedArgGuard sidestaking{"enablesidestaking", "1"};
    grc_test::RegistryReset reset{GRC::ContractType::SIDESTAKE};
    std::vector<CTxDestination> dests;
    std::vector<std::string> addresses;

    OverAllocationScope()
    {
        for (const int byte : {0x63, 0x64, 0x65}) {
            uint160 hash;
            *(hash.begin()) = static_cast<unsigned char>(byte);
            dests.push_back(CKeyID(hash));
            addresses.push_back(EncodeDestination(dests.back()));
            registry.NonContractDelete(dests.back(), /*save_to_file=*/false);
        }

        // The manager persists through SaveLocalSideStakesToConfig(), which
        // needs a real data directory.
        const fs::path datadir = gArgs.GetArg("-datadir", "");
        BOOST_REQUIRE(!datadir.empty());
        fs::create_directories(datadir);
        gArgs.ClearPathCache();
    }

    ~OverAllocationScope()
    {
        // A throw from here while a failed check unwinds would terminate the
        // binary, so nothing may leave this destructor.
        try {
            for (const CTxDestination& dest : dests) {
                registry.NonContractDelete(dest, /*save_to_file=*/false);
            }
            updateRwSettings({{"sidestakeaddresses", util::SettingsValue{}},
                              {"sidestakeallocations", util::SettingsValue{}},
                              {"sidestakedescriptions", util::SettingsValue{}}});
        } catch (...) {
        }
    }
};
} // namespace

BOOST_FIXTURE_TEST_CASE(sidestake_add_refuses_a_total_over_100_percent, OverAllocationScope)
{
    BOOST_REQUIRE(registry.ActiveSideStakeEntries(GRC::SideStake::FilterFlag::ALL, true).empty());

    std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
    BOOST_REQUIRE(manager != nullptr);

    BOOST_REQUIRE(manager->addLocal(addresses[0], 60.0, "a").status == interfaces::SideStakeEditStatus::OK);

    // Exactly 100% is allowed.
    BOOST_CHECK(manager->addLocal(addresses[1], 40.0, "b").status == interfaces::SideStakeEditStatus::OK);

    // One percent more is not, and nothing is stored.
    BOOST_CHECK(manager->addLocal(addresses[2], 1.0, "c").status
                == interfaces::SideStakeEditStatus::INVALID_ALLOCATION);
    BOOST_CHECK(registry.Try(dests[2], GRC::SideStake::FilterFlag::LOCAL).empty());
}

BOOST_FIXTURE_TEST_CASE(sidestake_edit_refuses_a_total_over_100_percent, OverAllocationScope)
{
    BOOST_REQUIRE(registry.ActiveSideStakeEntries(GRC::SideStake::FilterFlag::ALL, true).empty());

    std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
    BOOST_REQUIRE(manager != nullptr);

    BOOST_REQUIRE(manager->addLocal(addresses[0], 60.0, "a").status == interfaces::SideStakeEditStatus::OK);
    BOOST_REQUIRE(manager->addLocal(addresses[1], 40.0, "b").status == interfaces::SideStakeEditStatus::OK);

    // One percent over is refused, and the entry keeps its allocation.
    BOOST_CHECK(manager->setAllocation(addresses[1], 41.0).status
                == interfaces::SideStakeEditStatus::INVALID_ALLOCATION);
    {
        const auto entries = registry.Try(dests[1], GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 40.0, 1e-6);
    }

    // The edited entry's own allocation is left out of the total: 50% for the
    // first entry is judged against the second's 40%, not against 100%.
    BOOST_CHECK(manager->setAllocation(addresses[0], 50.0).status == interfaces::SideStakeEditStatus::OK);

    // An edit up to exactly 100% is allowed.
    BOOST_CHECK(manager->setAllocation(addresses[1], 50.0).status == interfaces::SideStakeEditStatus::OK);
}

// SaveLocalSideStakesToConfig() arms a flag so that LoadLocalSideStakesFromConfig()
// skips the reload its own settings write triggers. RwSettingsUpdated is emitted
// synchronously from inside updateRwSettings(), so the flag has to be armed before
// that call. Armed after it, the save's own signal has already gone by, and the
// flag swallows the NEXT RwSettingsUpdated from any source instead: a
// changesettings of the sidestake keys made after a GUI edit is not reloaded.
//
// The registry is never subscribed in this binary (SubscribeToCoreSignals() runs
// from Initialize(), and UnsubscribeFromCoreSignals() is a no-op, so subscribing
// here would leak a slot into every later suite). A scoped connection stands in
// for that subscription.
BOOST_AUTO_TEST_CASE(sidestake_save_does_not_swallow_the_next_settings_reload)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash;
    *(hash.begin()) = 0x5c;
    const CTxDestination dest = CKeyID(hash);
    const std::string address = EncodeDestination(dest);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // start clean

    const fs::path datadir = gArgs.GetArg("-datadir", "");
    BOOST_REQUIRE(!datadir.empty());
    fs::create_directories(datadir);
    gArgs.ClearPathCache();

    // Clear the sidestake keys an earlier case left in the read-write settings, so
    // the reloads below cannot bring its entries back. Nothing is connected yet.
    const std::vector<std::pair<std::string, util::SettingsValue>> clear_keys{
        {"sidestakeaddresses", util::SettingsValue{}},
        {"sidestakeallocations", util::SettingsValue{}},
        {"sidestakedescriptions", util::SettingsValue{}},
        {"sidestake_reload_probe", util::SettingsValue{}},
    };
    BOOST_REQUIRE(updateRwSettings(clear_keys));

    {
        boost::signals2::scoped_connection conn{uiInterface.RwSettingsUpdated_connect(
            [&registry] { registry.LoadLocalSideStakesFromConfig(); })};

        // A save made with nothing connected (the case above) leaves the flag armed.
        // Consume it, so the steps below start from a cleared flag.
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"0"}));

        std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
        BOOST_REQUIRE(manager != nullptr);
        BOOST_REQUIRE(manager->addLocal(address, 10.0, "reload probe").status == interfaces::SideStakeEditStatus::OK);

        // The save's own signal has passed. The next one, here the updateRwSetting()
        // emission changesettings uses, must reload the registry.
        const uint64_t before = registry.GetLocalSideStakeRevision();
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"1"}));
        BOOST_CHECK_GT(registry.GetLocalSideStakeRevision(), before);
    }

    BOOST_REQUIRE(updateRwSettings(clear_keys));
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    BOOST_CHECK(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    BOOST_CHECK(getRwSetting("sidestake_reload_probe").isNull());
}

// A side-stake edit whose save fails must not stay in effect. The settings
// write restores the read-write settings, and the save's own RwSettingsUpdated
// emission is consumed by the skip-flag the save arms, so the registry must
// reload itself from the restored settings. The editor still reports OK: the
// interface has no storage-failure status. As in the case above, a scoped
// connection stands in for the registry's subscription.
BOOST_AUTO_TEST_CASE(sidestake_failed_save_leaves_no_active_entry)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash;
    *(hash.begin()) = 0x5d;
    const CTxDestination dest = CKeyID(hash);
    const std::string address = EncodeDestination(dest);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // start clean

    const fs::path datadir = gArgs.GetArg("-datadir", "");
    BOOST_REQUIRE(!datadir.empty());
    fs::create_directories(datadir);
    gArgs.ClearPathCache();

    const std::vector<std::pair<std::string, util::SettingsValue>> clear_keys{
        {"sidestakeaddresses", util::SettingsValue{}},
        {"sidestakeallocations", util::SettingsValue{}},
        {"sidestakedescriptions", util::SettingsValue{}},
        {"sidestake_reload_probe", util::SettingsValue{}},
    };
    BOOST_REQUIRE(updateRwSettings(clear_keys));

    {
        boost::signals2::scoped_connection conn{uiInterface.RwSettingsUpdated_connect(
            [&registry] { registry.LoadLocalSideStakesFromConfig(); })};

        // Consume a flag an earlier save made with nothing connected left armed.
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"0"}));

        std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
        BOOST_REQUIRE(manager != nullptr);

        {
            SettingsWriteBlocker block;
            BOOST_CHECK(manager->addLocal(address, 10.0, "fail probe").status == interfaces::SideStakeEditStatus::OK);
            BOOST_CHECK(getRwSetting("sidestakeaddresses").isNull());
            BOOST_CHECK(registry.TryActive(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
        }

        // The failed save leaves no skip-flag armed: the next emission reloads.
        const uint64_t before = registry.GetLocalSideStakeRevision();
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"1"}));
        BOOST_CHECK_GT(registry.GetLocalSideStakeRevision(), before);
    }

    BOOST_REQUIRE(updateRwSettings(clear_keys));
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    BOOST_CHECK(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    BOOST_CHECK(getRwSetting("sidestake_reload_probe").isNull());
}

// The same failing save with nothing connected to RwSettingsUpdated, as in a
// run where the registry has not subscribed. The save must clear the skip-flag
// it armed before it reloads: otherwise the reload consumes the flag and returns,
// and the edit stays in effect.
BOOST_AUTO_TEST_CASE(sidestake_failed_save_without_reload_slot_clears_the_flag)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash;
    *(hash.begin()) = 0x5e;
    const CTxDestination dest = CKeyID(hash);
    const std::string address = EncodeDestination(dest);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // start clean

    const fs::path datadir = gArgs.GetArg("-datadir", "");
    BOOST_REQUIRE(!datadir.empty());
    fs::create_directories(datadir);
    gArgs.ClearPathCache();

    const std::vector<std::pair<std::string, util::SettingsValue>> clear_keys{
        {"sidestakeaddresses", util::SettingsValue{}},
        {"sidestakeallocations", util::SettingsValue{}},
        {"sidestakedescriptions", util::SettingsValue{}},
        {"sidestake_reload_probe", util::SettingsValue{}},
    };
    BOOST_REQUIRE(updateRwSettings(clear_keys));

    std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
    BOOST_REQUIRE(manager != nullptr);

    // Nothing is connected, so only the save itself can clear the flag it arms.
    {
        SettingsWriteBlocker block;
        BOOST_CHECK(manager->addLocal(address, 10.0, "no slot probe").status == interfaces::SideStakeEditStatus::OK);
        BOOST_CHECK(getRwSetting("sidestakeaddresses").isNull());
        BOOST_CHECK(registry.TryActive(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    }

    {
        boost::signals2::scoped_connection conn{uiInterface.RwSettingsUpdated_connect(
            [&registry] { registry.LoadLocalSideStakesFromConfig(); })};

        // No flag is left armed, so the first emission after connecting reloads.
        const uint64_t before = registry.GetLocalSideStakeRevision();
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"1"}));
        BOOST_CHECK_GT(registry.GetLocalSideStakeRevision(), before);
    }

    BOOST_REQUIRE(updateRwSettings(clear_keys));
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    BOOST_CHECK(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    BOOST_CHECK(getRwSetting("sidestake_reload_probe").isNull());
}

// A side-stake save that throws (dynamic settings disabled) must not leave the
// edit in effect either. The exception still reaches the caller, and with
// nothing connected to RwSettingsUpdated the save must clear the skip-flag it
// armed before it reloads.
BOOST_AUTO_TEST_CASE(sidestake_throwing_save_rolls_back_and_clears_the_flag)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash;
    *(hash.begin()) = 0x5f;
    const CTxDestination dest = CKeyID(hash);
    const std::string address = EncodeDestination(dest);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // start clean

    const fs::path datadir = gArgs.GetArg("-datadir", "");
    BOOST_REQUIRE(!datadir.empty());
    fs::create_directories(datadir);
    gArgs.ClearPathCache();

    const std::vector<std::pair<std::string, util::SettingsValue>> clear_keys{
        {"sidestakeaddresses", util::SettingsValue{}},
        {"sidestakeallocations", util::SettingsValue{}},
        {"sidestakedescriptions", util::SettingsValue{}},
        {"sidestake_reload_probe", util::SettingsValue{}},
    };
    BOOST_REQUIRE(updateRwSettings(clear_keys));

    std::unique_ptr<interfaces::SideStakeManager> manager = interfaces::MakeSideStakeManager();
    BOOST_REQUIRE(manager != nullptr);

    {
        // WriteSettingsFile() throws when GetSettingsPath() reads the settings
        // file as disabled, which takes a boolean false "settings" value. Set the
        // forced value directly, and erase it on every exit from this scope.
        bool had_forced = true;
        gArgs.LockSettings([&](util::Settings& s) { had_forced = s.forced_settings.count("settings") != 0; });
        BOOST_REQUIRE(!had_forced);
        struct ForcedSettingsEraser {
            ~ForcedSettingsEraser()
            {
                gArgs.LockSettings([](util::Settings& s) { s.forced_settings.erase("settings"); });
            }
        } eraser;
        gArgs.LockSettings([](util::Settings& s) { s.forced_settings["settings"] = false; });
        BOOST_REQUIRE(!gArgs.GetSettingsPath());

        // Nothing is connected, so only the save itself can clear the flag it arms.
        BOOST_CHECK_THROW(manager->addLocal(address, 10.0, "throw probe"), std::logic_error);
        BOOST_CHECK(getRwSetting("sidestakeaddresses").isNull());
        BOOST_CHECK(registry.TryActive(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    }

    // The forced value is erased now, so settings writes succeed again.
    {
        boost::signals2::scoped_connection conn{uiInterface.RwSettingsUpdated_connect(
            [&registry] { registry.LoadLocalSideStakesFromConfig(); })};

        // No flag is left armed, so the first emission after connecting reloads.
        const uint64_t before = registry.GetLocalSideStakeRevision();
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"1"}));
        BOOST_CHECK_GT(registry.GetLocalSideStakeRevision(), before);
    }

    BOOST_REQUIRE(updateRwSettings(clear_keys));
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    BOOST_CHECK(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    BOOST_CHECK(getRwSetting("sidestake_reload_probe").isNull());
}

// The start-up log names whether side staking is enabled and each active local
// side stake with its address, allocation and description.
BOOST_AUTO_TEST_CASE(local_side_stakes_are_logged_at_start)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash;
    *(hash.begin()) = 0x60;
    const CTxDestination dest = CKeyID(hash);
    const std::string address = EncodeDestination(dest);

    registry.NonContractDelete(dest, /*save_to_file=*/false); // start clean

    grc_test::ForcedArgGuard sidestaking("enablesidestaking", "1");

    // The count below is of this case's entry alone.
    BOOST_REQUIRE(registry.ActiveSideStakeEntries(GRC::SideStake::FilterFlag::LOCAL, true).empty());

    registry.NonContractAdd(GRC::LocalSideStake(dest,
                                                GRC::Allocation(0.10),
                                                "logged description",
                                                GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE),
                            /*save_to_file=*/false);

    std::vector<std::string> lines;
    {
        const auto callback = LogInstance().PushBackCallback([&lines](const std::string& s) { lines.push_back(s); });
        registry.LogLocalSideStakes();
        LogInstance().DeleteCallback(callback);
    }

    registry.NonContractDelete(dest, /*save_to_file=*/false);

    const auto logged = [&lines](const std::string& needle) {
        for (const std::string& line : lines) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    };

    BOOST_CHECK(logged("Local side stakes at start (side staking enabled): 1"));
    BOOST_CHECK(logged("Local side stake: " + address + " 10.0000% \"logged description\""));
}

// Feature B model level: ActiveAt judges the window on block time. Both bounds are
// optional (0 = unconstrained on that side) and both are inclusive.
BOOST_AUTO_TEST_CASE(local_side_stake_active_at_window)
{
    uint160 hash;
    *(hash.begin()) = 0x70;
    const CTxDestination dest = CKeyID(hash);

    const GRC::LocalSideStake unbounded(dest, GRC::Allocation(0.10), "",
                                        GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE);
    BOOST_CHECK(!unbounded.UsesNewFeatures());
    BOOST_CHECK(unbounded.ActiveAt(0));
    BOOST_CHECK(unbounded.ActiveAt(4000000000LL));

    const GRC::LocalSideStake window(dest, GRC::Allocation(0.10), "",
                                     GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                     1000, 2000, false);
    BOOST_CHECK(window.UsesNewFeatures());
    BOOST_CHECK(!window.ActiveAt(999));
    BOOST_CHECK(window.ActiveAt(1000));   // start inclusive
    BOOST_CHECK(window.ActiveAt(2000));   // end inclusive
    BOOST_CHECK(!window.ActiveAt(2001));

    const GRC::LocalSideStake started_only(dest, GRC::Allocation(0.10), "",
                                           GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                           1000, 0, false);
    BOOST_CHECK(!started_only.ActiveAt(999));
    BOOST_CHECK(started_only.ActiveAt(1000));
    BOOST_CHECK(started_only.ActiveAt(4000000000LL));

    const GRC::LocalSideStake ended_only(dest, GRC::Allocation(0.10), "",
                                         GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                         0, 2000, false);
    BOOST_CHECK(ended_only.ActiveAt(0));
    BOOST_CHECK(ended_only.ActiveAt(2000));
    BOOST_CHECK(!ended_only.ActiveAt(2001));

    // A remainder rule without dates still counts as a new-feature rule, and its
    // window is unconstrained.
    const GRC::LocalSideStake remainder_rule(dest, GRC::Allocation(0.0), "",
                                             GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                             0, 0, true);
    BOOST_CHECK(remainder_rule.UsesNewFeatures());
    BOOST_CHECK(remainder_rule.ActiveAt(123456));
}

// The trap this pins: the field editors rebuild the entry, so a window or remainder
// edit must not revert the other fields, and an allocation/description edit must not
// drop the new fields (the same regression class the original pair of
// preserves_other_fields cases pinned for description and allocation).
BOOST_AUTO_TEST_CASE(sidestake_new_setters_preserve_and_validate)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();
    uint160 hash;
    *(hash.begin()) = 0x71;
    const CTxDestination dest = CKeyID(hash);
    uint160 hash2;
    *(hash2.begin()) = 0x72;
    const CTxDestination dest2 = CKeyID(hash2);
    uint160 hash3;
    *(hash3.begin()) = 0x73;
    const CTxDestination dest3 = CKeyID(hash3);

    registry.NonContractDelete(dest, /*save_to_file=*/false);
    registry.NonContractDelete(dest2, /*save_to_file=*/false);

    registry.NonContractAdd(GRC::LocalSideStake(dest,
                                                GRC::Allocation(0.15),
                                                "keep",
                                                GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE,
                                                1000, 2000, false),
                            /*save_to_file=*/false);

    // An allocation edit preserves window and remainder.
    BOOST_REQUIRE(registry.NonContractSetAllocation(dest, GRC::Allocation(0.25), /*save_to_file=*/false));
    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 25.0, 1e-6);
        BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "keep");
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 1000);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 2000);
        BOOST_CHECK(!entries.front()->GetIsRemainder());
    }

    // A description edit preserves window and remainder.
    BOOST_REQUIRE(registry.NonContractSetDescription(dest, "kept", /*save_to_file=*/false));
    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 1000);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 2000);
    }

    // The window setter replaces only the window.
    BOOST_REQUIRE(registry.NonContractSetWindow(dest, 500, 2500, /*save_to_file=*/false));
    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 500);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 2500);
        BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "kept");
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 25.0, 1e-6);
    }

    // The remainder setter sets the flag, zeroes the percentage the flag obsoletes,
    // and preserves the rest.
    BOOST_REQUIRE(registry.NonContractSetRemainder(dest, true, /*save_to_file=*/false)
                == GRC::SideStakeRegistry::RemainderSetResult::OK);
    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_CHECK(entries.front()->GetIsRemainder());
        BOOST_CHECK_EQUAL(entries.front()->GetAllocation().ToPercent(), 0.0);
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 500);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 2500);
    }

    BOOST_CHECK(registry.HasRemainderRule());
    BOOST_CHECK(!registry.HasRemainderRule(&dest)); // excluding the only holder finds none

    // A second, non-remainder rule sees the first rule's flag with or without its
    // own exclusion.
    registry.NonContractAdd(GRC::LocalSideStake(dest2,
                                                GRC::Allocation(0.05),
                                                "other",
                                                GRC::LocalSideStake::LocalSideStakeStatus::ACTIVE),
                            /*save_to_file=*/false);
    BOOST_CHECK(registry.HasRemainderRule(&dest2));

    // A second rule cannot take the flag while the first holds it: the registry
    // enforces uniqueness inside its own critical section, not only in callers.
    BOOST_REQUIRE(registry.NonContractSetRemainder(dest2, true, /*save_to_file=*/false)
                == GRC::SideStakeRegistry::RemainderSetResult::DUPLICATE);
    {
        const auto entries = registry.Try(dest2, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK(!entries.front()->GetIsRemainder());
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 5.0, 1e-6);
    }

    // Clearing the flag leaves allocation 0: fail closed, until the owner sets one.
    BOOST_REQUIRE(registry.NonContractSetRemainder(dest, false, /*save_to_file=*/false)
                == GRC::SideStakeRegistry::RemainderSetResult::OK);
    BOOST_CHECK_EQUAL(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL)
                          .front()->GetAllocation().ToPercent(), 0.0);

    // Setters on a missing entry report failure rather than creating one.
    BOOST_CHECK(!registry.NonContractSetWindow(dest3, 0, 10, /*save_to_file=*/false));
    BOOST_CHECK(registry.NonContractSetRemainder(dest3, true, /*save_to_file=*/false)
                == GRC::SideStakeRegistry::RemainderSetResult::NOT_FOUND);

    registry.NonContractDelete(dest, /*save_to_file=*/false);
    registry.NonContractDelete(dest2, /*save_to_file=*/false);
}

namespace {
//! Write the sidestake read-write keys and reload through the connected signal,
//! mirroring sidestake_save_does_not_swallow_the_next_settings_reload: the probe
//! write first consumes a stale skip-flag so the reload below is responsive.
struct ReloadSettings {
    GRC::SideStakeRegistry& registry;
    boost::signals2::scoped_connection conn;
    bool armed;

    explicit ReloadSettings(GRC::SideStakeRegistry& reg)
        : registry(reg), conn(uiInterface.RwSettingsUpdated_connect(
              [this] { registry.LoadLocalSideStakesFromConfig(); })), armed(true)
    {
        BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"0"}));
    }

    void Apply(std::vector<std::pair<std::string, util::SettingsValue>> keys)
    {
        BOOST_REQUIRE(updateRwSettings(keys));
    }

    ~ReloadSettings()
    {
        BOOST_CHECK(updateRwSettings({{"sidestakeaddresses", util::SettingsValue{}},
                                      {"sidestakeallocations", util::SettingsValue{}},
                                      {"sidestakedescriptions", util::SettingsValue{}},
                                      {"sidestakenewrules", util::SettingsValue{}},
                                      {"sidestake_reload_probe", util::SettingsValue{}}}));
    }
};
} // anonymous namespace

// The sidestakenewrules channel end to end: rules load with their windows and the
// remainder flag, unreadable windows drop the rule (fail-closed — never permanent),
// and a save writes each rule back under its own key with the full field grammar.
BOOST_AUTO_TEST_CASE(sidestake_newrules_key_loads_drops_and_saves)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash_a; *(hash_a.begin()) = 0x74;
    uint160 hash_b; *(hash_b.begin()) = 0x75;
    uint160 hash_c; *(hash_c.begin()) = 0x76;
    uint160 hash_d; *(hash_d.begin()) = 0x77;
    uint160 hash_e; *(hash_e.begin()) = 0x78;
    const CTxDestination dest_a(hash_a), dest_b(hash_b), dest_c(hash_c), dest_d(hash_d), dest_e(hash_e);
    const std::string addr_a = EncodeDestination(dest_a);
    const std::string addr_b = EncodeDestination(dest_b);
    const std::string addr_c = EncodeDestination(dest_c);
    const std::string addr_d = EncodeDestination(dest_d);
    const std::string addr_e = EncodeDestination(dest_e);

    for (const auto& d : {dest_a, dest_b, dest_c, dest_d, dest_e}) {
        registry.NonContractDelete(d, /*save_to_file=*/false);
    }

    ReloadSettings reload{registry};

    reload.Apply({
        {"sidestakeaddresses", util::SettingsValue{addr_a}},
        {"sidestakeallocations", util::SettingsValue{"10"}},
        {"sidestakedescriptions", util::SettingsValue{"plain"}},
        {"sidestakenewrules", util::SettingsValue{
            addr_b + ":remaining:::charity drive," +
            addr_c + ":5:1000:2000:dated," +
            addr_d + ":15:notanumber:::broken," +
            addr_e + ":5:2000:1000:reversed"}},
    });

    // The legacy-list rule loads unchanged.
    {
        const auto entries = registry.Try(dest_a, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 10.0, 1e-6);
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 0);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 0);
        BOOST_CHECK(!entries.front()->GetIsRemainder());
    }
    // The remainder rule: allocation 0, flag set, description preserved.
    {
        const auto entries = registry.Try(dest_b, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK(entries.front()->GetIsRemainder());
        BOOST_CHECK_EQUAL(entries.front()->GetAllocation().ToPercent(), 0.0);
        BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "charity drive");
    }
    // The dated rule loads with its exact window.
    {
        const auto entries = registry.Try(dest_c, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 1000);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 2000);
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 5.0, 1e-6);
    }
    // Unreadable start and end-before-start are dropped, never applied permanent.
    BOOST_CHECK(registry.Try(dest_d, GRC::SideStake::FilterFlag::LOCAL).empty());
    BOOST_CHECK(registry.Try(dest_e, GRC::SideStake::FilterFlag::LOCAL).empty());

    // A save routes each rule back to its own key with the full grammar. The map
    // order is not fixed, so assert on membership rather than string position.
    BOOST_REQUIRE(registry.NonContractSetDescription(dest_a, "plain edited"));

    BOOST_CHECK_EQUAL(getRwSetting("sidestakeaddresses").getValStr(), addr_a);
    BOOST_CHECK_EQUAL(getRwSetting("sidestakeallocations").getValStr(), "10");
    BOOST_CHECK_EQUAL(getRwSetting("sidestakedescriptions").getValStr(), "plain edited");

    const std::string saved_rules = getRwSetting("sidestakenewrules").getValStr();
    BOOST_CHECK(saved_rules.find(addr_b + ":remaining:::charity drive") != std::string::npos);
    BOOST_CHECK(saved_rules.find(addr_c + ":5:1000:2000:dated") != std::string::npos);
    BOOST_CHECK(saved_rules.find(addr_d) == std::string::npos);
    BOOST_CHECK(saved_rules.find(addr_e) == std::string::npos);

    // Deleting the last new-feature rule clears the key's content (the key may
    // remain, empty — an older wallet keeps it verbatim and reads nothing).
    registry.NonContractDelete(dest_b, /*save_to_file=*/false);
    registry.NonContractDelete(dest_c, /*save_to_file=*/true);
    BOOST_CHECK_EQUAL(getRwSetting("sidestakenewrules").getValStr(), "");

    registry.NonContractDelete(dest_a, /*save_to_file=*/false);
}

// A wallet that never uses the new features must never gain the new key: the
// upgrade->downgrade round trip stays a no-op byte-for-byte on the settings file.
BOOST_AUTO_TEST_CASE(sidestake_feature_free_save_never_writes_the_new_key)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash; *(hash.begin()) = 0x79;
    const CTxDestination dest(hash);
    const std::string address = EncodeDestination(dest);
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    ReloadSettings reload{registry};

    // Pre-existing rules through the parallel lists, exactly as an old wallet wrote them.
    reload.Apply({
        {"sidestakeaddresses", util::SettingsValue{address}},
        {"sidestakeallocations", util::SettingsValue{"10"}},
        {"sidestakedescriptions", util::SettingsValue{"before edit"}},
    });
    BOOST_CHECK(getRwSetting("sidestakenewrules").isNull());

    // A new-wallet edit through the registry (the same save the editors call).
    BOOST_REQUIRE(registry.NonContractSetDescription(dest, "after edit"));

    BOOST_CHECK(getRwSetting("sidestakenewrules").isNull());
    BOOST_CHECK_EQUAL(getRwSetting("sidestakeaddresses").getValStr(), address);
    BOOST_CHECK_EQUAL(getRwSetting("sidestakeallocations").getValStr(), "10");
    BOOST_CHECK_EQUAL(getRwSetting("sidestakedescriptions").getValStr(), "after edit");

    registry.NonContractDelete(dest, /*save_to_file=*/true);
}

// Two remainder rules cannot coexist: the loader keeps the first and drops the
// second rather than leaving a wallet with two catch-all destinations.
BOOST_AUTO_TEST_CASE(sidestake_newrules_second_remainder_is_dropped)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash_b; *(hash_b.begin()) = 0x7a;
    uint160 hash_c; *(hash_c.begin()) = 0x7b;
    const CTxDestination dest_b(hash_b), dest_c(hash_c);
    const std::string addr_b = EncodeDestination(dest_b);
    const std::string addr_c = EncodeDestination(dest_c);

    registry.NonContractDelete(dest_b, /*save_to_file=*/false);
    registry.NonContractDelete(dest_c, /*save_to_file=*/false);

    ReloadSettings reload{registry};

    reload.Apply({
        {"sidestakenewrules", util::SettingsValue{
            addr_b + ":remaining:::first," + addr_c + ":remaining:::second"}},
    });

    {
        const auto entries = registry.Try(dest_b, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK(entries.front()->GetIsRemainder());
    }
    BOOST_CHECK(registry.Try(dest_c, GRC::SideStake::FilterFlag::LOCAL).empty());

    registry.NonContractDelete(dest_b, /*save_to_file=*/false);
}

// The remainder token is grammar of the sidestakenewrules channel only: the legacy
// parallel lists cannot create a remainder rule (fail closed via the numeric parse),
// on this wallet exactly as on an older one.
BOOST_AUTO_TEST_CASE(sidestake_legacy_channel_rejects_the_remainder_token)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash; *(hash.begin()) = 0x7d;
    const CTxDestination dest(hash);
    const std::string address = EncodeDestination(dest);
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    ReloadSettings reload{registry};

    reload.Apply({
        {"sidestakeaddresses", util::SettingsValue{address}},
        {"sidestakeallocations", util::SettingsValue{"remaining"}},
    });

    BOOST_CHECK(registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL).empty());
    BOOST_CHECK(!registry.HasRemainderRule());
}

// A rule demoted by a reload loses the remainder flag, and the persist never writes
// the token for an inactive rule: a suppressed catch-all cannot ride the all-status
// save back into the registry and outrank a newer remainder on the next reload.
BOOST_AUTO_TEST_CASE(sidestake_demoted_rule_loses_the_remainder_flag)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash_a; *(hash_a.begin()) = 0x7e;
    uint160 hash_b; *(hash_b.begin()) = 0x7f;
    const CTxDestination dest_a(hash_a), dest_b(hash_b);
    const std::string addr_a = EncodeDestination(dest_a);
    const std::string addr_b = EncodeDestination(dest_b);

    registry.NonContractDelete(dest_a, /*save_to_file=*/false);
    registry.NonContractDelete(dest_b, /*save_to_file=*/false);

    ReloadSettings reload{registry};

    reload.Apply({
        {"sidestakenewrules", util::SettingsValue{addr_a + ":remaining:::ghost"}},
    });
    BOOST_CHECK(registry.HasRemainderRule());

    // A reload that no longer contains A demotes the map entry to INACTIVE; B takes
    // the remainder in its place.
    reload.Apply({
        {"sidestakenewrules", util::SettingsValue{addr_b + ":remaining:::keeper"}},
    });

    // Force a save (a description edit through the same path the editors call) and
    // read what the persist writes for the demoted ghost.
    BOOST_REQUIRE(registry.NonContractSetDescription(dest_a, "ghost"));

    const std::string saved_new = getRwSetting("sidestakenewrules").getValStr();
    BOOST_CHECK(saved_new.find(addr_b + ":remaining:::keeper") != std::string::npos);
    BOOST_CHECK(saved_new.find(addr_a) == std::string::npos);

    // The ghost persists, if at all, as an inert rule — never as a destination.
    BOOST_CHECK_EQUAL(getRwSetting("sidestakeallocations").getValStr(), "0");

    registry.NonContractDelete(dest_a, /*save_to_file=*/false);
    registry.NonContractDelete(dest_b, /*save_to_file=*/true);
}

// Jim's upgrade requirement, first channel: rules that predate the features load
// unchanged through the legacy -sidestake channel too.
BOOST_AUTO_TEST_CASE(sidestake_legacy_channel_loads_unchanged)
{
    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    uint160 hash; *(hash.begin()) = 0x7c;
    const CTxDestination dest(hash);
    const std::string address = EncodeDestination(dest);
    registry.NonContractDelete(dest, /*save_to_file=*/false);

    ReloadSettings reload{registry};

    // No parallel lists: the legacy channel wins when they are absent.
    reload.Apply({
        {"sidestakeaddresses", util::SettingsValue{}},
        {"sidestakeallocations", util::SettingsValue{}},
        {"sidestakedescriptions", util::SettingsValue{}},
    });

    gArgs.ForceSetArg("-sidestake", address + ",30,legacy desc");
    BOOST_REQUIRE(updateRwSetting("sidestake_reload_probe", util::SettingsValue{"2"}));

    {
        const auto entries = registry.Try(dest, GRC::SideStake::FilterFlag::LOCAL);
        BOOST_REQUIRE_EQUAL(entries.size(), 1u);
        BOOST_CHECK_CLOSE(entries.front()->GetAllocation().ToPercent(), 30.0, 1e-6);
        BOOST_CHECK_EQUAL(entries.front()->GetDescription(), "legacy desc");
        BOOST_CHECK_EQUAL(entries.front()->GetStartTime(), 0);
        BOOST_CHECK_EQUAL(entries.front()->GetEndTime(), 0);
        BOOST_CHECK(!entries.front()->GetIsRemainder());
    }

    gArgs.ForceSetArg("-sidestake", "");
    registry.NonContractDelete(dest, /*save_to_file=*/false);
}

BOOST_AUTO_TEST_SUITE_END()

namespace {
//! A mandatory sidestake contract in the form addkey builds: contract v3, payload v1.
GRC::Contract MakeSideStakeContract(const GRC::ContractAction action,
                                    const CTxDestination& destination,
                                    const GRC::Allocation& allocation)
{
    return GRC::MakeContract<GRC::SideStakePayload>(
                uint32_t {3},
                action,
                uint32_t {1},
                destination,
                allocation,
                std::string {},
                GRC::MandatorySideStake::MandatorySideStakeStatus::MANDATORY);
}

//! A destination built from a hash rather than a literal address, so the test does not depend on chain params.
CTxDestination SideStakeDestination(const unsigned char first_byte)
{
    uint160 hash;
    *(hash.begin()) = first_byte;
    return CKeyID(hash);
}

//! The registry's verdict on a contract that would be mined at \p height, through the mempool path (which judges
//! at nBestHeight + 1) and through the block path.
struct SideStakeVerdict
{
    bool mempool = false;
    int mempool_dos = 0;
    bool block = false;
    int block_dos = 0;
};

SideStakeVerdict JudgeSideStakeAt(const GRC::Contract& contract, const int height)
{
    LOCK(cs_main);

    GRC::SideStakeRegistry& registry = GRC::GetSideStakeRegistry();

    CMutableTransaction mtx;
    mtx.vContracts.push_back(contract);
    const CTransaction tx(mtx);

    SideStakeVerdict verdict;

    nBestHeight = height - 1;
    verdict.mempool = registry.Validate(contract, tx, verdict.mempool_dos);

    CBlockIndex index {};
    index.nHeight = height;
    verdict.block = registry.BlockValidate({contract, tx, &index}, verdict.block_dos);

    return verdict;
}

//! Commit a mandatory sidestake to the registry as connecting a block at \p height would.
void CommitSideStake(const CTxDestination& destination, const GRC::Allocation& allocation, const int height)
{
    LOCK(cs_main);

    const GRC::Contract contract = MakeSideStakeContract(GRC::ContractAction::ADD, destination, allocation);

    CMutableTransaction mtx;
    mtx.vContracts.push_back(contract);
    const CTransaction tx(mtx);

    CBlockIndex index {};
    index.nHeight = height;

    GRC::GetSideStakeRegistry().Add({contract, tx, &index});
}

//! Check the verdict on both paths: a pass on both, or a refusal with DoS 25 on both.
void ExpectSideStakeVerdict(const GRC::Contract& contract, const int height, const bool pass, const std::string& what)
{
    const SideStakeVerdict verdict = JudgeSideStakeAt(contract, height);

    if (pass) {
        BOOST_CHECK_MESSAGE(verdict.mempool && verdict.block, what);
    } else {
        BOOST_CHECK_MESSAGE(!verdict.mempool && verdict.mempool_dos == 25, what << " (mempool)");
        BOOST_CHECK_MESSAGE(!verdict.block && verdict.block_dos == 25, what << " (block)");
    }
}

// Heights above BlockV13Height (the unit tests run on main params), which the sidestake block path requires.
constexpr int V15_TEST_HEIGHT = 4'200'000;
constexpr int BELOW_V15 = V15_TEST_HEIGHT - 1;
} // namespace

BOOST_AUTO_TEST_SUITE(sidestake_v15_validation_tests,
                      *boost::unit_test::fixture<grc_test::RegistryResetFor<GRC::ContractType::SIDESTAKE>>())

// From v15 a mandatory sidestake ADD needs a positive allocation whose reduced denominator divides 10000, which is
// what Allocation(double) builds. The same contracts pass below v15, a REMOVE is unaffected, and the reduction is
// computed from the pair rather than taken from the simplified flag the wire carries.
BOOST_AUTO_TEST_CASE(sidestake_v15_allocation_rules)
{
    grc_test::StateGuard state_guard; // nBestHeight
    grc_test::V15HeightGuard v15(V15_TEST_HEIGHT);

    const CTxDestination destination = SideStakeDestination(0x31);

    for (const auto& [num, den] : std::vector<std::pair<int64_t, int64_t>> {{1, 7}, {1, 9}, {0, 1}}) {
        const GRC::Contract contract = MakeSideStakeContract(GRC::ContractAction::ADD, destination, GRC::Allocation(num, den));

        const SideStakeVerdict before = JudgeSideStakeAt(contract, BELOW_V15);
        BOOST_CHECK_MESSAGE(before.mempool && before.block, "ADD " << num << "/" << den << " below v15");

        const SideStakeVerdict after = JudgeSideStakeAt(contract, V15_TEST_HEIGHT);
        BOOST_CHECK_MESSAGE(!after.mempool && after.mempool_dos == 25, "ADD " << num << "/" << den << " mempool at v15");
        BOOST_CHECK_MESSAGE(!after.block && after.block_dos == 25, "ADD " << num << "/" << den << " block at v15");
    }

    for (const auto& [num, den] : std::vector<std::pair<int64_t, int64_t>> {{1, 10}, {25, 10000}, {2, 20}}) {
        const GRC::Contract contract = MakeSideStakeContract(GRC::ContractAction::ADD, destination, GRC::Allocation(num, den));

        for (const int height : {BELOW_V15, V15_TEST_HEIGHT}) {
            const SideStakeVerdict verdict = JudgeSideStakeAt(contract, height);
            BOOST_CHECK_MESSAGE(verdict.mempool && verdict.block, "ADD " << num << "/" << den << " at " << height);
        }
    }

    const GRC::Contract remove = MakeSideStakeContract(GRC::ContractAction::REMOVE, destination, GRC::Allocation(0, 1));

    for (const int height : {BELOW_V15, V15_TEST_HEIGHT}) {
        const SideStakeVerdict verdict = JudgeSideStakeAt(remove, height);
        BOOST_CHECK_MESSAGE(verdict.mempool && verdict.block, "REMOVE 0/1 at " << height);
    }

    // 2/20000 with the simplified flag set: a pair whose own denominator does not divide 10000 but whose reduced
    // one does. Read from bytes, because no constructor sets the flag against the pair.
    CDataStream wire(SER_NETWORK, PROTOCOL_VERSION);
    wire << int64_t {2} << int64_t {20000} << true;
    GRC::Allocation lying_flag;
    wire >> lying_flag;
    BOOST_REQUIRE(lying_flag.IsSimplified());

    const SideStakeVerdict verdict = JudgeSideStakeAt(
        MakeSideStakeContract(GRC::ContractAction::ADD, destination, lying_flag), V15_TEST_HEIGHT);
    BOOST_CHECK_MESSAGE(verdict.mempool && verdict.block, "ADD 2/20000 with the flag set at v15");
}


// The total check counts each destination once from v15: an ADD for a destination that already has an active
// allocation is judged on the total it would leave, and a REMOVE never raises the total. Below v15 the old check
// stands, which adds the contract's allocation to the active total whatever the action or destination.
BOOST_AUTO_TEST_CASE(sidestake_v15_total_counts_destination_once)
{
    grc_test::StateGuard state_guard; // nBestHeight
    grc_test::V15HeightGuard v15(V15_TEST_HEIGHT);

    const CTxDestination a = SideStakeDestination(0x41);
    const CTxDestination b = SideStakeDestination(0x42);
    const CTxDestination c = SideStakeDestination(0x43);
    const int committed_at = 4'000'000;

    {
        // Active: A 1/10.
        grc_test::RegistryReset reset({GRC::ContractType::SIDESTAKE});
        CommitSideStake(a, GRC::Allocation(1, 10), committed_at);

        const GRC::Contract raise_a = MakeSideStakeContract(GRC::ContractAction::ADD, a, GRC::Allocation(1, 5));
        ExpectSideStakeVerdict(raise_a, BELOW_V15, false, "raise A to 1/5 below v15 (counts 3/10)");
        ExpectSideStakeVerdict(raise_a, V15_TEST_HEIGHT, true, "raise A to 1/5 at v15 (leaves 1/5)");

        const GRC::Contract add_b = MakeSideStakeContract(GRC::ContractAction::ADD, b, GRC::Allocation(1, 5));
        ExpectSideStakeVerdict(add_b, BELOW_V15, false, "add B 1/5 below v15 (3/10)");
        ExpectSideStakeVerdict(add_b, V15_TEST_HEIGHT, false, "add B 1/5 at v15 (3/10)");

        // Landing exactly on the 1/4 ceiling is allowed.
        const GRC::Contract add_b_to_ceiling = MakeSideStakeContract(GRC::ContractAction::ADD, b, GRC::Allocation(3, 20));
        ExpectSideStakeVerdict(add_b_to_ceiling, BELOW_V15, true, "add B 3/20 below v15 (exactly 1/4)");
        ExpectSideStakeVerdict(add_b_to_ceiling, V15_TEST_HEIGHT, true, "add B 3/20 at v15 (exactly 1/4)");

        const GRC::Contract raise_a_to_ceiling = MakeSideStakeContract(GRC::ContractAction::ADD, a, GRC::Allocation(1, 4));
        ExpectSideStakeVerdict(raise_a_to_ceiling, BELOW_V15, false, "raise A to 1/4 below v15 (counts 7/20)");
        ExpectSideStakeVerdict(raise_a_to_ceiling, V15_TEST_HEIGHT, true, "raise A to 1/4 at v15 (leaves exactly 1/4)");
    }

    {
        // Active: A 1/10, B 1/10.
        grc_test::RegistryReset reset({GRC::ContractType::SIDESTAKE});
        CommitSideStake(a, GRC::Allocation(1, 10), committed_at);
        CommitSideStake(b, GRC::Allocation(1, 10), committed_at);

        const GRC::Contract remove_a_carrying = MakeSideStakeContract(GRC::ContractAction::REMOVE, a, GRC::Allocation(1, 10));
        ExpectSideStakeVerdict(remove_a_carrying, BELOW_V15, false, "remove A carrying 1/10 below v15 (counts 3/10)");
        ExpectSideStakeVerdict(remove_a_carrying, V15_TEST_HEIGHT, true, "remove A carrying 1/10 at v15");

        const GRC::Contract remove_a = MakeSideStakeContract(GRC::ContractAction::REMOVE, a, GRC::Allocation(0, 1));
        ExpectSideStakeVerdict(remove_a, BELOW_V15, true, "remove A with 0 below v15");
        ExpectSideStakeVerdict(remove_a, V15_TEST_HEIGHT, true, "remove A with 0 at v15");
    }

    {
        // Active: A 1/10, B 3/20, exactly the 1/4 ceiling.
        grc_test::RegistryReset reset({GRC::ContractType::SIDESTAKE});
        CommitSideStake(a, GRC::Allocation(1, 10), committed_at);
        CommitSideStake(b, GRC::Allocation(3, 20), committed_at);

        const GRC::Contract remove_a = MakeSideStakeContract(GRC::ContractAction::REMOVE, a, GRC::Allocation(0, 1));
        ExpectSideStakeVerdict(remove_a, V15_TEST_HEIGHT, true, "remove A with 0 at the ceiling at v15");

        // addkey puts whatever allocation it is given on a REMOVE. Not judged on the total from v15.
        const GRC::Contract remove_a_large = MakeSideStakeContract(GRC::ContractAction::REMOVE, a, GRC::Allocation(1, 5));
        ExpectSideStakeVerdict(remove_a_large, BELOW_V15, false, "remove A carrying 1/5 at the ceiling below v15");
        ExpectSideStakeVerdict(remove_a_large, V15_TEST_HEIGHT, true, "remove A carrying 1/5 at the ceiling at v15");

        const GRC::Contract add_c = MakeSideStakeContract(GRC::ContractAction::ADD, c, GRC::Allocation(1, 10000));
        ExpectSideStakeVerdict(add_c, BELOW_V15, false, "add C 1/10000 at the ceiling below v15");
        ExpectSideStakeVerdict(add_c, V15_TEST_HEIGHT, false, "add C 1/10000 at the ceiling at v15");
    }
}

BOOST_AUTO_TEST_SUITE_END()
