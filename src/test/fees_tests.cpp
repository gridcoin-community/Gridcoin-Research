// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "policy/fees.h"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <limits>
#include <string>
#include <utility>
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

// GetPayFee and GetSendFee hold the fee rule a wallet send pays: the larger
// of GetMinFee's send-mode minimum and the configured fee per kB times
// (1 + nBytes / 1000), the formula the wallet and RPC call sites wrote out.

BOOST_AUTO_TEST_CASE(wallet_send_fee_matches_the_inline_formula)
{
    const CTransaction current;

    CMutableTransaction v1_mtx;
    v1_mtx.nVersion = 1;
    const CTransaction v1(v1_mtx);

    CMutableTransaction outputs_mtx;
    outputs_mtx.vout.emplace_back(CENT - 1, CScript());
    outputs_mtx.vout.emplace_back(COIN, CScript());
    const CTransaction outputs(outputs_mtx);

    BOOST_REQUIRE_EQUAL(current.nVersion, 2);
    BOOST_REQUIRE_EQUAL(v1.nVersion, 1);
    BOOST_REQUIRE_EQUAL(outputs.nVersion, 2);

    // Either side of the 1000-byte steps, of the block-size surcharge (from
    // 249000 bytes at a block size of 1000) and of MAX_MONEY (from 499000).
    const std::vector<int64_t> sizes{0, 1, 999, 1000, 1001, 99999, 248999, 249000, 498999, 499000};
    const std::vector<CAmount> rates{0, MIN_TX_FEE * 10, 5 * CENT};
    const std::vector<std::pair<std::string, const CTransaction*>> txs{
        {"current version", &current},
        {"version 1", &v1},
        {"a sub-CENT and a one-coin output", &outputs}};

    for (const CAmount fee_per_kb : rates) {
        for (const int64_t nBytes : sizes) {
            const CAmount pay = fee_per_kb * (1 + nBytes / 1000);

            for (const auto& [name, tx] : txs) {
                BOOST_TEST_CONTEXT("fee_per_kb " << fee_per_kb << ", nBytes " << nBytes << ", " << name) {
                    BOOST_CHECK_EQUAL(GetPayFee(fee_per_kb, nBytes), pay);
                    BOOST_CHECK_EQUAL(GetSendFee(fee_per_kb, nBytes, *tx),
                                      std::max(GetMinFee(*tx, 1000, GMF_SEND, nBytes), pay));
                }
            }

            // The default is a current-version transaction, and the outputs
            // of a current-version transaction do not change its fee.
            BOOST_TEST_CONTEXT("fee_per_kb " << fee_per_kb << ", nBytes " << nBytes << ", defaults") {
                BOOST_CHECK_EQUAL(GetSendFee(fee_per_kb, nBytes), GetSendFee(fee_per_kb, nBytes, CTransaction()));
                BOOST_CHECK_EQUAL(GetSendFee(fee_per_kb, nBytes, outputs), GetSendFee(fee_per_kb, nBytes, current));
            }
        }
    }

    // The same rule in numbers: a current-version send pays at least 0.001
    // times (1 + nBytes / 1000) and a version-1 send a tenth of that; a
    // configured 0.05 per kB over 1001 bytes pays it twice; at 249000 bytes
    // the surcharge doubles the minimum, and from 499000 the fee is MAX_MONEY.
    BOOST_CHECK_EQUAL(GetSendFee(0, 0), CAmount{100000});
    BOOST_CHECK_EQUAL(GetSendFee(0, 1000, v1), CAmount{20000});
    BOOST_CHECK_EQUAL(GetSendFee(5 * CENT, 1001), 10 * CENT);
    BOOST_CHECK_EQUAL(GetSendFee(0, 249000), CAmount{2 * 250 * 100000});
    BOOST_CHECK_EQUAL(GetSendFee(0, 499000), MAX_MONEY);
}

BOOST_AUTO_TEST_SUITE_END()
