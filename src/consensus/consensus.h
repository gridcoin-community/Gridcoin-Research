#ifndef BITCOIN_CONSENSUS_CONSENSUS_H
#define BITCOIN_CONSENSUS_CONSENSUS_H

#include "amount.h"

static const int LAST_POW_BLOCK = 2050;
static const int CONSENSUS_LOOKBACK = 5;  //Amount of blocks to go back from best block, to avoid counting forked blocks
static const int BLOCK_GRANULARITY = 10;  //Consensus block divisor
static const int TALLY_GRANULARITY = BLOCK_GRANULARITY;

/** The maximum allowed size for a serialized block, in bytes (network rule) */
static const unsigned int MAX_BLOCK_SIZE = 1000000;
/** The most bytes the signature sections of one block's transactions may take together, each measured with
 *  the two bytes of its marker (block version 16). One transaction's section is held to the same figure.
 *  A block's body, which MAX_BLOCK_SIZE bounds, is measured without them. */
static const unsigned int MAX_BLOCK_SIGSECTION_SIZE = 8000000;
/** The most bytes a block of any version is written in. From block version 15 a superblock is measured apart from
 *  the rest of its block, each against a bound of its own, so a block can take the two bounds together. The
 *  superblock's bound is GRC::Superblock::MAX_SIZE, and validation.cpp holds this figure to the two. A reader that
 *  sizes a block with no height at hand uses it. */
static const unsigned int MAX_BLOCK_SERIALIZED_SIZE = MAX_BLOCK_SIZE + 4000000;
/** Target Blocks Per day */
static const unsigned int BLOCKS_PER_DAY = 1000;
/** The maximum size for mined blocks */
static const unsigned int MAX_BLOCK_SIZE_GEN = MAX_BLOCK_SIZE/2;
/** The maximum size for transactions we're willing to relay/mine **/
static const unsigned int MAX_STANDARD_TX_SIZE = MAX_BLOCK_SIZE_GEN/5;
/** The maximum allowed number of signature check operations in a block (network rule) */
static const unsigned int MAX_BLOCK_SIGOPS = MAX_BLOCK_SIZE/50;
/** The maximum number of orphan transactions kept in memory */
static const unsigned int MAX_ORPHAN_TRANSACTIONS = MAX_BLOCK_SIZE/100;
/** The most bytes of an orphan transaction's base part: the whole of a transaction with no signature section */
static const unsigned int MAX_ORPHAN_TX_BASE_SIZE = 5000;
/** The most bytes of all orphan transactions kept in memory, their signature sections included. It is what
 * MAX_ORPHAN_TRANSACTIONS of the largest base part come to, so transactions with no section are bounded by
 * their count before they reach it. */
static const uint64_t MAX_ORPHAN_TRANSACTIONS_SIZE = uint64_t{MAX_ORPHAN_TRANSACTIONS} * MAX_ORPHAN_TX_BASE_SIZE;
/** The maximum number of entries in an 'inv' protocol message */
static const unsigned int MAX_INV_SZ = 50000;
/** Fees smaller than this (in satoshi) are considered zero fee (for transaction creation) */
static const CAmount MIN_TX_FEE = 10000;
/** Fees smaller than this (in satoshi) are considered zero fee (for relaying) */
static const CAmount MIN_RELAY_TX_FEE = MIN_TX_FEE;

#endif // BITCOIN_CONSENSUS_CONSENSUS_H
