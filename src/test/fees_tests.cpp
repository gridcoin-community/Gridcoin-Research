// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "policy/fees.h"

#include <boost/test/unit_test.hpp>

#include <limits>
#include <vector>

BOOST_AUTO_TEST_SUITE(fees_tests)

// FeeRate compares fee / size as the exact ratio, in integers.

BOOST_AUTO_TEST_CASE(equal_ratios_are_equal_rates)
{
    BOOST_CHECK((FeeRate{1, 2} == FeeRate{2, 4}));
    BOOST_CHECK((!(FeeRate{1, 2} < FeeRate{2, 4})));
    BOOST_CHECK((!(FeeRate{2, 4} < FeeRate{1, 2})));
    BOOST_CHECK((FeeRate{0, 1} == FeeRate{0, 250}));
    BOOST_CHECK((FeeRate{1, 3} != FeeRate{1, 2}));
}

BOOST_AUTO_TEST_CASE(a_rate_exactly_at_a_floor_is_not_below_it)
{
    // 137751 satoshi over 340 bytes is exactly 405150 satoshi per 1000 bytes.
    // Worked out as 137751 / (340 / 1000.0) in a 64-bit double (x86_64, ARM),
    // it comes out just under 405150.
    BOOST_CHECK((FeeRate{137751, 340} == FeeRate{405150, 1000}));
    BOOST_CHECK((FeeRate{137750, 340} < FeeRate{405150, 1000}));
    BOOST_CHECK((FeeRate{137752, 340} > FeeRate{405150, 1000}));
}

BOOST_AUTO_TEST_CASE(it_separates_rates_a_double_cannot)
{
    // 2e17 and 2e17 + 1 satoshi over 1000 bytes differ by 0.001 satoshi per
    // byte. A 64-bit double near 2e14 resolves only 1/32.
    const CAmount fee = 200000000000000000;

    BOOST_CHECK((FeeRate{fee, 1000} < FeeRate{fee + 1, 1000}));
    BOOST_CHECK((FeeRate{fee + 1, 1000} > FeeRate{fee, 1000}));

    // The same fee over one byte more is a lower rate.
    BOOST_CHECK((FeeRate{fee, 1001} < FeeRate{fee, 1000}));
}

BOOST_AUTO_TEST_CASE(negative_fees_order_below_zero)
{
    BOOST_CHECK((FeeRate{-1, 2} < FeeRate{-1, 3})); // -0.5 < -0.333...
    BOOST_CHECK((FeeRate{-3, 2} < FeeRate{-1, 1})); // -1.5 < -1
    BOOST_CHECK((FeeRate{-1, 1} < FeeRate{0, 5}));
    BOOST_CHECK((FeeRate{-2, 4} == FeeRate{-1, 2}));
}

BOOST_AUTO_TEST_CASE(extreme_fees_and_sizes_do_not_overflow)
{
    const CAmount max = std::numeric_limits<CAmount>::max();
    const CAmount min = std::numeric_limits<CAmount>::min();
    const unsigned int big = std::numeric_limits<unsigned int>::max();

    BOOST_CHECK((FeeRate{max - 1, big} < FeeRate{max, big}));
    BOOST_CHECK((FeeRate{min, big} < FeeRate{min + 1, big}));
    BOOST_CHECK((FeeRate{min, 1} < FeeRate{max, 1}));

    // Cross-multiplying the fees by the sizes would overflow here and get
    // both of these wrong.
    BOOST_CHECK((FeeRate{max, 4} < FeeRate{max, 3}));
    BOOST_CHECK((FeeRate{min, 3} < FeeRate{min, 4}));

    // The same fee over fewer bytes: a higher rate when the fee is positive,
    // a lower one when it is negative.
    BOOST_CHECK((FeeRate{max, big} < FeeRate{max, big - 1}));
    BOOST_CHECK((FeeRate{min, big - 1} < FeeRate{min, big}));
}

BOOST_AUTO_TEST_CASE(it_is_a_strict_weak_order)
{
    const FeeRate third{1, 3};
    const FeeRate also_third{2, 6};
    const FeeRate half{1, 2};

    BOOST_CHECK(!(third < third));
    BOOST_CHECK(third < half);
    BOOST_CHECK(!(half < third));

    // Equal rates order the same way against a third rate.
    BOOST_CHECK(also_third < half);
    BOOST_CHECK(!(half < also_third));
}

BOOST_AUTO_TEST_CASE(max_tx_fee_rate_is_the_absurd_multiple_of_the_send_base_fee)
{
    BOOST_CHECK_EQUAL(ABSURD_FEE_MULTIPLIER, 100);
    BOOST_CHECK_EQUAL(MaxTxFeeRate(), 100 * GetBaseFee(CTransaction(), GMF_SEND));
    BOOST_CHECK_EQUAL(MaxTxFeeRate(), CAmount{10000000});
}

// Every byte of a transaction is paid for, its signature section's included, at the same price a
// byte. The price rises as a block's body approaches full, and a section is no part of the body: a
// transaction whose bytes are mostly its section does not pay the raised price that a transaction of
// the same size without one pays.
BOOST_AUTO_TEST_CASE(a_section_is_paid_for_and_is_not_counted_toward_the_blocks_fill)
{
    // A base part a little over 94,000 bytes and a section that brings the whole to some 253,000.
    const std::vector<unsigned char> output_script(94000, 0x61);
    const std::vector<unsigned char> shown_script(159000, 0x61);

    CMutableTransaction plain;
    plain.nVersion = 3;
    plain.vin.resize(1);
    plain.vout.emplace_back(COIN, CScript(output_script.begin(), output_script.end()));

    TxShownScriptAddress shown;
    shown.script = CScript(shown_script.begin(), shown_script.end());

    CMutableTransaction with_section = plain;
    with_section.sig_section.emplace();
    with_section.sig_section->addresses.emplace_back(shown);

    const unsigned int base_bytes = GetSerializeSize(plain, SER_NETWORK, PROTOCOL_VERSION);
    const unsigned int whole_bytes = GetSerializeSize(with_section, SER_NETWORK, PROTOCOL_VERSION);

    BOOST_REQUIRE_LT(1000 + base_bytes, MAX_BLOCK_SIZE_GEN / 2);
    BOOST_REQUIRE_GE(1000 + whole_bytes, MAX_BLOCK_SIZE_GEN / 2);
    BOOST_REQUIRE_LT(1000 + whole_bytes, MAX_BLOCK_SIZE_GEN);

    const CAmount base_fee = GetBaseFee(CTransaction(plain), GMF_RELAY);
    const CAmount by_the_byte = (1 + static_cast<CAmount>(whole_bytes) / 1000) * base_fee;

    // With the section: every byte at the plain price.
    BOOST_CHECK_EQUAL(GetMinFee(CTransaction(with_section), 1000, GMF_RELAY, whole_bytes), by_the_byte);

    // The same count of bytes in a transaction with no section fills half a generated block, and
    // pays the raised price, as before.
    const CAmount raised = by_the_byte * (MAX_BLOCK_SIZE_GEN / (MAX_BLOCK_SIZE_GEN - (1000 + whole_bytes)));

    BOOST_REQUIRE_GT(raised, by_the_byte);
    BOOST_CHECK_EQUAL(GetMinFee(CTransaction(plain), 1000, GMF_RELAY, whole_bytes), raised);

    // The base part alone, with and without the section's bytes held: the same.
    BOOST_CHECK_EQUAL(GetMinFee(CTransaction(plain), 1000, GMF_RELAY, base_bytes),
                      (1 + static_cast<CAmount>(base_bytes) / 1000) * base_fee);

    // A size given that is smaller than the section, as a caller with an estimate may give: the
    // body's size is then none, and nothing is below it.
    BOOST_CHECK_EQUAL(GetMinFee(CTransaction(with_section), 1000, GMF_RELAY, 5000), (1 + 5) * base_fee);

    // The miner's test gives the block's running body size and no bytes: unchanged by a section.
    BOOST_CHECK_EQUAL(GetMinFee(CTransaction(with_section), 100000, GMF_BLOCK), GetMinFee(CTransaction(plain), 100000, GMF_BLOCK));
}

BOOST_AUTO_TEST_SUITE_END()
