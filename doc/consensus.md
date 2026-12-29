# Gridcoin Consensus Rules Reference

This document is the single authoritative reference for all consensus rules
that apply to block and transaction validation in the Gridcoin network. Rules
are organized by block version and are **cumulative** — each version inherits
all prior rules unless explicitly changed.

> **Scope.** A "consensus rule" is any rule whose violation causes a block or
> transaction to be rejected by a validating node. This includes block
> structure, coinstake validation, contract validation, reward calculation, the
> staking kernel, and script verification.
>
> **Source files cited.** Each section references the authoritative source.
> When reviewing this document, cross-check against those files to confirm
> that values have not been updated since the last revision of this document.

---

## Table of Contents

1. [Consensus Parameters Reference](#1-consensus-parameters-reference)
2. [General Constants](#2-general-constants)
3. [Pre-v8 Era (Genesis through Block Version 7)](#3-pre-v8-era)
4. [Block Version 8 — PoS Kernel Overhaul](#4-block-version-8)
5. [Block Version 9 — Superblock Quorum](#5-block-version-9)
6. [Block Version 10 — Constant Block Reward](#6-block-version-10)
7. [Block Version 11 — Contract System and Snapshot Accrual](#7-block-version-11)
8. [Block Version 12 — Manual Research Claims](#8-block-version-12)
9. [Block Version 13 — Mandatory Sidestakes and Configurable Parameters](#9-block-version-13)
10. [Block Version 14 — Script Timelocks and V3 Beacons](#10-block-version-14)
11. [Block Version 15 — Block Spacing, Stricter Validation and On-Chain Pool Registration](#11-block-version-15)
12. [Cross-Cutting Consensus Rules](#12-cross-cutting-consensus-rules)
13. [Coinstake Output Structure Summary](#13-coinstake-output-structure-summary)
14. [Contract Payload Version Matrix](#14-contract-payload-version-matrix)
15. [Reward Formula Summary](#15-reward-formula-summary)
16. [Block Version 16 — Post-Quantum Addresses and Signatures](#16-block-version-16)

---

## 1. Consensus Parameters Reference

All height-gated parameters are defined in `Consensus::Params` (`src/consensus/params.h`)
and initialized for each network in `src/chainparams.cpp`. Helper predicates are
in `src/chainparams.h`.

### Height Gates

| Parameter | Mainnet | Testnet | Helper Function |
|---|---|---|---|
| `ProtocolV2Height` | 85,400 | 2,060 | `IsProtocolV2()` (> height) |
| `ResearchAgeHeight` | 364,501 | 36,501 | `IsResearchAgeEnabled()` (>= height) |
| `BlockV8Height` | 1,010,000 | 311,999 | `IsV8Enabled()` (> height) |
| `BlockV9Height` | 1,144,000 | 399,000 | `IsV9Enabled()` (>= height) |
| `BlockV9TallyHeight` | 1,144,120 | 399,120 | `IsV9Enabled_Tally()` (>= height) |
| `BlockV10Height` | 1,420,000 | 629,409 | `IsV10Enabled()` (>= height) |
| `BlockV11Height` | 2,053,000 | 1,301,500 | `IsV11Enabled()` (>= height) |
| `BlockV12Height` | 2,671,700 | 1,871,830 | `IsV12Enabled()` (>= height) |
| `BlockV13Height` | 3,989,800 | 2,870,000 | `IsV13Enabled()` (>= height) |
| `BlockV14Height` | 3,990,000 | 3,126,500 | `IsV14Enabled()` (>= height) |
| `BlockV15Height` | _not yet activated_ | 3,355,000 | `IsV15Enabled()` (>= height) |
| `BlockV16Height` | _not yet activated_ | _not yet activated_ | `IsV16Enabled()` (>= height) |
| `PollV3Height` | 2,671,700 | 1,944,820 | `IsPollV3Enabled()` (>= height) |
| `ProjectV2Height` | 2,671,700 | 1,944,820 | `IsProjectV2Enabled()` (>= height) |
| `ProjectV4Height` | 3,989,800 | 2,870,000 | `IsProjectV4Enabled()` (>= height) |
| `SuperblockV3Height` | 3,989,800 | 2,870,000 | `IsSuperblockV3Enabled()` (>= height) |
| `AutoGreylistAuditHeight` | 3,989,800 | 3,111,000 | `IsAutoGreylistAuditEnabled()` (>= height) |
| `AutoGreylistDeepCopyHeight` | _not yet activated_ | 3,355,000 | `IsAutoGreylistDeepCopyEnabled()` (>= height) |
| `AutoGreylistTotalCreditFixHeight` | _not yet activated_ | 3,355,000 | `IsAutoGreylistTotalCreditFixEnabled()` (>= height) |
| `AutoGreylistRedesignHeight` | _not yet activated_ | 3,355,000 | `IsAutoGreylistRedesignEnabled()` (>= height) |
| `PollMultiAddressHeight` | _not yet activated_ | 3,355,000 | `IsPollMultiAddressEnabled()` (>= height) |
| `MessageContractDisableHeight` | _not yet activated_ | 3,355,000 | `IsMessageContractEnabled()` (< height) |

> **Note:** "not yet activated" means that network's chain parameters set the
> height to `std::numeric_limits<int>::max()`, so the gate never opens there.
> Every row marked that way is on mainnet, and `BlockV16Height` is marked
> that way on testnet as well. The feature is present in code.
> Where a hidden height override exists, regtest can set the height with it.
> The overrides are ignored on mainnet and testnet.
>
> `BlockV15Height`, `PollMultiAddressHeight`, `MessageContractDisableHeight`
> and the three `AutoGreylist...Height` rows are set together, to one height,
> by the release that schedules block version 15 on a network (see
> [Section 11](#11-block-version-15)). On testnet that height is 3,355,000.

### Non-Height Parameters

Although these are not height gates themselves, each parameter becomes
consensus-critical at a specific block version activation height. The
"Active At" column indicates the height gate that activates the parameter.

| Parameter | Value | Active At | Notes |
|---|---|---|---|
| `DefaultConstantBlockReward` | 10 GRC | `BlockV10Height` | Overridable by `"blockreward1"` protocol entry; configurable range widens at `BlockV13Height` |
| `ConstantBlockRewardFloor` | 0 GRC | `BlockV13Height` | Lower clamp for configurable CBR (pre-v13: floor is 0 with narrower ceiling) |
| `ConstantBlockRewardCeiling` | 500 GRC | `BlockV13Height` | Upper clamp for configurable CBR (pre-v13: ceiling is 2× default = 20 GRC) |
| `InitialMRCFeeFractionPostZeroInterval` | 2/5 (40%) | `BlockV12Height` | Fee fraction for MRCs immediately after zero-payment interval |
| `MRCZeroPaymentInterval` | 14 days (mainnet), 10 min (testnet) | `BlockV12Height` | MRC 100% fee-forfeiture window after last reward |
| `MaxMandatorySideStakeTotalAlloc` | 1/4 (25%) | `BlockV13Height` | Maximum total allocation for mandatory sidestakes |
| `DefaultMagnitudeUnit` | 1/4 | `BlockV11Height` | GRC per magnitude per day; fixed at 1/4 until `BlockV13Height`, then configurable |
| `MaxMagnitudeUnit` | 5 | `BlockV13Height` | Upper clamp for configurable magnitude unit |
| `MinMagnitudeWeightFactor` | 1/10 | `BlockV13Height` | Lower clamp for voting magnitude weight factor |
| `DefaultMagnitudeWeightFactor` | 100/567 (~0.1764) | `BlockV11Height` | Voting weight conversion factor; configurable from `BlockV13Height` |
| `MaxMagnitudeWeightFactor` | 1 | `BlockV13Height` | Upper clamp for voting magnitude weight factor |
| `StandardContractReplayLookback` | 180 days | `BlockV11Height` | Contract validity window for types without registry DB (not applicable v13+ for protocol entries) |
| `PendingPoolRetention` | 28,800 blocks (~30 days at ~90s spacing) | `BlockV15Height` | PENDING pool registrations and POOL_APPROVE OPEN authorizations are query-time expired after this many blocks (issue #1783). Overridable on regtest (ignored on mainnet and testnet) via hidden `-pendingpoolretention`; consensus-affecting. See §11.3.1. |
| `ScraperConvergenceMinimumFloor` | 2 (mainnet), 1 (testnet, regtest) | `BlockV15Height` | Least value of a `SCRAPER_CONVERGENCE_MINIMUM` protocol entry. On mainnet a lone scraper never forms a convergence; on a test network one may, for testing other than the convergence pipeline. `addkey` refuses a lower value at any height. See §11.11. |

> **Source:** `CMainParams` (mainnet), `CTestNetParams`
> (testnet) in `src/chainparams.cpp`

### Other Inline Height Helpers

| Function | Height | Notes |
|---|---|---|
| `GetSuperblockAgeSpacing()` | 364,500 (mainnet) | Changes spacing from 43,200s (12h) to 86,400s (24h). Testnet is always 86,400s. |
| `GetOrigNewbieSnapshotFixHeight()` | 2,104,000 / 1,393,000 | First attempt at newbie accrual fix |
| `GetNewbieSnapshotFixHeight()` | 2,197,000 / 1,480,000 | Corrected newbie accrual fix |

> **Source:** `src/chainparams.h` — `GetSuperblockAgeSpacing()`, `GetOrigNewbieSnapshotFixHeight()`, `GetNewbieSnapshotFixHeight()`

---

## 2. General Constants

Defined in `src/consensus/consensus.h`:

| Constant | Value | Notes |
|---|---|---|
| `LAST_POW_BLOCK` | 2,050 | Last block that may be proof-of-work |
| `MAX_BLOCK_SIZE` | 1,000,000 bytes | Maximum serialized block size |
| `MAX_BLOCK_SIZE_GEN` | 500,000 bytes | Maximum mined block size |
| `MAX_STANDARD_TX_SIZE` | 100,000 bytes | Maximum relayable transaction size |
| `MAX_BLOCK_SIGOPS` | 20,000 | Maximum signature operations per block |
| `MIN_TX_FEE` | 0.0001 GRC | Minimum transaction fee |
| `BLOCKS_PER_DAY` | 1,000 | Target blocks per day |
| `nCoinbaseMaturity` | 100 (mainnet), 10 (testnet) | Coinbase maturity depth |
| `nStakeMinAge` | 16 hours (mainnet), 1 hour (testnet) | Minimum UTXO age for staking eligibility |
| `nStakeMaxAge` | unlimited | No upper bound on stake age |
| `nGrandfather` | 1,034,700 (mainnet), 196,550 (testnet) | Block height below which relaxed validation applies |

> **Source:** `src/consensus/consensus.h`; `nStakeMinAge` and `nStakeMaxAge` in `src/gridcoin/staking/kernel.cpp`; `nCoinbaseMaturity` and `nGrandfather` in `src/validation.cpp`; testnet/regtest overrides in `LoadBlockIndex()` (`src/node/blockstorage.cpp`)

---

## 3. Pre-v8 Era

### 3.1 Genesis and Proof-of-Work Phase (Blocks 0–2,050)

- Genesis block timestamp: 1413033777 (Oct 11, 2014)
- Genesis timestamp string: _"10/11/14 Andrea Rossi Industrial Heat vindicated with LENR validation"_
- Proof-of-work phase runs from block 0 through `LAST_POW_BLOCK` (2,050)
- After block 2,050, only proof-of-stake blocks are accepted

> **Source:** `CreateGenesisBlock()` in `src/chainparams.cpp`, `LAST_POW_BLOCK` in `src/consensus/consensus.h`

### 3.2 Protocol v2 (Mainnet > 85,400)

- Block target spacing changes from 60 seconds to 90 seconds
- `GetTargetSpacing()` returns 90 for `IsProtocolV2()` blocks, 60 otherwise

> **Source:** `src/primitives/block.h`

### 3.3 Research Age (Mainnet >= 364,501)

- Per-CPID research reward accrual with magnitude-based calculation
- Superblock spacing changes from 12 hours (43,200s) to 24 hours (86,400s)
  at height 364,500 (mainnet)
- Research Age accrual computer: average magnitude over accrual period
  multiplied by magnitude unit and accrual days
- Maximum research subsidy schedule (daily cap per CPID):

| Period | Max Subsidy (GRC/day) |
|---|---|
| Inception – Nov 30, 2014 | 500 |
| Nov 30, 2014 – Jan 30, 2015 | 400 |
| Dec 30, 2014 – Jan 30, 2015 | 400 |
| Jan 30, 2015 – Feb 28, 2015 | 300 |
| Feb 28, 2015 – Mar 30, 2015 | 250 |
| Mar 30, 2015 – Apr 30, 2015 | 200 |
| May 1, 2015 – Jul 31, 2015 | 150 |
| Aug 1, 2015 – Oct 20, 2015 | 100 |
| Oct 20, 2015 – Nov 20, 2015 | 75 |
| Nov 20, 2015 – forever | 50 |

- Maximum single-block research reward: `MaxResearchSubsidy * 255 * COIN`
- Payment-per-day limit: lifetime average magnitude × magnitude unit × 5
- Minimum accrual block span: 10 blocks (returns 0 accrual if fewer)

> **Source:** `src/gridcoin/accrual/research_age.h` — `GetMaxResearchSubsidy()`, `ResearchAgeComputer`

### 3.4 Pre-v10 Coin-Year Interest Rate (Staking Reward)

The proof-of-stake reward for blocks before v10 uses a coin-year formula:

```
reward = nCoinAge * GetCoinYearReward(nTime) * 33 / (365 * 33 + 8)
```

Interest rate schedule:

| Period | Annual Rate |
|---|---|
| Inception – Nov 30, 2014 | 9% |
| Nov 30, 2014 – Jan 30, 2015 | 8% |
| Jan 30, 2015 – Feb 28, 2015 | 7% |
| Feb 28, 2015 – Mar 30, 2015 | 6% |
| Mar 30, 2015 – Apr 30, 2015 | 5% |
| May 1, 2015 – Jul 31, 2015 | 4% |
| Aug 1, 2015 – Nov 20, 2015 | 3% |
| Nov 21, 2015 – forever | 1.5% |

> **Source:** `src/gridcoin/staking/reward.cpp` — `GetCoinYearReward()`, `GRC::GetProofOfStakeReward()`

### 3.5 Legacy PoS v3 Kernel (Block Version 7 and Below)

The v3 staking kernel computes the proof hash from:

```
hash(RSA_weight, input_block.nTime, input_tx.nTime, input_tx.hash, outpoint.n, coinstake.nTime, por_nonce)
```

- RSA weight = sum of RSA weight field and magnitude from legacy claim context
- This kernel is used only for block versions ≤ 7
- For version 7 blocks in the range before v8 activation (mainnet ≥ 999,000
  or > `nGrandfather`), the legacy proof hash is computed via
  `CalculateLegacyV3HashProof()` to carry stake modifiers into v8+

> **Source:** `GRC::CalculateLegacyV3HashProof()` in `src/gridcoin/staking/kernel.cpp`

### 3.6 Grandfather Rule

Blocks at or below `nGrandfather` (mainnet 1,034,700, testnet 196,550) use
relaxed validation. Certain checks are skipped:
- Double-spend detection (spent inputs)
- Coinbase timestamp validation
- Block signature verification (PoS)
- Serialized height enforcement in coinbase
- Excessive difficulty rejection

Version 8+ blocks have **no grandfather exceptions** — strict validation
always applies.

> **Source:** `src/validation.cpp` — `nGrandfather` and its checks in `ConnectInputs()`, `GridcoinConnectBlock()`, `CheckBlock()`, `AcceptBlock()`; testnet value set in `LoadBlockIndex()` (`src/node/blockstorage.cpp`)

### 3.7 Coinstake Output Limit (Pre-v10)

Maximum coinstake outputs: **3**

> **Source:** `GetCoinstakeOutputLimit()` in `src/validation.cpp`

---

## 4. Block Version 8 — PoS Kernel Overhaul

**Activation:** Mainnet > 1,010,000, Testnet > 311,999

### 4.1 V8 Staking Kernel

The v8 kernel replaces RSA weight with a simplified hash:

```
hash(StakeModifier, MaskedBlockTime(input_block.nTime), input_tx.hash, outpoint.n, MaskedStakeTime(coinstake.nTime))
```

Key changes from v3:
- RSA weight removed from hash inputs
- Block and stake timestamps are masked (16-second granularity via
  `STAKE_TIMESTAMP_MASK = 15`, i.e. bottom 4 bits zeroed, so the effective
  time step is 2^4 = 16 seconds)
- Stake modifier is the most recently generated modifier walking back from
  `pindexPrev`

> **Source:** `GRC::CalculateStakeHashV8()` in `src/gridcoin/staking/kernel.cpp`; `STAKE_TIMESTAMP_MASK`, `MaskStakeTime()` in `src/gridcoin/staking/kernel.h`

### 4.2 V8 Stake Weight

Simplified weight from UTXO value (integer division):

```
weight = nValueIn / 1,250,000
```

Since this is integer division (in halfords), the minimum UTXO value that
produces a nonzero weight is 1,250,000 halfords = **0.0125 GRC** (1/80 GRC).
Any UTXO with a value below 1/80 GRC has zero weight and cannot stake.

The proof-of-stake check verifies:

```
hash(kernel_inputs) <= target * weight
```

where `target` is derived from `nBits` using a 320-bit multiplication.

> **Source:** `src/gridcoin/staking/kernel.cpp` — `GRC::CalculateStakeWeightV8()`, `GRC::CheckProofOfStakeV8()`

### 4.3 Strict Validation

No grandfather exceptions apply for v8+ blocks. All validation checks are
enforced unconditionally.

### 4.4 hashProof Tracking

The computed proof hash (`hashProofOfStake`) is stored in the block index
as `hashProof` for:
- Duplicate stake detection via `g_seen_stakes`
- Stake modifier computation for subsequent blocks

> **Source:** `AcceptBlock()` in `src/validation.cpp` (the `block.nVersion >= 8` branch)

---

## 5. Block Version 9 — Superblock Quorum

**Activation:** Mainnet >= 1,144,000, Testnet >= 399,000

### 5.1 Superblock v1 with MD5 Quorum Hash

- Superblocks use an MD5-based quorum hash for convergence validation
- Tally activation occurs 120 blocks after v9 (`BlockV9TallyHeight`)

### 5.2 Legacy Tally

- Two-week rolling network average for dynamic magnitude unit computation
- Research Age accrual computer continues from pre-v8 era

### 5.3 Reward Validation

- Still uses coin-year reward formula
- `CheckReward` allows a 1 GRC wiggle tolerance for pre-v10 blocks

---

## 6. Block Version 10 — Constant Block Reward

**Activation:** Mainnet >= 1,420,000, Testnet >= 629,409

### 6.1 Constant Block Reward (CBR)

Replaces the coin-year interest rate formula with a fixed block reward:

- Default: **10 GRC** (`DefaultConstantBlockReward`)
- Overridable via administrative protocol entry with key `"blockreward1"`
  (value in halfords/satoshis)
- Pre-v13 clamp: `[0, 2 * DefaultConstantBlockReward]` = [0, 20 GRC]
- Pre-v13 protocol entry lookback: `StandardContractReplayLookback` (180 days)

The transition is controlled in `GetProofOfStakeReward()`:
```cpp
if (pindexLast->nVersion >= 10)
    return GetConstantBlockReward(pindexLast);
else
    return nCoinAge * GetCoinYearReward(nTime) * 33 / (365 * 33 + 8);
```

> **Source:** `src/gridcoin/staking/reward.cpp` — `GRC::GetConstantBlockReward()`, `GRC::GetProofOfStakeReward()`

### 6.2 Coinstake Output Limit

Raised from 3 to **8** for block versions 10 and 11. This enables:
- Stake splitting (multiple outputs back to staker)
- Voluntary sidestaking (outputs to configured addresses)

> **Source:** `GetCoinstakeOutputLimit()` in `src/validation.cpp` (the v10-v11 branch)

---

## 7. Block Version 11 — Contract System and Snapshot Accrual

**Activation:** Mainnet >= 2,053,000, Testnet >= 1,301,500

Release: 5.0.0.0 "Fern" (2020-09-03)

This is the largest single consensus change in Gridcoin's history, introducing
the binary contract system, beacon registry, snapshot accrual, and superblock
v2.

### 7.1 Binary Contract System (Contract v2)

- All contract data serialized in binary format (contract version 2), replacing
  legacy XML-like string parsing
- Contract types dispatched to `IContractHandler` implementations via a registry
  pattern
- Contracts embedded in transaction version 2 (`tx.nVersion >= 2`)
- Maximum one contract per transaction (spam mitigation)
- Contracts prohibited in coinbase and coinstake transactions (except claim
  contracts in coinbase)
- Administrative contracts require master key input verification
- Standard burn fee: **0.5 GRC** per contract (sent to `OP_RETURN` output)

Contract types: BEACON, CLAIM, POLL, PROJECT, PROTOCOL, SCRAPER, VOTE, MRC,
SIDESTAKE (last two added in later versions).

> **Source:** `Contract` in `src/gridcoin/contract/contract.h`, `CheckContracts()` in `src/validation.cpp`

### 7.2 Beacon Registry (Beacon Payload v2)

- Beacons serialized in binary format (payload version 2)
- Lifecycle: pending → superblock activation → active (6-month expiry)
- Beacon key verification replaces RSA-based identity proof
- Beacon public key stored in registry; signature verification against
  claim context

### 7.3 Snapshot Accrual

Replaces Research Age accrual with periodic snapshots:

- Accrual snapshot stored per-CPID, computed from the last superblock's
  magnitude times magnitude unit times elapsed time
- Magnitude unit fixed at **1/4** (0.25 GRC per magnitude per day)
- Delta accrual since the active superblock is added to the snapshot
- O(1) lookup for any CPID's pending accrual

> **Source:** `SnapshotCalculator` in `src/gridcoin/accrual/snapshot.h`

### 7.4 Superblock v2 (SHA256 Quorum Hash)

- Superblock data serialized in binary (superblock version 2)
- Quorum hash computed using SHA256 instead of legacy MD5
- Scraper convergence protocol replaces voting for superblock consensus
- Contains: CPID magnitudes, project statistics, verified beacon list

### 7.5 Claim v2 and v3

- **Claim v2:** Binary-serialized claim data in coinbase contract
- **Claim v3:** Adds `last_block_hash` and coinstake transaction hash to the
  claim digest for signature verification, preventing claim replay attacks
- Magnitude looked up from the beacon/superblock registry instead of
  self-reported claim value

Although both versions belong to the v11 lineage, the v3 bump occurred during
v11 development (commit `9b9108be0`, "Sign claim contracts with coinstake
transaction") before mainnet v11 activated at block 2,053,000. From v11
activation onward the miner has unconditionally emitted v3 claims for pre-v12
blocks; claim v2 was a pre-release format and never appeared on mainnet. No
consensus rule gates claim version by height — the verifier accepts whichever
version it finds and selects the matching hash branch in `GetClaimHash()`.

> **Source:** `Claim` in `src/gridcoin/claim.h`, `GetClaimHash()` in `src/gridcoin/claim.cpp`,
> `CreateGridcoinReward()` in `src/miner.cpp` (the `IsV12Enabled` branch)

---

## 8. Block Version 12 — Manual Research Claims

**Activation:** Mainnet >= 2,671,700, Testnet >= 1,871,830

Release: 5.4.0.0 "Kermit's Mom" (2022-08-01)

### 8.1 MRC System

Manual Research Claims allow non-staking researchers to claim accrued research
rewards by submitting an MRC transaction that a staker includes in their
coinstake:

- MRC contract type (`CONTRACT_TYPE::MRC`), payload version 1
- MRC outputs are appended to the coinstake transaction
- MRC fee structure:
  - **Zero-payment interval:** 14 days (mainnet) / 10 min (testnet) after last
    reward — 100% of MRC reward forfeited as fees
  - **Post-zero-interval initial fee:** 40% (`InitialMRCFeeFractionPostZeroInterval`)
  - Fee decays over time toward the minimum
  - Foundation sidestake on MRC fees

#### Why an MRC is valid for one block

An MRC names the block that was the head of the chain when it was filled out
(`m_last_block_hash`), and it can be paid only by a block built directly on
that one. An MRC that is not paid there is stale. It leaves the memory pool
when the block after that connects, and the researcher can then submit a new
one. The code and the RPCs call the MRCs waiting in the memory pool the MRC
queue, but an MRC in it has one block in which it can be paid. This is
deliberate.

The research subsidy and the fee of an MRC both depend on a point in time. The
accrual is measured up to a time, and the fee fraction falls with the time
since the researcher's last reward. Anchoring the request to one known block
fixes that point, with two results:

- The request states an exact subsidy and an exact fee.
- Every node can check those amounts. A node whose chain head is the anchor
  block recomputes the accrual and the required fee when it receives the
  request, and nodes do so again when a block pays it. A node that is not on
  the anchor block refuses the request.

A queue in which a request stays payable after a staked block has to be built
one of two ways, and each has a cost:

1. **Measure the accrual at the block that pays.** The request cannot then
   state the amount, because the paying block is not known when the request is
   made. The researcher agrees to terms that are not yet known, and a node that
   receives the request has no amount to check.
2. **Keep the exact amount and pay it in a later block.** The request keeps its
   anchor, so the amount stays exact. The accrual then ends at the request's
   anchor, and the payment comes some blocks later. That is a
   transaction-triggered accrual in an accrual system that works by block, and
   it would need rules of its own for whatever happens between the anchor and
   the payment.

Validity for one block avoids both. The amount is exact because the anchor is
the block immediately before the one that pays.

### 8.2 MRC Output Limit

- Mainnet: **10** MRC outputs per coinstake (9 MRC slots + 1 foundation
  sidestake if foundation allocation is nonzero)
- Testnet: **3** MRC outputs per coinstake (2 + 1 foundation)

> **Source:** `GetMRCOutputLimit()` in `src/validation.cpp`

### 8.3 Coinstake Output Limit (v12+)

The base coinstake output limit is:

```
10 (base) + GetMRCOutputLimit(block_version, true)
```

For mainnet: 10 + 10 = **20** total coinstake outputs.
For testnet: 10 + 3 = **13** total coinstake outputs.

The base limit of 10 accommodates the staker's own outputs plus anticipated
mandatory (non-MRC) sidestakes.

> **Source:** `GetCoinstakeOutputLimit()` in `src/validation.cpp` (the v12+ branch)

### 8.4 Claim v4

- Adds `m_mrc_tx_map` to the claim structure, mapping MRC transaction hashes
  to their positions in the coinstake
- Claim payload version: **4** (current)

### 8.5 Stake Timestamp Mask Enforcement

Starting with v12, the coinstake transaction timestamp is required to equal
its masked value:

```cpp
if (Block.nVersion >= 12) {
    if (tx.nTime != MaskStakeTime(tx.nTime))
        return DoS(100, ...);
}
```

This enforces 16-second timestamp granularity on coinstake transactions
(since `STAKE_TIMESTAMP_MASK = 15`, masking zeroes the bottom 4 bits).

> **Source:** `GRC::CheckProofOfStakeV8()` in `src/gridcoin/staking/kernel.cpp` (the `nVersion >= 12` branch)

### 8.6 Poll v3

- New poll payload version 3 with additional poll types
- Activated at `PollV3Height` (same height as v12 on mainnet, earlier on testnet)

### 8.7 Project v2

- GDPR and external adapter flags in project contract payload
- Activated at `ProjectV2Height`

### 8.8 Master Key Rotation

New compressed master key installed at height 2,671,700 (mainnet) and
1,964,600 (testnet), replacing the original uncompressed key.

> **Source:** `masterkeys` in `CMainParams` and `CTestNetParams` (`src/chainparams.cpp`)

---

## 9. Block Version 13 — Mandatory Sidestakes and Configurable Parameters

**Activation:** Mainnet >= 3,989,800, Testnet >= 2,870,000

### 9.1 Mandatory Sidestakes

- Up to **4** mandatory sidestake outputs per coinstake
  (`GetMandatorySideStakeOutputLimit`)
- Maximum total allocation: **1/4** (25%) of block reward
  (`MaxMandatorySideStakeTotalAlloc`)
- Dust and degenerate case elimination: outputs below dust threshold are
  suppressed; when staker address matches a mandatory sidestake address, the
  output count is adjusted
- Sidestake contract type (`CONTRACT_TYPE::SIDESTAKE`), payload version 1
- Administrative contracts (master key required) to add/remove mandatory
  sidestakes

> **Source:** `GetMandatorySideStakeOutputLimit()` in `src/validation.cpp`, `SideStakePayload::CURRENT_VERSION` in `src/gridcoin/sidestake.h`

### 9.2 Configurable CBR

Block reward is configurable via protocol entry `"blockreward1"`:
- Default: 10 GRC (`DefaultConstantBlockReward`)
- Floor: 0 GRC (`ConstantBlockRewardFloor`)
- Ceiling: 500 GRC (`ConstantBlockRewardCeiling`)
- No lookback window limitation for protocol entries (v13+)

> **Source:** `GRC::GetConstantBlockReward()` in `src/gridcoin/staking/reward.cpp` (the `IsV13Enabled` branch)

### 9.3 Configurable Magnitude Unit

Via protocol entry `"magnitudeunit"`:
- Default: 1/4
- Maximum: 5 (`MaxMagnitudeUnit`)
- Value specified as a fraction string (e.g., `"1/4"`, `"5"`)

### 9.4 Configurable Magnitude Weight Factor

Via protocol entry `"magnitudeweightfactor"`:
- Default: 100/567 (~0.1764)
- Minimum: 1/10 (`MinMagnitudeWeightFactor`)
- Maximum: 1 (`MaxMagnitudeWeightFactor`)

### 9.5 Superblock v3

- Adds project status and project "all CPID" total credits to superblock
  data to support automatic greylisting
- Superblock payload version: **3** (current)
- Activated at `SuperblockV3Height`

### 9.6 AutoGreylist

- Automatic exclusion of unresponsive BOINC projects based on Zero Credit
  Days (ZCD) and Whitelist Activity Score (WAS)
- Benefit-of-the-doubt audit logic activated at `AutoGreylistAuditHeight`
  (mainnet 3,989,800 -- coincident with v13 and `SuperblockV3Height`; testnet
  3,111,000)
- `AutoGreylistDeepCopyHeight` -- `Whitelist::Snapshot` stops overlaying the
  greylist by mutating the shared registry entries in place and deep-copies
  instead. Crossing it forward triggers `ReinitFromDisk` in
  `Quorum::PushSuperblock` to heal entries already stuck `AUTO_GREYLISTED`
- `AutoGreylistTotalCreditFixHeight` -- scraper-side EMIT gate: a project whose
  statistics export yielded no usable records is omitted from the superblock's
  all-CPID total-credit map instead of being written as a spurious zero. Note
  this is forward-only; it cannot reinterpret zeros already in the chain, and a
  legitimately scraped zero (`no_records == false`) is still emitted by design
- `AutoGreylistRedesignHeight` -- single gate for the remaining correctness
  batch, implemented as a V1/V2 class fork behind the `AutoGreylistService`
  facade (V1 is the frozen pre-gate behavior; V2 activates above the gate):
  separation of the pending (candidate) greylist state from the authoritative
  (committed-superblock) state, with authoritative READ from the superblock's
  serialized `m_project_status` record; treating a chain-resident zero total
  credit as missing data (with the initial-state latch and its capped
  beyond-window evidence scan); the WAS divisor contraction and exact-fraction
  WAS; and the phantom-head convergence skip. Above this gate the
  `m_project_status` record -- serialized but excluded from the quorum hash --
  becomes **consensus-validated**: the staking node stamps it at bind time
  anchored at the containing block, and `Quorum::ValidateSuperblockClaim`
  recomputes the expected record with the same walker and rejects a superblock
  whose record does not match (checked before contract application, so producer
  and validator see the same parent-block registry state). Below the gate the
  record remains advisory.
  **Must never be set below `AutoGreylistDeepCopyHeight`** -- before that gate
  the Snapshot overlay only ever promotes to `AUTO_GREYLISTED` and there is no
  demotion arm, so a spuriously greylisted project cannot heal. `init.cpp`
  refuses to start on that combination. The release sets all of these
  coincident with `BlockV15Height`

> The last three heights are separate fields so that regtest can drive them
> independently (`-autogreylist{deepcopy,totalcreditfix,redesign}height`).
> `AutoGreylistAuditHeight` has no override. Mainnet and testnet activate the
> last three in the same block as v15.

### 9.7 Project v4

- Adds public key field for project-level cryptographic operations
- Activated at `ProjectV4Height`

### 9.8 Contract Payload Version Bumps

| Contract Type | New Payload Version | Notes |
|---|---|---|
| Beacon | v3 | V3 beacons with ownership proof (activated at v14) |
| Protocol | v2 | Binary-serialized protocol entries |
| Scraper | v2 | Binary-serialized scraper entries |
| Sidestake | v1 | New contract type |
| Contract (envelope) | v3 | Native serialization for all remaining payload types |

---

## 10. Block Version 14 — Script Timelocks and V3 Beacons

**Activation:** Mainnet >= 3,990,000, Testnet >= 3,126,500

### 10.1 BIP65 — OP_CHECKLOCKTIMEVERIFY

Enables `OP_CHECKLOCKTIMEVERIFY` (CLTV) for absolute time-locked scripts.
The `SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY` flag is set in `GetBlockScriptFlags()`
for v14+ blocks.

### 10.2 BIP112 — OP_CHECKSEQUENCEVERIFY

Enables `OP_CHECKSEQUENCEVERIFY` (CSV) for relative time-locked scripts.
The `SCRIPT_VERIFY_CHECKSEQUENCEVERIFY` flag is set in `GetBlockScriptFlags()`
for v14+ blocks.

### 10.3 BIP68 — Sequence Lock Enforcement

Relative lock-time semantics for transaction inputs based on `nSequence`
fields:
- Only enforced for `tx.nVersion >= 2`
- Height-based and time-based (512-second units) relative locks
- `CalculateSequenceLocks()` and `EvaluateSequenceLocks()` enforce the rules
- Checked via `CheckSequenceLocks()` during transaction validation

> **Source:** `src/consensus/tx_verify.cpp` — `CalculateSequenceLocks()`, `EvaluateSequenceLocks()`, `CheckSequenceLocks()`

### 10.4 Script Flags Activation

```cpp
unsigned int GetBlockScriptFlags(int nHeight)
{
    unsigned int flags{SCRIPT_VERIFY_P2SH};

    if (IsV14Enabled(nHeight)) {
        flags |= SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY;
        flags |= SCRIPT_VERIFY_CHECKSEQUENCEVERIFY;
    }

    if (IsV15Enabled(nHeight)) {
        flags |= V15_SCRIPT_VERIFY_FLAGS;
    }

    return flags;
}
```

> **Source:** `GetBlockScriptFlags()` in `src/validation.cpp`

### 10.5 HTLC Support

Hash Time-Locked Contracts enabled via `createhtlc`, `claimhtlc`, and
`refundhtlc` RPC commands. These use the newly-activated CLTV and CSV opcodes
for trustless atomic operations.

The contract `createhtlc` writes takes a preimage of exactly 32 bytes: its
claim branch starts with `OP_SIZE <32> OP_EQUALVERIFY`. The check is part of the
contract's script, which nodes evaluate as they do any script. No consensus rule
changes. A contract that an earlier version of `createhtlc` wrote has no such
check, and `claimhtlc` and `refundhtlc` spend it as before.

### 10.6 V3 Beacons with BOINC Ownership Proof

- Beacon payload version 3 adds RSA-SHA512 signature verification of BOINC
  project account ownership
- `beaconauth` RPC generates a beacon key and returns the public key hex
- `advertisebeaconv3` RPC accepts the BOINC project's XML response containing
  the ownership proof signature
- **V2 beacons remain valid in v14+ blocks.** Both the existing verification
  code flow (`advertisebeacon`) and the new BOINC ownership proof flow
  (`advertisebeaconv3`) are supported. The v3 beacon is an additional option,
  not a replacement — researchers may use either method.

> **Source:** `BeaconPayload::CURRENT_VERSION` in `src/gridcoin/beacon.h`

---

## 11. Block Version 15 — Block Spacing, Stricter Validation and On-Chain Pool Registration

**Activation:** Mainnet _not yet activated_, Testnet 3,355,000

Block version 15 carries the rules in the table below. All of them are in the
code. On testnet `BlockV15Height` and the five heights set with it are
3,355,000. On mainnet they are `std::numeric_limits<int>::max()`, and the rules
are inactive, until a mandatory release sets them.

| Rule from the activation height | Gate | Section |
|---|---|---|
| A block at or above the height is version 15, and a block below it is not | `BlockV15Height` | §12.2 |
| The pool registration contracts `POOL_REGISTER` and `POOL_APPROVE` are valid | `BlockV15Height` | §11.1 to §11.5 |
| Staked input from the block's own history | `BlockV15Height` | §11.6 |
| Script verification adds six flags | `BlockV15Height` | §11.7 |
| A claim contract is in the coinbase and nowhere else | block version 15 | §11.8 |
| Block and transaction size are measured without the superblock | block version 15 | §11.9 |
| A block's timestamp is at most 48 seconds before its parent's | `BlockV15Height` | §11.10 |
| The retarget is log-linear in the parent spacing, and the kernel target eases after a long gap | `BlockV15Height` | §11.10 |
| A new mandatory sidestake allocation is positive and in basis points, and the total is judged on what the contract would leave | `BlockV15Height` | §11.11 |
| A new `magnitudeunit` or `magnitudeweightfactor` protocol entry is validated on entry | `BlockV15Height` | §11.11 |
| A new protocol entry for a scraper setting carries a value the scraper can use | `BlockV15Height` | §11.11 |
| A transaction that carries a MESSAGE contract is invalid | `MessageContractDisableHeight` | §11.12 |
| A poll's eligibility claim is version 2 | `PollMultiAddressHeight` | §11.13 |
| A poll's eligibility claim names each address key and each output once | `BlockV15Height` | §11.13 |
| AutoGreylist deep copy, total credit and project status record | the three `AutoGreylist...Height` gates | §9.6 |
| The scraper manifest project limit allows for the pseudo-projects (a network rule) | `BlockV15Height` | §11.14 |
| A beacon removal carries the key of the CPID's current beacon, in validation and again when it is applied | `BlockV15Height` | §11.16 |
| A disconnected block is reverted in the inverse order of its connection, and each revert takes only the records its own contract created | `BlockV15Height` | §11.16 |
| The beacon registry is rebuilt from the chain's beacon contracts as the last block below the height connects | `BlockV15Height` | §11.16 |
| A poll removal names its poll by transaction id (poll payload version 4), and only a removal carries that version | `BlockV15Height` | §11.17 |
| A transaction that carries a vote has at most two outputs, and the vote's balance claim names each address key and each output once | `BlockV15Height` | §11.17 |
| A block's MRCs do not include the CPID of the block's own claim | block version 15 | §11.18 |
| A claim lists each MRC under the MRC's own CPID | block version 15 | §11.18 |
| A new poll whose title is already taken registers nothing | `BlockV15Height`, at the poll's block | §11.17 |
| A poll starts at its block's time, and a vote is linked only from a later block | `BlockV15Height`, at the poll's block | §11.17 |
| A poll closes at a block, and every bound of its tally is that block | `BlockV15Height`, at the first block past the poll's end | §11.17 |
| A vote transaction in the poll's block or a later one passes a claimed output through to its outputs at the same address, as a coinstake does | `BlockV15Height`, at the poll's block | §11.17 |
| A beacon contract carries beacon payload version 4, whose signature covers the contract's action and the record the contract acts on | `BlockV15Height` | §11.19 |
| A beacon advertisement is refused when its key is pending, or active and unexpired, under another CPID | `BlockV15Height` | §11.19 |
| A beacon is stamped with its block's time, and a beacon contract is judged at its block's time | `BlockV15Height` | §11.19 |
| An MRC carries MRC payload version 2, whose signature covers every field of the payload | `BlockV15Height`, at the height after the MRC's last block | §11.20 |
| A block that carries a superblock pays no MRC | block version 15 | §11.20 |
| Each MRC a block pays leaves the foundation a share of its fee | block version 15 | §11.20 |
| The MRCs of one block are paid at different addresses | block version 15 | §11.20 |
| A poll's text is valid UTF-8 | `BlockV15Height` | §11.17 |
| A research reward, in a block's claim or in an MRC, is checked against the CPID's accrual | block version 15 for a claim; `BlockV15Height` at the height after the MRC's last block for an MRC | §11.21 |
| A convergence at the manifest level, and the validation of a superblock by manifest, go by the agreement of scraper manifests | `BlockV15Height` | §11.22 |
| The scraper and superblock code treats the node as in sync until the block before the tip is one hour old | `BlockV15Height` | §11.23 |
| The values in the statistics that make a superblock are finite and not negative | `BlockV15Height` | §11.24 |
| A received scraper manifest's signature has the form that `CKey::Sign()` writes (a network rule) | `BlockV15Height`, at the receiver's tip | §11.25 |
| A scraper setting with no usable protocol entry takes the value the node started with, and an unusable entry gives way to the newest usable one before it (a scraper rule) | `BlockV15Height`, at the scraper's tip | §11.26 |

A rule gated on "block version 15" reads the version of the block being
checked. A block's version follows from its height (§12.2), so on an accepted
chain this is the same gate.

### Heights Set With `BlockV15Height`

| Parameter | Regtest default | Hidden override (regtest only) |
|---|---|---|
| `BlockV15Height` | not set | `-blockv15height` |
| `MessageContractDisableHeight` | not set | `-messagecontractdisableheight` |
| `PollMultiAddressHeight` | 0 | `-pollmultiaddressheight` |
| `AutoGreylistDeepCopyHeight` | 0 | `-autogreylistdeepcopyheight` |
| `AutoGreylistTotalCreditFixHeight` | 0 | `-autogreylisttotalcreditfixheight` |
| `AutoGreylistRedesignHeight` | 0 | `-autogreylistredesignheight` |

On mainnet and testnet the release that schedules block version 15 sets the six
to one height. They are separate fields so that regtest can drive them one at a
time. "Not set" is `std::numeric_limits<int>::max()`: regtest mines version 14
blocks unless `-blockv15height` is given.

> **Source:** `CMainParams`, `CTestNetParams` and `CRegTestParams` in `src/chainparams.cpp`; the predicates and `ConsensusOverridesAllowed()` in `src/chainparams.h`.

### On-Chain Pool Registration (§11.1 to §11.5)

Issue [#1783](https://github.com/gridcoin-community/Gridcoin-Research/issues/1783) replaces the hardcoded `MiningPools` list with an on-chain registry so pool operators can self-register without a binary release. The V15 hard-fork machinery is present in code from the time of this PR; the activation height is 3,355,000 in `CTestNetParams` and `std::numeric_limits<int>::max()` in `CMainParams` until pinned.

### 11.1 New Contract Types

Two new contract types share a single `PoolRegistry` backed by the standard `RegistryDB` template (history-tracked, reorg-safe). Both are gated by `IsV15Enabled` in `PoolRegistry::ValidateAtHeight` (called from both `Validate` at mempool admission and `BlockValidate` at block validation); pre-V15 they are silently invalid in both paths.

| Contract Type | Authority | Payload | Effect |
|---|---|---|---|
| `POOL_REGISTER` | Operator-self-signed (no master key) | CPID, name, URL, operator pubkey, signature | Lands in `PENDING` (or `DELETED` on REMOVE for operator self-withdrawal). The takeover defense applies to **both ADD and REMOVE**: when the CPID's entry is live and has an operator key, the signature must verify against that key. Without this, anyone could broadcast REMOVE for any pool and burn the slot. On a CPID that is not a builtin, an entry that is `DELETED`, or `PENDING` past its retention (§11.3.1), is treated as absent, and the payload's own key authenticates. A builtin follows §11.3. |
| `POOL_APPROVE` | Master-key (via `Contract::RequiresMasterKey()`) | CPID + (for `OPEN`) authorized operator pubkey | ADD flips to `ACTIVE`. An ADD is refused (DoS 25) unless the CPID has an entry with a name and a valid operator key, that is, one an operator has registered. REMOVE flips to `DELETED`. **OPEN** pre-authorizes a specific operator pubkey to claim a builtin pool slot — status is preserved from the prior chained entry; `Pool::m_authorized_operator_key` and `m_authorization_height` are set on the new chained entry. OPEN or REMOVE on a CPID with no entry creates a `DELETED` entry with no name and no operator key; an OPEN records its authorization on it. |

A `POOL_REGISTER` payload is well formed when its version is 1, its name is 1 to
100 bytes, its operator key is a fully valid public key (on REMOVE as well), its
signature is 64 to 73 bytes and, on ADD, its URL is 1 to 500 bytes. Its action is
ADD or REMOVE; a `POOL_REGISTER` OPEN is invalid. A payload that is not well
formed makes a block invalid, and the memory pool refuses its transaction. The
operator's signature covers the payload's other
fields (version, CPID, name, URL and operator key), the contract's action and
the hash of the CPID's current entry, whatever its status, or a null hash when
the CPID has no entry. A contract whose signature does not verify is refused
(DoS 25).

The `ContractAction` enum gains `OPEN` (parsed/printed as `"O"`); ADD and REMOVE keep their existing wire ordinals (1 and 2). The conditional serialization of `m_authorized_operator_key` only on OPEN means ADD/REMOVE payloads keep the original `(version, cpid) = 20 bytes` wire shape; OPEN extends to `(version, cpid, pubkey) = 53 bytes`.

RPC surface emitting these contracts: `registerpool` (operator `POOL_REGISTER` ADD) and `withdrawpool` (operator `POOL_REGISTER` REMOVE — the self-withdrawal path, signed by the operator's own key and verified against the prior operator key on file); `approvepool` / `removepool` / `authorizepool` (Foundation master-key `POOL_APPROVE` ADD / REMOVE / OPEN). The operator `withdrawpool` and the Foundation `removepool` are distinct authorities that both land the entry in `DELETED`.

> **Source:** `src/gridcoin/pool.h`, `src/gridcoin/pool.cpp`, `src/gridcoin/contract/payload.h`, dispatch in `src/gridcoin/contract/contract.cpp`, RPC in `src/rpc/blockchain.cpp`.

### 11.2 Grandfathered Builtins

To eliminate a flag-day regression of pool-mode detection, `PoolRegistry`'s constructor pre-populates the same 5 CPIDs that the legacy `MiningPools` list carried (`MiningPools` in `src/gridcoin/researcher.h`). Each builtin is seeded at `m_height = 0`, status `ACTIVE`, with an invalid operator key (the slot is unclaimed until the foundation explicitly opens it). Synthetic per-CPID sentinel hashes (`Hash("POOL_BUILTIN_SEED:" + cpid)`) anchor the `m_previous_hash` chain so `Revert` of a first-real-contract restores the builtin unchanged.

Pre-V15, `ActivePoolsAtHeight(height < BlockV15Height)` returns the same set of CPIDs/names/URLs as the legacy list (membership, not order — AVW consumes the set, not a sequence; verified by the `builtin_pools_match_g_mining_pools_pre_v15` unit test in `pool_tests.cpp`).

> **Source:** `src/gridcoin/pool.cpp` `BuiltinPoolSeeds()` / `SeedBuiltinPools()`.

### 11.3 Builtin Sticky-Claim Protection (Path 1 / Path 2)

Builtin pool slots are **permanently sticky** — every `POOL_REGISTER` on a builtin CPID is gated regardless of whether the slot was ever claimed before. The gate is implemented as a status-driven Path 1 / Path 2 split in `PoolRegistry::VerifyRegisterAuth` (called by both `Validate` and `BlockValidate`):

- **Path 1 — operational claimed builtin** (`m_status != DELETED && m_operator_key.IsValid()`). The slot has a live operator. Signature must verify against the existing operator key (rotation / withdrawal / update / takeover defense).
- **Path 2 — everything else** (fresh unclaimed seed, post-operator-REMOVE, post-Foundation-REMOVE of a previously-claimed builtin). The slot requires a fresh `POOL_APPROVE OPEN` authorization:
  1. `existing->m_authorized_operator_key.IsValid()` — Foundation must have OPEN'd; else reject.
  2. `at_height ≤ existing->m_authorization_height + consensus.PendingPoolRetention` — authorization not expired.
  3. `existing->m_authorized_operator_key == payload->m_operator_key` — payload key matches the pre-authorization.

If all three hold, the payload's own key authenticates the first claim (the new entry's operator key is set from the payload), and the auth fields are cleared on the chained entry — single-use consumption.

Discriminating on `m_status` rather than on `m_operator_key.IsValid()` closes a regression hole: a previously-claimed builtin that the Foundation later REMOVEs retains `K_real` on the propagated DELETED entry. A key-validity-only check would treat that state as "fall through to standard takeover" but the `!= DELETED` filter would exclude the entry, opening an identity-hijack window. The status-driven split sends that case to Path 2 (sticky), correctly requiring fresh OPEN authorization for re-claim.

#### Legitimate-claim flows for a builtin (e.g. `grcpool.com`)

Both variants are valid; the 3-step flow is preferred for wallet UX (no DELETED window where BOINC mode detection drops the pool).

**4-step flow** (REMOVE first):

1. Pre-V15: builtin seeded `ACTIVE`, empty operator key.
2. Post-V15: Foundation `POOL_APPROVE REMOVE` → status `DELETED`.
3. Opportunistic `POOL_REGISTER ADD` → Path 2 rejects (no auth).
4. Foundation `POOL_APPROVE OPEN` with `K_real` → status stays `DELETED`, auth fields set.
5. Real operator `POOL_REGISTER ADD` signed by `K_real`, payload key `K_real` → Path 2 accepts; status `PENDING`; auth cleared.
6. Foundation `POOL_APPROVE ADD` → status `ACTIVE`.

**3-step flow** (skip REMOVE — preferred):

1. Pre-V15: builtin seeded `ACTIVE`, empty operator key.
2. Post-V15: Foundation `POOL_APPROVE OPEN` with `K_real` directly on the still-`ACTIVE` seed → status stays `ACTIVE`, auth fields set. Wallets continue to see the pool as active during the transition.
3. Real operator `POOL_REGISTER ADD` signed by `K_real` → Path 2 accepts; status `PENDING`. Wallets briefly see PENDING.
4. Foundation `POOL_APPROVE ADD` → status `ACTIVE`.

If step 5 (4-step) / step 3 (3-step) doesn't happen within `consensus.PendingPoolRetention` blocks of the OPEN, the authorization expires at query time and the sticky-reject re-engages. Foundation can re-issue OPEN to refresh.

#### Authorization-field propagation

`m_authorized_operator_key` and `m_authorization_height` propagate through chained entries unchanged in `ApplyApprove` ADD/REMOVE. Only `ApplyApprove` OPEN sets them; only a successful `ApplyRegister` ADD that consumed the authorization clears them. This decouples auth validity from `m_height`, so Foundation admin actions between OPEN and the operator's claim don't shift the retention window. `ApplyRegister` constructs a fresh `Pool` from the payload, so the new entry starts with empty auth fields — implicit single-use clearing.

#### Non-builtin OPEN

`POOL_APPROVE OPEN` is admissible on any CPID, but the Path 2 sticky gate fires only on builtins. Foundation OPEN on a non-builtin CPID chains an entry with the auth fields set but no consensus rule treats them as required — non-builtin claims go through the standard first-claim path. Left admissible (rather than rejected) to support future extensions (e.g. curated whitelist mode).

> **Source:** `src/gridcoin/pool.cpp` `VerifyRegisterAuth`, `ValidateAtHeight`; `src/gridcoin/contract/payload.h` `ContractAction::OPEN`.

### 11.3.1 PENDING + OPEN Retention

`Consensus::Params::PendingPoolRetention` (default `28800` blocks ≈ 30 days at ~90s mainnet spacing) bounds two things:

- **PENDING entries** become query-time expired once `at_height > entry.m_height + retention`. The chained entry remains in storage but consensus treats it as absent for the takeover-check; a fresh `POOL_REGISTER ADD` from any key can supersede an expired PENDING **on a non-builtin slot**. On a builtin in Path 1 (claimed-operational), expired PENDING is NOT transparent — claimed-builtin protection persists regardless of retention.
- **OPEN authorizations** become query-time expired once `at_height > entry.m_authorization_height + retention`. Path 2 rejects POOL_REGISTER with an expired auth.

Both checks are pure functions of stored fields — no state mutation at the expiration boundary. Reorg back across the boundary naturally surfaces the entry as live again. This explicitly avoids the beacon-style stateful expiration which mutates state at superblock boundaries and requires reorg-resurrection logic.

**Mempool (not consensus).** When a block connects, a pooled `POOL_REGISTER` leaves the pool with its descendants, and the wallet abandons its own among them, when the CPID's OPEN authorization has expired by the next height and that height would refuse the contract, for any reason. While the CPID has no OPEN authorization, or it has not expired, the sweep removes no `POOL_REGISTER`.

#### Hidden `-pendingpoolretention` override

For regtest runs that need to exercise expiration boundaries without waiting ~30 days of mainnet-paced blocks, the hidden `-pendingpoolretention=N` arg (registered in `init.cpp`) shortens the window. Like every hidden consensus override, it is **ignored on mainnet and testnet** and honoured only on regtest (`ConsensusOverridesAllowed()` in `src/chainparams.h`). The value is **consensus-affecting:** nodes with differing values disagree on POOL_REGISTER admission across expiration boundaries, so a node on a shared network with a different value would fork off it. Mirrors the existing `-blockv15height` pattern in scope.

> **Source:** `src/gridcoin/pool.cpp` `IsPendingExpired` / `IsAuthorizationExpired`; `src/chainparams.cpp` `GetPendingPoolRetention`; `src/init.cpp` hidden_args registration.

### 11.3.2 Registration Burn — 100 GRC

`PoolRegisterPayload::RequiredBurnAmount()` returns `100 * COIN`, set as the `REGISTRATION_BURN` constant on the payload. Pool registration is a heavier on-chain commitment than a beacon (0.5 GRC) or a poll (50 GRC + 100K GRC balance attestation): a pool operator is asking the network and the researchers staking through their pool to trust them with honest BOINC aggregation, infrastructure, and reported policy, sustained over time. The 100 GRC burn ranks pools above polls in cost ordering as a deliberate trust-weight signal.

Symmetric for ADD and REMOVE — keeping a single `RequiredBurnAmount()` per payload type matches the framework's existing pattern, and REMOVE's spam control is structural (the existing-key signature check in `VerifyRegisterAuth`, not the burn). The modest "exit fee" trade-off is acceptable vs. the framework cost of asymmetric burns. Constant rather than consensus parameter — no need for administrative adjustability; the fee scale should be stable across releases.

Defense-in-depth interaction with §11.3.1 (PENDING + OPEN retention): a hypothetical race-attack on a builtin slot is bounded to ~1,200 GRC/year per slot at the 100 GRC × retention-cycle rate, instead of the previous "indefinite war of attrition at 0.5 GRC per round."

> **Source:** `src/gridcoin/pool.h` `PoolRegisterPayload::REGISTRATION_BURN`.

### 11.3.3 Operator Handbook (practical guidance)

- **Submit ADD within ~7 days of receiving Foundation OPEN.** A `POOL_REGISTER ADD` held in mempool through unusual block-inclusion delay can land at a height past `auth_height + retention` → rejected by Path 2 → 100 GRC burn for a tx the chain rejects (not actually burned since rejected at mempool / BlockValidate, but operator wastes fee-estimation + signing work). At 28800-block retention the practical risk is low; the guidance is conservative.
- **Foundation re-OPENs if no claim within ~21 days.** Keeps a comfortable margin before retention expires.
- **Do not bundle OPEN + operator-ADD + Foundation-ratify in the same block.** Every contract in a block is validated against the state before the block; none is applied until the block's transactions have all been validated. An operator ADD therefore cannot use an OPEN in the same block, nor a ratifying `POOL_APPROVE ADD` an operator ADD in the same block, in any order: the contract that depends on the other fails validation and the block is invalid. Stage across blocks: OPEN in block N, operator's ADD in N+1, ratify in N+2.
- **Foundation does not `POOL_APPROVE ADD` before the operator's `POOL_REGISTER ADD` lands.** An ADD on a CPID with no operator-registered entry is refused (§11.1). The protocol does not require the entry to be `PENDING`, though: a named entry with an operator key that is `DELETED` can be ADDed back to `ACTIVE`. Always ratify a real PENDING.

### 11.4 Active Vote Weight Migration

The two consumers of the legacy `g_mining_pools` list in the voting subsystem are migrated to the registry's height-anchored API:

- `src/gridcoin/voting/registry.cpp` `PollReference::GetActiveVoteWeight`
- `src/gridcoin/voting/result.cpp` `VoteCounter::ProcessVote` (via cached `m_pool_cpids_at_start`)

Both call `GetPoolRegistry().ActivePoolsAtHeight(poll_start_height)` where `poll_start_height` is obtained from `PollReference::GetStartingHeight()`. The set used in AVW is therefore anchored to the poll's start height — every node tallying the same poll computes identical AVW even after post-V15 POOL contracts mutate the registry. Pre-V15 the registry returns the grandfathered builtins, whose CPID/name/URL set matches the legacy `g_mining_pools` list (membership, not order — see §11.2).

> **Source:** `src/gridcoin/pool.cpp` `ActivePoolsAtHeight`; consumer sites in `voting/registry.cpp` and `voting/result.cpp`.

### 11.5 Replay-Clamp Special-Case

`RegistryBookmarks::GetLowestRegistryBlockHeight` in `src/gridcoin/contract/registry.h` is extended with a POOL block analogous to the existing SIDESTAKE block: a conditional max that raises a `POOL_REGISTER` or `POOL_APPROVE` bookmark below `GetBlockV15Height()` (which honours `-blockv15height`) up to that height. Before activation `GetBlockV15Height()` is `std::numeric_limits<int>::max()`, so POOL bookmarks clamp to `::max()`. That value drops out: the function returns the lowest height across all registry bookmarks, so a `::max()` entry can never lower the replay floor. With V15 activated, the clamp keeps contract replay from descending below the V15 height while the POOL bookmark is still 0, and keeps a real bookmark once it has advanced past V15.

### 11.6 Staked Input From the Block's Own History

This is a separate rule that activates with block version 15; it is not part of the pool registry above.

The proof-of-stake check (`CheckProofOfStakeV8`) reads the staked input's transaction and the header of the block that confirmed it; that block's time feeds the kernel hash and the minimum stake age. `ReadStakedInput` finds the transaction through the transaction index, which follows the main chain. A transaction broadcast before a fork is usually mined on both sides, in a different block on each, so for a block on a side branch the index can name the other side's block. Below V15 that copy is used, and once the fork outlasts the minimum stake age a node rejects such blocks of a heavier side branch, so it cannot reorganize onto that branch.

From V15, judged at the height of the block being checked, the staked input must be in the block's own history, and the block that confirms it there supplies the time. The fork point is the block's newest ancestor on the main chain (the parent itself when the parent is on the main chain). An indexed main-chain block at or below the fork point is shared history and is used. Otherwise the blocks above the fork point, from the parent down, are searched, and a block whose input is not in its own history fails the check. For a block extending the main chain's tip this is the transaction index's answer, so such blocks are unaffected. The gate applies per checked block, so side-branch blocks below V15 keep the old lookup.

At every height (ungated), when the transaction index has no entry for the staked input, only the blocks above the fork point, from the parent down, are searched. The index covers the main chain, so such an input can only be in the block's own side branch.

> **Source:** `src/gridcoin/staking/kernel.cpp` `ReadStakedInput`, `TakeStakedInputFromOwnHistory`.

### 11.7 Script Verification Flags

From `BlockV15Height`, `GetBlockScriptFlags()` adds `V15_SCRIPT_VERIFY_FLAGS` to
the consensus script flags:

| Flag | Requirement |
|---|---|
| `SCRIPT_VERIFY_DERSIG` | A signature is strictly DER encoded |
| `SCRIPT_VERIFY_LOW_S` | A signature's S value is in the lower half of the curve order |
| `SCRIPT_VERIFY_STRICTENC` | A signature carries a defined hash type, and a public key is in compressed or uncompressed encoding |
| `SCRIPT_VERIFY_NULLDUMMY` | The extra element that `OP_CHECKMULTISIG` removes from the stack is empty |
| `SCRIPT_VERIFY_MINIMALDATA` | A data push uses the shortest push operator, and the operands of `OP_CHECKLOCKTIMEVERIFY` and `OP_CHECKSEQUENCEVERIFY` are minimally encoded. Other numeric operands are not checked for minimal encoding |
| `SCRIPT_VERIFY_CLEANSTACK` | Exactly one element is left on the stack after evaluation. For a pay-to-script-hash spend the stack judged is the redeem script's |

A block is judged with the flags of its own height. A transaction entering the
mempool, and a transaction the miner selects, is judged with the flags of the
tip's next height, the first height at which it can be mined. Relay and block
validity therefore change at the same height.

> **Source:** `GetBlockScriptFlags()` and `ConnectInputs()` in `src/validation.cpp`; `V15_SCRIPT_VERIFY_FLAGS` in `src/policy/policy.h`; `VerifyScript()` and `EvalScript()` in `src/script/interpreter.cpp`. See also §12.1.

### 11.8 Claim Contract Placement

Since block version 11 the coinbase, a block's first transaction, carries
exactly one contract, the block's claim (§7.5). In a version 15 block no other
transaction may carry a `CLAIM` contract. `CheckBlock()` rejects a block that
has one (DoS 100, "claim contract outside the coinbase").

The mempool applies the rule at the height the transaction could be mined at.
When the tip's next height is at or above `BlockV15Height`,
`AcceptToMemoryPool()` refuses a transaction that carries a `CLAIM` contract
(DoS 100, `claim-outside-coinbase`). The wallet's revalidation of its own
transactions follows the mempool rule. The miner leaves out a pooled
transaction that carries one, because a transaction accepted before the height
can still be in the pool after it.

> **Source:** `CheckBlock()` and `AcceptToMemoryPool()` in `src/validation.cpp`; `CWalletTx::RevalidateTransaction()` in `src/wallet/wallet.cpp`; `CreateRestOfTheBlock()` in `src/miner.cpp`.

### 11.9 Size Accounting Without the Superblock

Below block version 15 the serialized block, its superblock included, must not
exceed `MAX_BLOCK_SIZE` (1,000,000 bytes).

In a version 15 block:

- When the block's superblock is well formed, the block's size is measured
  without the superblock (`SER_SKIPSUPERBLOCK`). That size must not exceed
  `MAX_BLOCK_SIZE`.
- Each transaction's size is measured without the superblock, whether or not
  the superblock is well formed, against the same limit.

At every block version the superblock alone must not exceed
`Superblock::MAX_SIZE` (4,000,000 bytes). Violations are rejected with DoS 100
("size limits failed").

> **Source:** `CheckBlock()` and `CheckTransaction()` in `src/validation.cpp`; `Superblock::MAX_SIZE` in `src/gridcoin/superblock.h`.

### 11.10 Block Spacing

Four changes act together from `BlockV15Height`. The first three are validity
rules. The fourth is how the miner stamps a block.

| Constant | Value | Meaning |
|---|---|---|
| `V15_TARGET_SPACING` | 90 s | Target block spacing |
| `V15_RETARGET_TIME_CONSTANT` | 990 s | Time constant of the retarget |
| `V15_SPACING_CAP` | 2,500 s | Largest spacing, of either sign, that the retarget reads |
| `V15_EASING_THRESHOLD` | 300 s | Time since the parent after which the kernel target eases |
| `V15_EASING_DOUBLING` | 256 s | Time over which the eased target doubles |
| `V15_EASING_MAX_DOUBLINGS` | 64 | Limit on the easing |
| `V15_PAST_TIME_BOUND` | 48 s | How far a block's timestamp may be before its parent's |
| `V15_FUTURE_TIME_BOUND` | 48 s | How far a block's timestamp may be ahead of the receiver's adjusted time |

#### Timestamp window

`CheckBlockTime()` applies to blocks of version 12 and above.

| | Below `BlockV15Height` | From `BlockV15Height` |
|---|---|---|
| Earliest timestamp | 128 s before the parent's | 48 s before the parent's |
| Latest timestamp | 128 s ahead of the receiver's adjusted time | 48 s ahead of the receiver's adjusted time |

The earliest timestamp depends only on the parent, so every node gives the same
answer; a block before it is rejected with DoS 50. The latest timestamp depends
on the receiver's clock. From the height, a block more than 48 s and up to
128 s ahead is rejected without a misbehavior score (`REJECT_TIME_TOO_NEW`)
and is acceptable once the receiver's clock reaches the window. A block more
than 128 s ahead is rejected with DoS 25 at every height.

Timestamps of version 12 and later blocks are on the 16 second grid (§12.5), and
48 seconds is three steps of it.

#### Retarget

From the height the next block's base target is

```
next_target = parent_target * exp(2 * (spacing - 90) / 990)
```

- `spacing` is the parent's time minus the time of the block before it. It is
  signed, and is limited to the range -2,500 to 2,500 seconds.
- The arithmetic is fixed point. The exponent of two is
  `floor((spacing - 90) * 2 * 65536 * 1000000 / (990 * 693147))` in units of
  1/65536, and the fractional power of two uses the cubic approximation of
  aserti3-2d.
- The result is limited to the range 1 to `PROOF_OF_STAKE_LIMIT`.

A spacing of 90 seconds leaves the target unchanged.

The rule of §12.3, its difficulty resets included, does not apply from the
height.

#### Kernel target easing

The target that a block's kernel hash is checked against is eased by the time
since the parent:

```
elapsed       = block_time - parent_time
kernel_target = base_target * 2^((elapsed - 300) / 256)    if elapsed > 300
kernel_target = base_target                                otherwise
```

`base_target` is the target in the block's `nBits`. `elapsed` is signed, so a
timestamp before the parent's gets no easing. `elapsed` is read up to
300 + 256 * 64 = 16,684 seconds, and the eased target is limited to
`PROOF_OF_STAKE_LIMIT`. The miner's kernel search and `CheckProofOfStakeV8()`
use the same function.

#### Stake time (miner)

The miner stamps a block with
`max(parent_time - 48, MaskStakeTime(adjusted_now))`. A node whose clock is
behind the parent therefore stamps the earliest valid time. When its clock is
more than 96 seconds behind the parent, that timestamp is outside the node's
own acceptance window; the miner skips the attempt and raises the clock
warning.

> **Source:** the constants, `RetargetLogLinear()`, `EaseTarget()`, `ScaleTargetExp2()` and `GetNextTargetRequired()` in `src/gridcoin/staking/difficulty.h` and `difficulty.cpp`; `GetKernelTarget()`, `GetStakeTime()` and `CheckProofOfStakeV8()` in `src/gridcoin/staking/kernel.cpp`; `CheckBlockTime()` and `AcceptBlock()` in `src/validation.cpp`; `StakeMiner()` in `src/miner.cpp`.

### 11.11 Sidestake and Protocol Entry Values

Both rules are judged at the tip's next height for the mempool and at the
block's height in a block. A contract that fails either is refused with DoS 25.
Entries accepted before the height are not judged again.

**Mandatory sidestake contracts.** From `BlockV15Height`:

- An ADD's allocation, reduced to lowest terms, must be positive, and its
  denominator must divide 10,000. That is a whole number of basis points.
- An ADD is refused when the total of the active mandatory allocations, with
  the destination's current allocation left out, plus the new allocation
  exceeds `MaxMandatorySideStakeTotalAlloc` (25%). A REMOVE is not judged on the
  total.

Below the height the contract's allocation is added to the active total
whatever its action or destination, and the sum is compared with the same
maximum.

**Protocol entries.** From `BlockV15Height` an ADD of a `magnitudeunit` or
`magnitudeweightfactor` entry must carry a value that:

- parses as a fraction, written `n/d` or `n`;
- is positive;
- has a reduced numerator and denominator of at most 1,000,000 each
  (`MAX_MAGNITUDE_ENTRY_TERM`).

A value outside the clamp ranges of §9.3 and §9.4 passes this check and is
clamped where it is used.

From `BlockV15Height` an ADD of a scraper setting's entry must also carry a
value the scraper can use. The key must match exactly, and the value depends
on the setting:

- `scrapersleep`: a whole number from 60,000 to 600,000 (milliseconds), and
  `activebeforesb`: a whole number from 300 to 86,400 (seconds), the ranges that
  `-scrapersleep` (60 to 600 seconds) and `-activebeforesb` are clamped to.
- `SCRAPER_CONVERGENCE_MINIMUM`: a whole number from
  `ScraperConvergenceMinimumFloor` to 4,294,967,295. The floor is 2 on mainnet,
  so a lone scraper never forms a convergence, and 1 on testnet and regtest,
  where a single scraper may form convergences for testing other than the
  convergence pipeline.
- `SCRAPER_MISBEHAVING_NODE_BANSCORE`: a whole number from 0 to 100, the
  default `-banscore`, at which a peer is banned at once.
- `SCRAPER_FILE_RETENTION_TIME`, `EXPLORER_EXTENDED_FILE_RETENTION_TIME` and
  `SCRAPER_CMANIFEST_RETENTION_TIME`: a whole number from 0 to
  9,223,372,036,854,775,807.
- `SCRAPER_DEAUTHORIZED_BANSCORE_GRACE_PERIOD`: a whole number from 60 to 600
  (seconds), the range of `scrapersleep` in seconds, so housekeeping can clear
  a deauthorized scraper's manifests before a node that relays one is
  penalized.
- `SCRAPER_RETAIN_NONCURRENT_FILES`, `SCRAPER_CMANIFEST_RETAIN_NONCURRENT`,
  `SCRAPER_CMANIFEST_INCLUDE_NONCURRENT_PROJ_FILES`,
  `ALLOW_NONSCRAPER_NODE_STATS_DOWNLOAD` and `REQUIRE_TEAM_WHITELIST_MEMBERSHIP`:
  `true`, `false`, `1` or `0`.
- `MAG_ROUND`, `NETWORK_MAGNITUDE` and `CPID_MAG_LIMIT`: a number written with
  digits, a sign, a decimal point and an exponent only, from 1e-6 to 1e12
  (`MIN_SCRAPER_SETTING_DOUBLE`, `MAX_SCRAPER_SETTING_DOUBLE`).
- `SCRAPER_CONVERGENCE_RATIO` and `CONVERGENCE_BY_PROJECT_RATIO`: such a number
  from 1e-6 to 1.
- `TEAM_WHITELIST` and `EXTERNAL_ADAPTER_PROJECTS`: any text that is not empty.

The `addkey` RPC refuses an ADD of a scraper setting whose value the scraper
cannot use, with the reason, at any height. It does not check the
`magnitudeunit` and `magnitudeweightfactor` values.

> **Source:** `SideStakeRegistry::ValidateAtHeight()` in `src/gridcoin/sidestake.cpp`; `ProtocolRegistry::ValidateAtHeight()`, `IsMagnitudeProtocolKey()`, `CheckMagnitudeEntryValue()`, `IsScraperProtocolKey()`, `CheckScraperEntryValue()` and `ParseScraperSettingValue()` in `src/gridcoin/protocol.cpp`; `MAX_MAGNITUDE_ENTRY_TERM`, `MIN_SCRAPER_SETTING_DOUBLE` and `MAX_SCRAPER_SETTING_DOUBLE` in `src/gridcoin/protocol.h`; `ScraperConvergenceMinimumFloor` in `src/consensus/params.h` and `src/chainparams.cpp`; `addkey` in `src/rpc/blockchain.cpp`.

### 11.12 MESSAGE Contracts Disabled

`IsMessageContractEnabled(height)` is true below `MessageContractDisableHeight`.

- **Validity.** `CheckContracts()` rejects a transaction that carries a contract
  of type `MESSAGE`, whatever the contract's action, when the height it is
  judged at is at or above the gate (DoS 100). A transaction in a block is
  judged at the block's height. A transaction entering the mempool is judged at
  the tip's next height.
- **Mempool.** When the block before the gate height connects, the pooled
  transactions that carry a MESSAGE contract are removed with their
  descendants. The wallet abandons its own among them, which releases their
  inputs. A reorganization back across the height does not restore them.
- **Not consensus.** The miner leaves such a transaction out of a block at or
  above the height. From the same height `sendtoaddress`, `sendfrom`,
  `rainbymagnitude` and the GUI send no longer attach a message.

> **Source:** `IsMessageContractEnabled()` in `src/chainparams.h`; `CheckContracts()` in `src/validation.cpp`; the mempool sweep in `src/node/chainman.cpp`; `CreateRestOfTheBlock()` in `src/miner.cpp`.

### 11.13 Poll Eligibility Claims

A poll contract carries a `PollEligibilityClaim`, by which the poll's creator
shows ownership of a balance. Version 1 of the claim covers one address.
Version 2 carries a balance claim over one or more addresses.

- From `PollMultiAddressHeight` a poll's claim must be version 2. Below the
  height a version 2 claim is refused. Both are block rules (DoS 25).
- From `BlockV15Height` a poll's claim names each address key and each output
  once (`PollEligibilityClaim::EntriesDistinct()`). A block with a poll that
  does not is rejected (DoS 25). The mempool applies the rule when the tip's
  next height is at or above the gate (DoS 25, `bad-poll-claim`).

> **Source:** `PollRegistry::BlockValidate()` in `src/gridcoin/voting/registry.cpp`; `PollEligibilityClaim` in `src/gridcoin/voting/claims.h`; `AcceptToMemoryPool()` in `src/validation.cpp`.

### 11.14 Scraper Manifest Project Limit

This is a rule of the scraper network, not of block validity.

A received scraper manifest may list at most

```
nMaxProjects = ceil(W / max(0.5, CONVERGENCE_BY_PROJECT_RATIO)) + 2
```

project entries, where `W` is the number of whitelist entries that are not
deleted. A manifest also lists three pseudo-projects (`VerifiedBeacons`,
`ProjectsAllCpidTotalCredits`, `ProjectPublicKeys`), which are not whitelist
entries. Below `BlockV15Height` they count against `nMaxProjects`. When the
receiver's tip is at or above the height the limit is `nMaxProjects + 3`.

A node that is in sync refuses a manifest over the limit.

A scraper publishes a manifest in one layout: the beacon list is part 0 alone,
each project is the next part alone, in the order of the projects, and there is
no other part. A received manifest must be in that layout.

> **Source:** `CScraperManifest::UnserializeCheck()` and `RecvManifest()` in `src/gridcoin/scraper/scraper_net.cpp`; `MANIFEST_PSEUDO_PROJECTS` in `src/gridcoin/scraper/scraper_net.h`; `ScraperSendFileManifestContents()` in `src/gridcoin/scraper/scraper.cpp`.

### 11.15 Not Consensus, Switched at the Same Height

- **Peer protocol version.** The release that sets `BlockV15Height` uses
  `PROTOCOL_VERSION` 180331. `MIN_PEER_PROTO_VERSION` is 180329, the protocol
  version of the block version 14 mandatory release. 180330 is the version of
  the releases that carry the version 15 code with its height unset. A peer
  below 180329 is disconnected at the handshake. A peer below 180331 is
  disconnected once the node's tip is more than `ProtocolVersionGracePeriod`
  blocks above `BlockV15Height`. The grace period is set per network in
  `src/chainparams.cpp`.
- **PSGT pool.** When the tip is at or above the height, the node keeps a PSGT
  pool and announces a PSGT it adds to the pool to peers at
  `PSGT_PROTO_VERSION` (180330) or above. Four steps also need the node to be
  in sync by block age (`OutOfSyncByAge()`): validating and pooling a PSGT a
  peer sends, sending a pooled PSGT a peer asks for, fetching a PSGT a peer
  announces, and announcing the pooled PSGTs to a peer at the handshake.
- **Pool RPCs.** The RPCs of §11.1 that send pool contracts refuse below the
  height.

> **Source:** `src/version.h`; the version handshake and the PSGT handlers in `src/net_processing.cpp`; `EnsurePoolRegistrationActive()` in `src/rpc/blockchain.cpp`.

### 11.16 Beacon Registry: Removals, Disconnects and the Rebuild

Block validation reads the beacon registry to judge beacon contracts, research
rewards and MRCs, so the registry is consensus state. The rules below take
effect at `BlockV15Height`.

#### Removal

A beacon removal (a `REMOVE` beacon contract, contract version 2 or later) is
valid only when the CPID has a current beacon and the removal's payload carries
that beacon's public key. Block validation and the memory pool apply the same
check; the memory pool judges at the height the transaction would be mined at.

The key is judged again when the removal is applied. A removal that does not
carry the key of the CPID's active beacon then changes nothing and stores no
record.

#### Disconnect

A block is reverted in the inverse order of its connection: its contracts
first, last transaction first, and then its superblock's beacon activations.
Below the height the earlier order applies.

- Reverting an advertisement removes only the records that advertisement's own
  transaction created.
- Reverting a removal restores every record the removal took, a pending beacon
  included, and erases the removal's own record.
- Reverting a superblock returns the beacons it activated to pending and makes
  the beacons those activations replaced active again. It restores the pending
  beacons that superblock expired, and only those, and erases their expiration
  records. Below the height the earlier rule applies.
- When the superblock being disconnected is not the one whose expired set the
  registry holds, the node rebuilds the beacon registry from the chain after
  the disconnect.

#### Replay

A registry replay at startup follows block connection at every height: the
superblock's beacon activations, then the block's contracts.

#### Rebuild at activation

As the last block below `BlockV15Height` connects, each node rebuilds its
beacon registry from the beacon contracts in the chain, and does so again if a
block at that height connects after a disconnect. The first version 15 block is
validated on the rebuilt registry.

> **Source:** `BeaconRegistry::BlockValidate()`, `RemoveCarriesCurrentKey()`, `Delete()`, `Revert()` and `Deactivate()` in `src/gridcoin/beacon.cpp`; `AcceptToMemoryPool()` in `src/validation.cpp`; `RevertContracts()` and `ReplayBlock()` in `src/gridcoin/contract/contract.cpp`; `DisconnectBlocksBatch()` and `ReorganizeChain()` in `src/node/chainman.cpp`; `RebuildBeaconRegistry()` in `src/gridcoin/gridcoin.cpp`.

### 11.17 Polls and Votes

#### Contract validation

From `BlockV15Height` block validation refuses:

- a poll contract with payload version 4 that is not a removal, and a removal
  with any other payload version. A version 4 removal carries only the
  transaction id of the poll it removes. Below the height a removal names its
  poll by title and version 4 is refused;
- a transaction that carries a vote and has more than two outputs (the wallet
  builds one burn output and at most one change output);
- a vote whose balance claim does not name each address key and each output
  once;
- a poll whose text is not valid UTF-8: its title, URL and question, each
  choice's label, and each additional field's name and value.

The memory pool applies the same rules at the height of the next block. From
the height it also refuses, without a misbehavior score, a vote for a poll that
is not registered or has finished, and a vote whose responses are not choices
of its poll. A vote's claim is weighed when the poll is tallied, not when the
vote is validated.

#### Titles

A poll's title key is its title with ASCII white space trimmed from both ends
and ASCII letters lowered. From `BlockV15Height` a new poll whose title key is
held by any poll registered since block version 11, active or removed, or by an
earlier poll of the same block, registers nothing: its transaction is valid,
its burn is spent, and a vote that names it is linked to nothing. No block is
refused over a title. Below the height the earlier rules apply.

The memory pool holds at most one poll per title key, at every height: a
second is refused (`poll-duplicate-title`). From the height, judged at the
tip's next height, it also refuses a poll whose title key the registry holds
(`poll-title-taken`). When a block connects, these pooled polls leave the pool
with their descendants, and the wallet abandons its own among them: a poll with
the title key of a poll in the block, a poll with a claimed output that the
block spends and, from the height, a poll whose title key the registry holds.
These memory pool rules are not consensus.

A removal from the height resolves only to an active poll registered since
block version 11. One that names anything else stores nothing. A removed poll
keeps its title.

#### The poll's window

For a poll whose block is at or above `BlockV15Height`:

- the poll starts at the time of its block and ends at that time plus its
  duration;
- the closing block is the block before the first block, after the poll's
  block, whose time exceeds the end. A later block does not reopen the poll;
- a vote is linked when its block is after the poll's block and at or before
  the closing block. A vote in the poll's own block is never linked, and
  transaction times are not read.

The tally of such a poll is bounded by the closing block, or by the tip while
the poll is open:

- a claimed output is confirmed, and a spend of it is mined, at or before that
  block;
- a beacon confirmed after it supplies no magnitude;
- magnitude comes from the latest superblock at or before it, and the money
  supply is read at it;
- the active vote weight averages from the poll's block through it.

A poll whose block is below the height and whose first block past the end is at
or above it takes the closing block for its end only: a vote in a later block
is not linked, and the tally bounds above use the closing block. Its start, its
end time and the votes in its own block keep the earlier rules. A poll whose
first block past the end is below the height keeps the earlier rules
throughout.

#### Claimed outputs that a vote spends

A claimed output that is spent supplies no weight, except that a coinstake
passes it through to its outputs at the same address. For a poll whose block is
at or above `BlockV15Height`, a transaction that carries a vote, for any poll,
passes the output through in the same way when its block is the poll's block or
a later one. One vote's resolution passes outputs through at most 512 vote
transactions; past that count a vote transaction spends the output like any
other.

#### Disconnects

The poll and vote contracts of a disconnected block are reverted last to first,
at every height. Reverting a poll erases its record and its title; reverting a
removal makes the poll current again; reverting a vote erases its link.

> **Source:** `PollFitsHeight()`, `VoteTxWellShaped()`, `PollRegistry::ValidateAt()`, `BlockValidate()`, `AddPoll()` and the snapshot and vote link functions in `src/gridcoin/voting/registry.cpp`; `VoteResolver::ResolveAmount()` and `VoteCounter` in `src/gridcoin/voting/result.cpp`; `RevertContracts()` in `src/gridcoin/contract/contract.cpp`.

### 11.18 MRCs and the Block's Claim

In a block of version 15:

- no MRC the block pays is for the CPID of the block's own claim;
- the claim lists each MRC under the MRC's own CPID.

The miner selects MRCs by the same check (`MRCEligibleForClaim()`), at every
height.

> **Source:** `BlockRewardRules` in `src/gridcoin/consensus/block_rewards.cpp`; `MRCEligibleForClaim()` in `src/gridcoin/mrc.cpp`; `CreateRestOfTheBlock()` in `src/miner.cpp`.

### 11.19 Beacon Contracts: Payload Version 4, Keys and Times

#### Payload version

From `BlockV15Height` a beacon contract carries beacon payload version 4. A
lower payload version is invalid from the height, and version 4 is invalid
below it. The memory pool judges at the height of the next block.

The signature of a version 4 payload covers the contract's action and the hash
of the record the contract acts on: the CPID's current beacon; for a CPID with
no beacon, its latest removal; and zero for a CPID with neither. The signature
is verified against the record the registry holds when the contract is
validated. The ownership proof is optional in version 4.

#### Keys

From the height a beacon advertisement is refused when its public key is
pending under another CPID, or is the key of another CPID's active beacon that
has not expired at the block's time.

#### Times

From the height a beacon is stamped with the time of its block, and a beacon
contract is judged at the time of its block. Below the height the transaction's
time is used. A beacon recorded below the height keeps its stamp.

> **Source:** `BeaconRegistry::PayloadVersionFitsHeight()`, `SignatureVerifies()`, `CurrentRecordHash()`, `KeyHeldByAnotherCpid()`, `BlockValidate()` and `Add()` in `src/gridcoin/beacon.cpp`.

### 11.20 MRC Payload Version 2 and the MRCs of a Block

An MRC carries the payload version of the block after its last block: version 2
when that height is at or above `BlockV15Height`, and version 1 below. An MRC
of the other version is invalid. The signature of a version 2 payload covers
every field of the payload.

In a block of version 15:

- a block that carries a superblock pays no MRC;
- each MRC leaves the foundation a share of its fee; a zero foundation
  allocation meets the rule;
- the MRCs are paid at different addresses.

The miner follows the three rules at every height, by the functions block
validation uses.

> **Source:** `MRC::VersionForBlock()`, `MRCLeavesFoundationShare()`, `MRCPaidAtNewAddress()` and `BlockMayPayMRCs()` in `src/gridcoin/mrc.cpp`; `ValidateMRC()` in `src/validation.cpp`; `BlockRewardRules` in `src/gridcoin/consensus/block_rewards.cpp`; `CreateRestOfTheBlock()` in `src/miner.cpp`.

### 11.21 Research Rewards Against the Accrual

From block version 15 the research reward that a block's claim states, and the
research reward of an MRC, are checked against the CPID's accrual (§7.3).

A block's claim goes by the version of the block. An MRC is checked for the
block after the MRC's last block: block validation passes the block's parent,
the miner the block it builds on, and the mempool the tip. The rule applies to
an MRC when that next height is at or above `BlockV15Height`, which is the
height at which a block has version 15 (§12.2).

> **Source:** `BlockRewardRules::CheckResearchReward()` in `src/gridcoin/consensus/block_rewards.cpp`; `ValidateMRC()` in `src/validation.cpp`.

### 11.22 Agreement of Scraper Manifests

From `BlockV15Height` the construction of a convergence at the manifest level
and the validation of a superblock by manifest go by the agreements that
`ManifestsAgreedBySupermajority()` gives:

- Manifests agree when they have the same part hashes in the same order, the
  same consensus block and the same project names in the same order.
- The content hash of a manifest in an agreement is the hash of its part hashes
  and its consensus block, as the node computes it from the manifest.
- An agreement is of a supermajority (`NumScrapersForSupermajority()`) of the
  scrapers that hold manifests: that many scrapers each hold a manifest in it.
- The agreements are ordered by the time of their latest manifest, latest
  first.

The construction builds the convergence from the latest agreement. The
validation rebuilds the superblock from each agreement that has the
superblock's convergence hint.

The construction goes by the height after the best block, the height of the
block that a superblock made from the convergence is staked in. The validation
goes by the height of the block that carries the superblock. The convergence by
project and its validation are not changed.

> **Source:** `ManifestsAgreedBySupermajority()` and `ScraperConstructConvergedManifest()` in `src/gridcoin/scraper/scraper.cpp`; `SuperblockValidator::TryByManifest()` in `src/gridcoin/quorum.cpp`.

### 11.23 Sync State of the Scraper and Superblock Code

From `BlockV15Height` the scraper and superblock code treats the node as in
sync until the block before the tip is one hour old.

Code that works on a block goes by that block's height. Code with no block in
hand goes by the height after the best block.

> **Source:** `EvaluateScraperSync()` and `ScraperOutOfSync()` in `src/validation.cpp`.

### 11.24 Statistics Values

From `BlockV15Height` the statistics that make a superblock follow four rules
for the values in them:

- A record of a project part is one CPID's total credit, RAC time and RAC for
  that project. A record is passed over when one of the three is not finite or
  is negative.
- A record's magnitude is its share of the project's RAC total only when that
  total is above zero. A project without such a total gives no magnitude.
- A project's total credit across all CPIDs that is not finite or is negative
  is taken as zero.
- A value that a superblock stores as an integer is rounded. A value that is
  not a number or is below zero is stored as zero, and a value at or above 2^64
  as the largest 64-bit unsigned integer.

The statistics carry which rules they were made under, and a superblock built
or hashed from them converts under the same rules. Superblock validation goes
by the height of the block that carries the superblock. The scraper, which has
no block to go by when it computes statistics, goes by the chain height it
sees, as it does for the superblock version.

> **Source:** `ProcessProjectStatsFromStreamByCPID()` and the `GetScraperStats...()` functions in `src/gridcoin/scraper/scraper.cpp`; `RoundStatsValue()` in `src/gridcoin/superblock.cpp`; `SuperblockValidator` in `src/gridcoin/quorum.cpp`.

### 11.25 Scraper Manifest Signature Form

This is a rule of the scraper network, not of block validity.

A scraper signs a manifest with `CKey::Sign()`. When the receiver's tip is at
or above `BlockV15Height`, a received manifest's signature must have the form
that `CKey::Sign()` writes.

> **Source:** `CScraperManifest::UnserializeCheck()` and `RecvManifest()` in `src/gridcoin/scraper/scraper_net.cpp`.

### 11.26 Scraper Settings from Protocol Entries

This is a rule of the scraper and superblock code, not of block validity.

The scraper reads its settings from the protocol entries on each pass, by the
rule for the chain tip it sees.

- Below `BlockV15Height` a setting takes the value of its active entry when
  the value parses, and otherwise keeps the value it has. `MAG_ROUND`,
  `NETWORK_MAGNITUDE` and `CPID_MAG_LIMIT` also keep their value for an entry
  of zero or less. An entry that is deleted, or that a reorganization takes
  away, leaves its value in place until the node restarts.
- At or above `BlockV15Height` a setting takes its newest usable entry, that
  is, one whose value passes the check of §11.11. When the current entry is
  not usable, the scraper walks back through the entries it replaced to the
  newest usable one, and stops at a deletion. With no usable entry the setting
  takes the value the node started with: its built-in default, or for
  `scrapersleep` and `activebeforesb` the value set from `-scrapersleep` or
  `-activebeforesb` at startup. A node that has run for a while and one that
  has just started hold the same settings once each has made its first pass.

> **Source:** `ScraperApplyAppCacheEntries()`, `ScraperApplyStartupArgs()` and `ScraperTipAtV15()` in `src/gridcoin/scraper/scraper.cpp`; `ProtocolRegistry::TryLastUsableScraperEntry()` in `src/gridcoin/protocol.cpp`.

---

## 12. Cross-Cutting Consensus Rules

### 12.1 Script Verification Flags

Script verification flags vary by block version:

| Block Version | Consensus Flags |
|---|---|
| All versions | `SCRIPT_VERIFY_P2SH` |
| v14+ | + `SCRIPT_VERIFY_CHECKLOCKTIMEVERIFY` + `SCRIPT_VERIFY_CHECKSEQUENCEVERIFY` |
| v15+ (testnet 3,355,000; mainnet not yet scheduled) | + `V15_SCRIPT_VERIFY_FLAGS` = LOW_S, DERSIG, STRICTENC, NULLDUMMY, MINIMALDATA, CLEANSTACK |

Mempool acceptance uses the same consensus flags, taken at the tip's next height. The mempool-only
tier, `POLICY_SCRIPT_VERIFY_FLAGS` in `ConnectInputs()`, is currently empty.
`STANDARD_SCRIPT_VERIFY_FLAGS` (built on `MANDATORY_SCRIPT_VERIFY_FLAGS` = P2SH | DERSIG | NULLDUMMY)
is used only for wallet signing, PSGT and raw-transaction checks.

> **Source:** `GetBlockScriptFlags()` and `ConnectInputs()` in `src/validation.cpp`; `V15_SCRIPT_VERIFY_FLAGS`, `STANDARD_SCRIPT_VERIFY_FLAGS` and `MANDATORY_SCRIPT_VERIFY_FLAGS` in `src/policy/policy.h`

### 12.2 Block Version Enforcement

Blocks must meet the minimum version required at their height. Blocks below
the mandatory version for their height are rejected:
- Version 8 mandatory after `BlockV8Height`
- Each subsequent version mandatory after its activation height
- A block below the version its height requires is rejected with DoS 20
  ("reject too old")
- A block below a version's activation height must not carry that version or
  a later one (DoS 100, "reject too new")
- The miner stamps the version that its block's height requires

> **Source:** `AcceptBlock()` in `src/validation.cpp`; `ComputeBlockVersion()` in `src/miner.cpp`

### 12.3 Difficulty Retargeting

The rule in this section applies below `BlockV15Height`. From that height the
retarget is log-linear in the parent spacing (§11.10).

- Target block spacing: **90 seconds** (post-protocol v2), **60 seconds**
  (pre-protocol v2)
- Target timespan: **16 minutes** (960 seconds)
- Retarget interval: `nInterval = TARGET_TIMESPAN / nTargetSpacing` = 960 / 90 = **10**
  (integer division)
- Algorithm: exponential moving average toward target spacing

```
bnNew = bnPrev * ((nInterval - 1) * nTargetSpacing + nActualSpacing + nActualSpacing)
                / ((nInterval + 1) * nTargetSpacing)
```

where `nInterval = TARGET_TIMESPAN / nTargetSpacing`

- If `nActualSpacing < 0`, it is reset to `nTargetSpacing`
- Result clamped to `PROOF_OF_STAKE_LIMIT` (~arith_uint256() >> 20)
- Special difficulty resets:
  - Heights 91,387–91,500 (mainnet): reset to limit (Dec 2014 difficulty fix)
  - Any time current difficulty (`GetCurrentDifficulty()`) > 900,000: reset to limit
  - The separate 10^16 threshold is not a reset: `CheckBlock()` rejects blocks above it when
    height > `nGrandfather` (see §3.6)

> **Source:** `GRC::GetNextTargetRequired()`, `TARGET_TIMESPAN` and `PROOF_OF_STAKE_LIMIT` in `src/gridcoin/staking/difficulty.cpp`; the 10^16 rejection is in `CheckBlock()` in `src/validation.cpp`

### 12.4 Stake Modifier Computation

The stake modifier is a 64-bit value recomputed every `nModifierInterval`
(10 minutes). It is built by selecting 64 blocks from candidates in a time
window and assembling their entropy bits:

1. Find the last generated stake modifier and its time
2. If not enough time has elapsed since the last modifier, reuse it
3. Collect candidate blocks in a selection interval
4. Sort candidates by timestamp (with block hash as tiebreaker)
5. For each of 64 rounds, select a block using a hash of (proof hash +
   previous modifier), favoring PoS blocks (hash >> 32)
6. Each selected block contributes one entropy bit to the new modifier

Special case: mainnet height 1,009,994 has a hardcoded modifier reset to
`0xdf209a3032807577` to correct a bug from the grandfather rule era.

> **Source:** `GRC::ComputeNextStakeModifier()` and its helpers in `src/gridcoin/staking/kernel.cpp`

### 12.5 Stake Timestamp Mask

The `STAKE_TIMESTAMP_MASK` is 15 (0xF), which means:
- Stake timestamps have 16-second granularity (bottom 4 bits zeroed)
- `MaskStakeTime(t) = t & ~15`
- Enforced explicitly in coinstake validation for v12+ blocks
- Used implicitly in the v8 kernel hash computation for all v8+ blocks
- The wallet's staking loop iterates once per (UTXO selection and
  traversal time) + 8 seconds of sleep. As long as that total is
  <= 16 seconds, every mask quantum is covered. In practice, most
  computer/wallet combinations complete a loop iteration in well under
  16 seconds, meaning the loop traverses twice within the same quantum —
  but the second pass is degenerate because the masked timestamp has not
  changed, so the kernel hash is identical. Only one successful stake
  can occur per 16-second quantum. The staking status tracker uses
  these quantized intervals to compute actual staking efficiency
  (cumulative since last wallet restart) by counting mask intervals
  elapsed vs. successful stakes.

> **Source:** `STAKE_TIMESTAMP_MASK`, `MaskStakeTime()` in `src/gridcoin/staking/kernel.h`; `src/gridcoin/staking/status.cpp`

### 12.6 Transaction Version Requirements

- Transaction version 1: Legacy transactions, no contracts
- Transaction version 2: Required for binary contracts (v11+); enables
  sequence lock enforcement (BIP68 at v14+)

### 12.7 Contract Burn Fees

A transaction that carries a contract must have `OP_RETURN` outputs whose
total is at least the contract's burn fee. Administrative contracts pay the
burn as well; they also need an input from the master key.

| Contract | Burn fee |
|---|---|
| Standard (beacon, project, protocol, scraper, sidestake, `POOL_APPROVE`) | **0.5 GRC** |
| Poll | 50 GRC, plus 0.001 GRC for each output its eligibility claim names |
| Vote | 0.01 GRC, plus the fee of its weight claim: 0.01 GRC for a magnitude claim by a CPID, and 0.01 GRC for each address plus 0.001 GRC for each output in its balance claim |
| MRC | 0.01 GRC |
| `POOL_REGISTER` | 100 GRC (§11.3.2) |
| MESSAGE (below `MessageContractDisableHeight`) | 0.001 GRC up to 1,000 bytes; above that, 0.001 GRC per 1,000 bytes |

> **Source:** `Contract::STANDARD_BURN_AMOUNT` in `src/gridcoin/contract/contract.h`; each payload's `RequiredBurnAmount()` (`src/gridcoin/voting/payloads.h`, `src/gridcoin/voting/vote.h`, `src/gridcoin/voting/claims.h`, `src/gridcoin/mrc.h`, `src/gridcoin/pool.h`, `src/gridcoin/tx_message.h`); `CheckContracts()` in `src/validation.cpp`

### 12.8 Superblock Spacing

Superblocks are produced approximately once per day:
- Pre-height 364,500 (mainnet): every 43,200 seconds (12 hours)
- Post-height 364,500 (mainnet): every 86,400 seconds (24 hours)
- Testnet: always 86,400 seconds

> **Source:** `GetSuperblockAgeSpacing()` in `src/chainparams.h`

### 12.9 Coinbase Maturity

Coinbase and coinstake outputs require a minimum depth before they can be
spent:
- Mainnet: **100** blocks (+10 for `GetBlocksToMaturity()`)
- Testnet: **10** blocks

> **Source:** `nCoinbaseMaturity` in `src/validation.cpp`; `CMerkleTx::GetBlocksToMaturity()` in `src/wallet/wallet.cpp`; testnet value set in `LoadBlockIndex()` (`src/node/blockstorage.cpp`)

---

## 13. Coinstake Output Structure Summary

| Block Version | Base Limit | MRC Limit | Mandatory SS Limit | Total Max |
|---|---|---|---|---|
| ≤ 9 | 3 | 0 | 0 | **3** |
| 10–11 | 8 | 0 | 0 | **8** |
| 12 (mainnet) | 10 | 10 | 0 | **20** |
| 12 (testnet) | 10 | 3 | 0 | **13** |
| 13+ (mainnet) | 10 | 10 | 4 | **20** |
| 13+ (testnet) | 10 | 3 | 4 | **13** |

Notes:
- The "base limit" for v12+ includes room for voluntary sidestakes and the
  staker's own split outputs
- MRC limit includes the foundation sidestake output (1 slot) when the
  foundation allocation is nonzero
- Mandatory sidestake outputs come from the base limit allocation, not in
  addition to it
- `GetCoinstakeOutputLimit()` returns base + MRC (the total)
- `GetMandatorySideStakeOutputLimit()` returns 4 for v13+, 0 otherwise

> **Source:** `src/validation.cpp` — `GetCoinstakeOutputLimit()`, `GetMandatorySideStakeOutputLimit()`, `GetMRCOutputLimit()`

---

## 14. Contract Payload Version Matrix

This table shows the current (maximum) payload version for each contract type
and when each version was introduced:

| Contract Type | v1 | v2 | v3 | v4 |
|---|---|---|---|---|
| **Envelope** | Legacy string | v11+ | v13+ (Scraper/Protocol native) | — |
| **Beacon** | Legacy string | v11+ | v14+ (ownership proof) | v15+ (signature covers the action and the record acted on, §11.19) |
| **Claim** | Legacy string | v11+ † | v11+ (coinstake in sig) | v12+ (MRC map) |
| **Poll** | Legacy string | v11+ | v12+ (PollV3Height) | v15+ (removal by transaction id only, §11.17) |
| **Vote** | v11+ ‡ | — | — | — |
| **Project** | Legacy K-V | v12+ (ProjectV2Height) | v13+ (gated by contract v3) | v13+ (ProjectV4Height) |
| **Protocol** | Legacy K-V | v13+ (contract v3) | — | — |
| **Scraper** | Legacy K-V | v13+ (contract v3) | — | — |
| **Superblock** | Legacy string | v11+ (SHA256 hash) | v13+ (SuperblockV3Height) | — |
| **MRC** | v12+ | v15+ (by the height after the MRC's last block; signature covers every field, §11.20) | — | — |
| **Sidestake** | v13+ | — | — | — |
| **Pool register** | v15+ | — | — | — |
| **Pool approve** | v15+ | — | — | — |

For most payloads, v1 is the pre-binary legacy form (string or appcache K-V)
that gets parsed into a v1 instance, and v2 is the first native-binary format.
MRC, Sidestake, and Vote are exceptions: their v1 *is* native binary and they
have no legacy v1 entry — MRC and Sidestake never had a pre-binary form at
all, and pre-v11 votes live in a separate `LegacyVote` class rather than
being parsed as Vote v1.

Notes:
- The envelope is the outer container that wraps every payload. Envelope v2
  introduced the binary `vContracts` field on transactions at v11, dropping
  the v1 signature/pubkey that lived alongside the legacy hashBoinc XML.
  Envelope v3 at v13 completes the transition by moving the last two
  appcache-backed payloads (Scraper, Protocol) to native binary.
- Protocol and Scraper payloads were legacy K-V (appcache) through v11/v12;
  their payload v2 coincides with envelope v3 at v13.
- † Claim v2 was the initial binary-serialized format introduced during v11
  development. It was superseded by v3 (coinstake in signature) before v11
  activated on mainnet — no v11+ block has ever contained a v2 claim. The
  miner unconditionally emits v3 for pre-v12 blocks (`CreateGridcoinReward()` in `src/miner.cpp`),
  and there is no consensus rule keying claim version to height; v2 remains
  only as a serialization branch retained for completeness.
- The pool payloads are native binary at v1, like MRC and Sidestake.
- The poll payload's eligibility claim has its own version, 1 or 2, set by
  `PollMultiAddressHeight` (§11.13).
- ‡ Vote v1 is native binary, introduced at v11 alongside the binary contract
  system. Unlike the other "v1 is the legacy form" payloads, pre-v11 votes
  are represented by a separate `LegacyVote` class (`src/gridcoin/voting/vote.h`)
  and are not parsed as Vote v1.

Current `CURRENT_VERSION` constants:

| Type | `CURRENT_VERSION` | Source |
|---|---|---|
| Contract (envelope) | 3 | `Contract::CURRENT_VERSION` (`src/gridcoin/contract/contract.h`) |
| Beacon (BeaconPayload) | 4 | `BeaconPayload::CURRENT_VERSION` (`src/gridcoin/beacon.h`) |
| Claim | 4 | `Claim::CURRENT_VERSION` (`src/gridcoin/claim.h`) |
| Poll (PollPayload) | 3 (a removal from v15 is `REMOVE_BY_TXID_VERSION`, 4) | `PollPayload::CURRENT_VERSION` and `PollPayload::REMOVE_BY_TXID_VERSION` (`src/gridcoin/voting/payloads.h`) |
| Vote | 1 | `Vote::CURRENT_VERSION` (`src/gridcoin/voting/vote.h`) |
| Project (ProjectEntry) | 4 | `ProjectEntry::CURRENT_VERSION` (`src/gridcoin/project.h`) |
| Protocol (ProtocolEntryPayload) | 2 | `ProtocolEntryPayload::CURRENT_VERSION` (`src/gridcoin/protocol.h`) |
| Scraper (ScraperEntryPayload) | 2 | `ScraperEntryPayload::CURRENT_VERSION` (`src/gridcoin/scraper/scraper_registry.h`) |
| Superblock | 3 | `Superblock::CURRENT_VERSION` (`src/gridcoin/superblock.h`) |
| MRC | 2 | `MRC::CURRENT_VERSION` (`src/gridcoin/mrc.h`) |
| Sidestake (SideStakePayload) | 1 | `SideStakePayload::CURRENT_VERSION` (`src/gridcoin/sidestake.h`) |
| Pool register (PoolRegisterPayload) | 1 | `PoolRegisterPayload::CURRENT_VERSION` (`src/gridcoin/pool.h`) |
| Pool approve (PoolApprovePayload) | 1 | `PoolApprovePayload::CURRENT_VERSION` (`src/gridcoin/pool.h`) |

---

## 15. Reward Formula Summary

### 15.1 Pre-v10: Coin-Year Interest

```
staking_reward = coin_age * interest_rate * 33 / (365 * 33 + 8)
```

Where `interest_rate` follows the schedule in [Section 3.4](#34-pre-v10-coin-year-interest-rate-staking-reward).

Research reward (Research Age, pre-v11):
```
research_reward = accrual_days * avg_magnitude * magnitude_unit * COIN
```

Capped at `MaxResearchSubsidy * 255 * COIN` per block.

### 15.2 V10+: Constant Block Reward

```
staking_reward = GetConstantBlockReward(pindexLast)
```

- Default: 10 GRC
- Configurable via `"blockreward1"` protocol entry
- Pre-v13 clamp: [0, 20 GRC]
- V13+ clamp: [0, 500 GRC]

> **Source:** `GRC::GetConstantBlockReward()` in `src/gridcoin/staking/reward.cpp`

### 15.3 Research Accrual: Snapshot (v11+)

```
accrual = snapshot_balance + delta_accrual
delta_accrual = magnitude * magnitude_unit * elapsed_days * COIN
```

Where:
- `snapshot_balance` is the accumulated accrual stored per-CPID at the last
  tally point
- `magnitude` comes from the active superblock
- `magnitude_unit` = 1/4 (fixed, pre-v13) or configurable (v13+)
- `elapsed_days` = time since the active superblock, in days

### 15.4 Maximum Research Subsidy Schedule

The daily maximum research subsidy per CPID decreased over time (see
[Section 3.3](#33-research-age-mainnet--364501)). From Nov 20, 2015 onward,
the cap is **50 GRC/day** per CPID. Maximum single-block payout:
50 × 255 = **12,750 GRC**.

> **Source:** `GetMaxResearchSubsidy()` in `src/gridcoin/accrual/research_age.h`

### 15.5 MRC Fees (v12+)

When a researcher submits an MRC:
1. If within the zero-payment interval (14 days mainnet / 10 min testnet since
   last reward): **100%** of the MRC reward is forfeited as fees
2. Otherwise: fees start at **40%** and decay over time
3. MRC fees are split between the staker and the foundation sidestake

From block version 15 a block's MRCs also follow §11.20: a block that carries a
superblock pays none, each leaves the foundation a share of its fee, and each
is paid at a different address.

> **Source:** `MRC::ComputeMRCFee()` in `src/gridcoin/mrc.cpp`; parameters `Consensus::Params::InitialMRCFeeFractionPostZeroInterval` and `MRCZeroPaymentInterval` in `src/consensus/params.h`

---

## 16. Block Version 16 — Post-Quantum Addresses and Signatures

**Activation:** Mainnet _not yet activated_, Testnet _not yet activated_

Block version 16 is the gate of the transition to post-quantum signatures. Its
rules come into the code in stages, and this chapter lists the ones that are
there. `BlockV16Height` is `std::numeric_limits<int>::max()` on every network,
and the rules are inactive, until a mandatory release sets it. The chapter
stands after the summaries so that no section is renumbered while the rules are
still arriving.

| Rule from the activation height | Gate | Section |
|---|---|---|
| A block at or above the height is version 16, and a block below it is not | `BlockV16Height` | §12.2 |
| A coinstake output to a two-part address or a script address has a destination | block version 16 | §16.2 |
| A mandatory sidestake contract may name a two-part address or a script address | `BlockV16Height` | §16.2 |
| A transaction's version is 1, 2 or 3, and a version 3 transaction is written with a signature section. A coinbase holds none. Below the height a transaction written with one is refused | block version 16 | §16.4 |
| An input that spends an output of either form of §16.1 has an empty script and is satisfied by the transaction's signature section | `BlockV16Height` | §16.5 |
| A block's signature sections are measured apart from its body and held to 8,000,000 bytes, and each entry is one signature operation | block version 16 | §16.6 |

### 16.1 The Two Address Forms

An address of either form carries a 32-byte hash. Each hash is a tagged hash
(the tag string hashed with SHA-256, that digest twice, then the data, in one
SHA-256) over the network's four message-start bytes first, so an address of one
network is not an address of another.

| Form | Tag string | Hashed after the network's bytes | Output script | String |
|---|---|---|---|---|
| Two-part address | `Gridcoin/address/two-part` | The owner key's identifier (32 bytes), then the staker part (a staking key's identifier, or 32 zero bytes for no staker) | `OP_1`, then a push of the 32 bytes | `grc1p...` |
| Script address | `Gridcoin/address/script` | The script's bytes | `OP_2`, then a push of the 32 bytes | `grc1z...` |

- The output script is exactly 34 bytes. `Solver()` gives it the type
  `TX_TWO_PART_ADDRESS` or `TX_SCRIPT_ADDRESS`. A script of another length,
  another opcode or another push is not of either type.
- The string is Bech32m (BIP 350) with the prefix `grc` on mainnet, `tgrc` on
  testnet and `grcrt` on regtest. The character after the separator is `p` for
  a two-part address and `z` for a script address. A string decodes as an
  address only with the node's own network's prefix, one of those two
  characters, exactly 32 bytes and a Bech32m checksum.
- The node reads and writes the strings at any height: whether a string is an
  address does not depend on the tip. What is done with such an address below
  the activation height is in §16.2 and §16.3. No rule below the activation
  height treats an output of either shape as other than a script it does not
  know.
- An output of either form is spent as §16.5 describes, from the activation
  height.

> **Source:** `TwoPartAddressHash` and `ScriptAddressHash` in `src/script/script.h` and `src/script/script.cpp`; `Solver()` in `src/script/standard.cpp`; `EncodeDestination()` and `DecodeDestination()` in `src/key_io.cpp`; `Bech32HRP()` in `src/chainparams.h`.

### 16.2 Coinstake Outputs and Mandatory Sidestakes

**Coinstake outputs.** From block version 13 each output of a coinstake between
the empty first output and the MRC outputs must have a destination, or the
block is refused ("Coinstake destination is invalid" for the coinstake's own
output, "Coinstake vout[n] has invalid destination" for the others). The same
holds for the foundation's output of MRC fees, from block version 12.

- In a block of version 13 to 15 (12 to 15 for the foundation's output) an
  output of either shape of §16.1 has no destination, and the block is
  refused, as a node that does not know the two shapes refuses it. Below those
  versions the outputs' destinations are not read.
- In a block of version 16 such an output has its destination. After the
  coinstake's own output it is a sidestake like any other, and it satisfies a
  mandatory sidestake to that address. The coinstake's own output still pays
  the public key that signs the block, and the foundation's output still pays
  the foundation's address.

**Mandatory sidestake contracts.** A contract whose entry names a two-part
address or a script address is refused below `BlockV16Height`, whatever its
action, and is judged by the rules of §11.11 from it. It is judged at the tip's
next height for the mempool and at the block's height in a block. In a block
the refusal carries DoS 25. In the mempool it carries no score
("bad-sidestake-destination"): it depends on the node's own height.
A node that does not know the two forms refuses such an entry in every case:
it finds no destination where the form's place is named. It does not step over
the 32 bytes of the hash, so it reads the rest of the entry, and of the
transaction, from the wrong offset, and either refuses the entry for its
missing destination or fails to read the transaction.

> **Source:** `BlockRewardRules::ExtractCoinstakeDestination()` and `ValidateMandatorySidestakeOutputs()` in `src/gridcoin/consensus/block_rewards.cpp`; `SideStakeRegistry::ValidateAtHeight()` and `SideStakeRegistry::DestinationFitsHeight()` in `src/gridcoin/sidestake.cpp`; `AcceptToMemoryPool()` in `src/validation.cpp`.

### 16.3 Not Consensus, Switched at the Same Height

- **Relay.** An output of either shape of §16.1 is standard when the next block
  is version 16, and not before. Until then the mempool refuses a transaction
  with such an output ("tx-nonstandard"). A payment the wallet makes to one is
  refused there and abandoned, and its inputs are free again.
- **Relay of a version 3 transaction.** The version relay passes is no more
  than 2 while the next block is below version 16, and no more than 3 from it.
  A transaction's base part (§16.4) is held to `MAX_STANDARD_TX_SIZE` (100,000
  bytes), which for a transaction with no signature section is the whole of it,
  as before. A section is held to 160,000 bytes, its two marker bytes counted.
  An input that spends an output of either form is standard, with an empty
  script, when the next block is version 16. What a section shows for a script
  address is passed only where the script is one of two templates with the
  arguments that template takes: a multisignature over 1 to 20 key identifiers,
  and a hash time-locked contract that names its two parties by key identifier.
  Any other script is valid where §16.5 allows it and waits for a block whose
  staker takes it.
- **The fee.** The minimum fee counts every byte of a transaction, a signature
  section's included. The step by which the fee rises as a block fills reads
  the block's body, so a section's bytes are left out of that size.
- **The miner's limits.** `-blockmaxsize` bounds the body the miner builds, as
  before, measured without signature sections. The sections it takes are bounded
  apart: 2,000,000 bytes by default, and `-blockmaxsigsectionsize` sets it from
  nothing to the 8,000,000 of §16.6. The miner judges a transaction's form
  (§16.4) by the version of the block it builds.
- **The address book.** The wallet books an address of either form (its label,
  account or purpose) when the next block is version 16, and not before. A
  release that does not know the forms reads such a record as an entry with no
  address, which it shows as an empty row and cannot remove, so none is written
  early. A record that a wallet file already holds is read at any height, and
  may be removed at any height.
- **The contract command.** `addkey` refuses to make a mandatory sidestake
  contract that names an address of either form until the next block is version
  16, before it builds anything. The mempool would refuse the contract (§16.2),
  and the wallet would be left with an abandoned transaction whose contract a
  release that does not know the forms cannot read.
- **The miner.** Below block version 16 the miner leaves a staker's own
  sidestake to an address of either form out of the coinstake, and logs that it
  did.
- **The signature schedule.** The node's table of signature schemes admits a
  hash-based key (SLH-DSA-SHA2-128s) for an owner and a lattice key (ML-DSA-44)
  for a staker or a scraper from `BlockV16Height`. An owner's hash-based
  signature is verified in a transaction's signature section (§16.5). No rule
  verifies a lattice signature yet.

> **Source:** `IsStandardTx()`, `AreInputsStandard()` and `AreShownScriptsStandard()` in `src/policy/policy.cpp`; `MatchKeyIdMultisig()` in `src/script/standard.cpp`; `ParseHTLCKeyIdScript()` in `src/htlc.cpp`; `GetMinFee()` in `src/policy/fees.h`; `CWallet::CommitTransaction()` and `CWallet::CanBookAddress()` in `src/wallet/wallet.cpp`; `addkey()` in `src/rpc/blockchain.cpp`; `SplitCoinStakeOutput()`, `CreateRestOfTheBlock()` and `BlockMaxSigSectionSize()` in `src/miner.cpp`; `SignatureSchemes()` in `src/chainparams.cpp`.

### 16.4 The Version 3 Transaction and Its Signature Section

A transaction that holds a signature section is version 3. It is written as a
version 2 transaction is, with two additions: the bytes `00 01` between the
time and the count of inputs, and the section after the contracts.

- **How a reader knows.** A version 3 transaction whose count of inputs reads
  as zero and is followed by the byte `01` was written with a section. A valid
  transaction has an input, so no transaction that is valid without a section
  has those bytes there. The reader looks for them in a version 3 transaction
  alone. In any other version the same bytes are what they always were, a
  transaction with no inputs and one output, so every transaction of version 1
  or 2 is read byte for byte as before. A section held by a transaction that is
  not version 3 cannot be written.
- **The section** is a count of addresses and each address shown, then a count
  of entries and each entry. Counts and positions are compact sizes.
  - An address begins with a byte for its kind. Kind 1 is a two-part address:
    the owner key's identifier and the staker part, 32 bytes each (§16.1). Kind
    2 is a script address: the script with its length, then a count of
    arguments and each argument with its length. A transaction with another
    kind cannot be read.
  - An entry is the algorithm's tag, the public key, the count of the inputs it
    signs for and each input's position, and the signature. The tag fixes the
    length of the key and of the signature, so neither is written with a
    length. A transaction with another tag cannot be read.

| Tag | Algorithm | Key | Signature |
|---|---|---|---|
| `0x01` | SLH-DSA-SHA2-128s (FIPS 205) | 32 bytes | 7,856 bytes |
| `0x02` | ML-DSA-44 (FIPS 204) | 1,312 bytes | 2,420 bytes |

- **The hash and the base part.** A transaction's hash is over the transaction
  as it is written to be hashed, the two marker bytes and the section included.
  That is the form the hash has always been over: each contract's payload is
  in it as that payload is written to be hashed. A transaction's base part is
  the same transaction without the two marker bytes and without the section. A
  block's body is measured by base parts (§16.6), and the hash that a
  signature in an input's script signs leaves the section out.

A transaction's form is judged by the version of its block, and in the mempool
by the version of the next block.

| Where | Refused | With |
|---|---|---|
| Below block version 16 | A transaction written with a signature section | `bad-txns-sigsection-early`: DoS 10 in a block, and no score in the mempool |
| From block version 16 | A version below 1 or above 3 | DoS 100, `bad-txns-version` |
| From block version 16 | A coinbase written with a section | DoS 100, `bad-cb-sigsection` |
| From block version 16 | A version 3 transaction written with no section | DoS 100, `bad-txns-sigsection-missing` |

- **The mempool's refusal below version 16 has no score.** It depends on the
  node's own height.
- **A coinbase holds no section.** It spends no output, so the rules of §16.5
  are never asked of it.
- **A release that does not know the two marker bytes** reads a transaction
  written with them as one with no inputs, if it can read the rest of the bytes
  at all, and refuses it. So both refuse it. In a block this release gives the
  score such a release gives a transaction with no inputs.

> **Source:** `SerializeTransaction()` and `UnserializeTransaction()` in `src/primitives/transaction.h`; `TxSignatureSection`, `TxShownAddress` and `TxSignatureEntry` in `src/primitives/sigsection.h`; `CheckTransactionForm()` in `src/validation.cpp`, called by `CheckBlock()` and `AcceptToMemoryPool()`; `SignatureHash()` in `src/script/interpreter.cpp`.

### 16.5 Spending an Output of Either Address Form

From `BlockV16Height`, `ConnectInputs()` judges a transaction's signature
section against the outputs the transaction spends. The height is the block's
own, and for the mempool the tip's next. Below it an output of either shape is
a script the rules do not know, judged by the script rules as before, and a
section is not read (§16.4 has refused it).

The rules, in the order they are judged. Each refusal is DoS 100.

| Rule | Refusal |
|---|---|
| An input that spends an output of either form has an empty script | `bad-txns-new-form-input-script` |
| A transaction with no such input holds no section | `bad-txns-sigsection-no-new-form-input` |
| A transaction with such an input holds a section | `bad-txns-new-form-input-no-sigsection` |
| A coinstake does not spend such an output. This holds until a block is signed by the staking key of such an output, which is a later stage. The stake check refuses such a kernel in a block of version 16 before the block is stored (`bad-cs-new-form-kernel`): its own test of ownership runs the output's script with an empty input script, and a script of either form is true there for anyone | `bad-txns-new-form-coinstake` |
| A script shown is no more than 10,000 bytes, with no more than 1,000 arguments of no more than 520 bytes each | `bad-txns-sigsection-script-size`, `-argument-count`, `-argument-size` |
| The addresses shown are the distinct addresses of both forms that the inputs spend, each once, in the order of the first input that spends each. Each is of its output's form and hashes (§16.1) to the 32 bytes in that output | `bad-txns-sigsection-address-missing`, `-address-mismatch`, `-address-extra` |
| The entries are in ascending order of tag and then of key, compared as bytes | `bad-txns-sigsection-entry-order` |
| An entry's algorithm is one whose keys may own at the height. In this stage that is SLH-DSA-SHA2-128s alone | `bad-txns-sigsection-entry-algorithm` |
| An entry's key has an identifier, and no two entries share one. The order above is strict, so an entry given twice is refused by it first | `bad-txns-sigsection-entry-key` |
| An entry lists at least one position, in ascending order with none twice, and each is an input that spends an output of either form | `bad-txns-sigsection-entry-empty`, `-entry-positions`, `-entry-position` |
| An input at a two-part address is listed by exactly one entry, and that entry's key has the identifier that is the address's owner part | `bad-txns-sigsection-two-part-input` |
| An input at a script address runs the script shown, with the arguments shown on the stack and the block's script flags, and the script ends with exactly one value, a true one | `bad-txns-sigsection-script-input` |
| Every position an entry lists was used by that entry's key: as the owner's entry of a two-part input, or by a check in a script | `bad-txns-sigsection-entry-unused` |
| Each entry's signature verifies | `bad-txns-sigsection-signature` |

**Checks in the script of a script address.** Such a script names a key by its
32-byte identifier, and a key's signature is in an entry, not on the stack.

- `OP_CHECKSIG` and `OP_CHECKSIGVERIFY` take one identifier and are true when
  an entry whose key has that identifier lists the input. An item that is not
  32 bytes fails the script.
- `OP_CHECKMULTISIG` and `OP_CHECKMULTISIGVERIFY` take the count of
  identifiers, the identifiers and the number required, and nothing more. They
  are true when the number of identifiers with such an entry is exactly the
  number required, so a spend by a given set of signers has one form.
- A check that finds no entry leaves a false value and the script goes on. A
  script that reaches a true end whether or not one of its checks is met is
  valid with that key's entry and without it, so a spend of it has more than
  one form, and anyone can leave out the entry it does not need. That is the
  choice of whoever writes such a script. The multisignature check and the two
  templates relay passes (§16.3) have one valid form for a given set of
  signers.

**What a key signs.** One signature of an entry covers the whole transaction.
Three SHA-256 hashes are computed once for the transaction:

1. The base part (§16.4), with every input's script written as empty, in the
   form a transaction is written in to be hashed.
2. The outputs the inputs spend, each written as an output is (its value, then
   its script with its length), in the order of the inputs, with no count
   before them.
3. The section's addresses as the section writes them: the count, then each
   address with its scripts, its arguments and their lengths.

An entry's payload is the tagged hash `Gridcoin/sighash` (§16.1 has the
construction) over the three hashes, the count of the entry's positions and
each position, as the section writes them. The network's bytes are not hashed
here: they are in the tag the key signs. The key signs the 13-byte tag of the
kind "transaction" (the bytes of `Gridcoin`, the network's four message-start
bytes, and `0x01`) followed by that payload. So a signature is bound to the
network, to every input and output, to the amount and the script of each coin
spent, to every address shown with its script and arguments, and to the inputs
its entry is for.

Each entry is verified once, however many inputs it signs for.

> **Source:** `ConnectInputs()` in `src/validation.cpp`; `CheckInputs()`, `ComputeTxDigests()`, `EntryPayload()` and `VerifyEntry()` in `src/consensus/sigsection.cpp`; `EvalScript()` and `VerifyScriptAddressScript()` in `src/script/interpreter.cpp`; `Dispatcher::Verify()` in `src/sigscheme.cpp`.

### 16.6 Sizes and Signature Operations

| Measure | How | Bound |
|---|---|---|
| A block's body | The block without its superblock and without its transactions' signature sections | `MAX_BLOCK_SIZE`, 1,000,000 bytes, as before |
| A block's superblock | As before | `GRC::Superblock::MAX_SIZE`, 4,000,000 bytes |
| A block's signature sections | The sum over its transactions of each one's section, the two marker bytes counted | `MAX_BLOCK_SIGSECTION_SIZE`, 8,000,000 bytes: DoS 100, `bad-blk-sigsection-size` |
| A transaction | Its base part, and its section | The base part no more than `MAX_BLOCK_SIZE`; the section no more than 8,000,000 bytes: DoS 100, `bad-txns-sigsection-size` |

- A transaction's section size is its whole size less its base part's. For a
  transaction with no section it is zero, and the transaction is measured as
  it always was.
- The three bounds of a block together are the largest block there can be,
  13,000,000 bytes (`MAX_BLOCK_SERIALIZED_SIZE`).
- Each entry of a signature section counts as one signature operation toward
  `MAX_BLOCK_SIGOPS`, however many inputs it signs for. A check in the script
  of a script address verifies no signature (§16.5) and is not counted.

> **Source:** `CheckTransaction()` and `CheckBlock()` in `src/validation.cpp`; `GetSigSectionSize()` in `src/primitives/transaction.cpp`; `GetLegacySigOpCount()` in `src/consensus/tx_verify.cpp`; `src/consensus/consensus.h`.

### 16.7 Not Consensus, and Not Switched at a Height

These are a node's own limits. The code that applies them has no height at
hand, so they hold from the day a release with them runs, below block version
16 as from it. None of them changes which block or transaction is valid.

- **Block data files.** A reader of block data files (`-reindex`, `-loadblock`,
  `bootstrap.dat`) takes a record whose size is no more than the largest block
  of §16.6.
- **The receive limit.** The most bytes of messages that a peer has sent and
  the node has not yet processed is `-maxreceivebuffer` in thousands of bytes:
  16,000 by default, and never under 13,100, the largest block and 100,000
  bytes more. A lower setting is raised, and the startup log says so. A peer
  over it is not disconnected for that. The node stops reading from it until
  it has processed enough of what it holds, and still drops it if its socket
  reports an error meanwhile, or at a timeout. A message that could not
  complete within the limit is refused at its header, and the peer with it.
- **Reading while sending.** The node waits to read from a peer while it has
  something to send it, so that two nodes with much queued for each other do
  not stop each other below the receive limit. It sends before it reads, and
  where a send moved bytes and left more to send it does not read from that
  peer in that pass, as Bitcoin Core does: a peer that is slow to take what it
  is sent is slowed by the transport. A peer the node sends to in every pass
  without a break is not read meanwhile, and is dropped at the receive timeout
  if that lasts 20 minutes, as it was when no peer was read while data was
  queued for it.
- **What the limit costs.** Each connection can hold the limit in memory: 2 GB
  at the default for 125 connections. A message is held in a larger form than
  it is sent in. An empty argument of a signature section is one byte sent and
  24 held, so one message of the largest size can take about 0.4 GB while it is
  read, and more for a moment.
- **Transactions held for a parent.** A transaction whose parent has not
  arrived is held if its base part is no more than 5,000 bytes, with its
  section. At most 10,000 are held, as before, and no more than 50,000,000
  bytes in all.
- **Remembered verifications.** An entry that verified is remembered in the
  signature cache, so an entry verified when its transaction entered the
  mempool is not verified again in its block. What is remembered is named by
  the network, the algorithm, the role, the revision of the signature schedule
  that judged it, the payload, the key and the signature.

> **Source:** `IsBlockRecordSize()` in `src/node/blockstorage.cpp`; `ReceiveFloodSize()` in `src/net.h` and `CNode::UpdateRecvPause()`, `CNode::SocketEventsWanted()` and `CNode::RecvActionFor()` in `src/net.cpp`; `AddOrphanTx()` and `LimitOrphanTxSize()` in `src/net_processing.cpp`; `EntryCacheKey()` in `src/consensus/sigsection.cpp`.

---

## Appendix: Key Source File Index

| File | Contents |
|---|---|
| `src/consensus/params.h` | `Consensus::Params` struct — all consensus parameters |
| `src/consensus/consensus.h` | Block size, PoW cutoff, fee constants |
| `src/chainparams.h` | `Is*Enabled()` height predicates, spacing helpers |
| `src/chainparams.cpp` | Mainnet/testnet parameter initialization |
| `src/validation.cpp` | Coinstake output limits, `GetBlockScriptFlags`, `ConnectBlock`, `nCoinbaseMaturity`, `nGrandfather` |
| `src/gridcoin/consensus/block_rewards.cpp` | `GRC::BlockRewardRules::CheckReward` |
| `src/node/blockstorage.cpp` | `LoadBlockIndex` testnet/regtest overrides of the staking and maturity globals |
| `src/validation.h` | `nGrandfather` |
| `src/primitives/block.h` | `GetTargetSpacing` |
| `src/gridcoin/staking/kernel.h` | `nStakeMinAge`, `STAKE_TIMESTAMP_MASK`, `MaskStakeTime`, kernel function declarations |
| `src/gridcoin/staking/kernel.cpp` | `CalculateStakeHashV8`, `CalculateStakeWeightV8`, stake modifier computation |
| `src/gridcoin/staking/reward.cpp` | `GetConstantBlockReward`, `GetProofOfStakeReward`, coin-year schedule |
| `src/gridcoin/staking/difficulty.cpp` | `GetNextTargetRequired`, retargeting algorithm |
| `src/gridcoin/staking/difficulty.h` | Block version 15 spacing constants, `RetargetLogLinear`, `EaseTarget` |
| `src/policy/policy.h` | `V15_SCRIPT_VERIFY_FLAGS` |
| `src/gridcoin/pool.h` | `PoolRegisterPayload`, `PoolApprovePayload`, `PoolRegistry` |
| `src/gridcoin/voting/claims.h` | `PollEligibilityClaim` |
| `src/gridcoin/accrual/research_age.h` | `GetMaxResearchSubsidy`, `ResearchAgeComputer` |
| `src/gridcoin/accrual/snapshot.h` | `SnapshotCalculator`, magnitude unit computation |
| `src/gridcoin/claim.h` | `Claim` class, version history |
| `src/gridcoin/contract/contract.h` | `Contract` class, burn fees, contract types |
| `src/gridcoin/beacon.h` | `BeaconPayload`, beacon lifecycle |
| `src/gridcoin/superblock.h` | `Superblock`, `QuorumHash` (MD5/SHA256) |
| `src/gridcoin/voting/payloads.h` | `PollPayload` |
| `src/gridcoin/voting/vote.h` | `Vote` payload |
| `src/gridcoin/sidestake.h` | `SideStakePayload` |
| `src/gridcoin/mrc.h` | `MRC` payload |
| `src/gridcoin/project.h` | `ProjectEntry` payload |
| `src/gridcoin/protocol.h` | `ProtocolEntryPayload` |
| `src/gridcoin/scraper/scraper_registry.h` | `ScraperEntryPayload` |
| `src/consensus/tx_verify.cpp` | `CalculateSequenceLocks`, `CheckSequenceLocks` (BIP68) |
| `src/miner.cpp` | Block creation, MRC/sidestake output assembly |
