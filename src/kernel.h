// Copyright (c) 2012-2025 The Peercoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#ifndef PEERCOIN_KERNEL_H
#define PEERCOIN_KERNEL_H

#include <primitives/transaction.h> // CTransaction(Ref)

class CBlockIndex;
class BlockValidationState;
class CBlockHeader;
class CBlock;
class Chainstate;


// MODIFIER_INTERVAL_RATIO:
// ratio of group interval length between the last group and the first group
static const int MODIFIER_INTERVAL_RATIO = 3;

// Protocol switch time of v0.3 kernel protocol
extern unsigned int nProtocolV03SwitchTime;
extern unsigned int nProtocolV03TestSwitchTime;

// Whether a given coinstake is subject to new v0.3 protocol
bool IsProtocolV03(unsigned int nTimeCoinStake);
// Whether a given block is subject to new v0.4 protocol
bool IsProtocolV04(unsigned int nTimeBlock);
// Whether a given transaction is subject to new v0.5 protocol
bool IsProtocolV05(unsigned int nTimeTx);
// Whether a given block is subject to new v0.6 protocol
// Test against previous block index! (always available)
bool IsProtocolV06(const CBlockIndex *pindexPrev);
// Whether a given transaction is subject to new v0.7 protocol
bool IsProtocolV07(unsigned int nTimeTx);
// Whether a given block is subject to new BIPs from bitcoin 0.16.x
bool IsBTC16BIPsEnabled(uint32_t nTimeTx);
// Whether a given timestamp is subject to new v0.9 protocol
bool IsProtocolV09(unsigned int nTimeTx);
// Whether a given timestamp is subject to new v10 protocol
bool IsProtocolV10(unsigned int nTimeTx);
// Whether a given block is subject to new v12 protocol
bool IsProtocolV12(const CBlockIndex* pindexPrev);
// Whether a given block is subject to new v14 protocol
bool IsProtocolV14(const CBlockIndex* pindexPrev);
// Whether a given block is subject to new v15 protocol
bool IsProtocolV15(const CBlockIndex* pindexPrev);

// Compute the hash modifier for proof-of-stake
bool ComputeNextStakeModifier(const CBlockIndex* pindexCurrent, uint64_t& nStakeModifier, bool& fGeneratedStakeModifier, Chainstate& chainstate);

// Compute the difficulty implied by a compact target (nBits), using the same
// formula as the block difficulty calculation.
double GetDifficultyFromCompact(unsigned int nCompact);

//! Resolve the stake modifier that a kernel timestamp hashes with.
//!
//! The modifier is chosen by walking back from the tip of the chain to the last
//! block that generated a modifier at least (nStakeMinAge minus a selection
//! interval) older than the kernel timestamp. That walk covers thousands of
//! block index entries, and it has to be done under cs_main.
//!
//! A kernel search therefore resolves the modifier for every timestamp that it
//! is going to try up front, under a single acquisition of cs_main, so that the
//! hashes themselves can run in parallel without holding any lock. Resolving a
//! modifier for every single hash instead makes every search thread wait for
//! the same lock for almost all of its time, which leaves the CPU idle no
//! matter how many threads are searching.
//!
//! @param[in]  nTimeTx        The kernel timestamp.
//! @param[in]  pindexPrev     The tip of the chain to walk back from.
//! @param[out] nStakeModifier The modifier that was resolved.
//! @returns false if the modifier could not be resolved, in which case the
//!          caller must fall back on resolving it for every hash.
bool ResolveKernelStakeModifier(int64_t nTimeTx, CBlockIndex* pindexPrev, uint64_t& nStakeModifier);

// Check whether stake kernel meets hash target
// Sets hashProofOfStake on success return
// If pdifficulty_achieved is non-null, it is set to the difficulty that the
// computed kernel hash would have satisfied. Comparing it against
// GetDifficultyFromCompact(nBits) tells whether the kernel hash target was met.
// If precomputed_modifier is non-null, it is the stake modifier that the kernel
// timestamp hashes with, already resolved by the caller, so that the block
// index does not have to be walked - and cs_main held - for this hash.
bool CheckStakeKernelHash(unsigned int nBits, CBlockIndex* pindexPrev, const CBlockHeader& blockFrom, unsigned int nTxPrevOffset, const CTransactionRef& txPrev, const COutPoint& prevout, unsigned int nTimeTx, uint256& hashProofOfStake, bool fPrintProofOfStake, Chainstate& chainstate, double* pdifficulty_achieved = nullptr, const uint64_t* precomputed_modifier = nullptr);

// Check kernel hash target and coinstake signature
// Sets hashProofOfStake on success return
bool CheckProofOfStake(BlockValidationState &state, CBlockIndex* pindexPrev, const CTransactionRef &tx, unsigned int nBits, uint256& hashProofOfStake, unsigned int nTimeTx, Chainstate& chainstate);

// Check whether the coinstake timestamp meets protocol
bool CheckCoinStakeTimestamp(int64_t nTimeBlock, int64_t nTimeTx);

// Get stake modifier checksum
unsigned int GetStakeModifierChecksum(const CBlockIndex* pindex);

// Check stake modifier hard checkpoints
bool CheckStakeModifierCheckpoints(int nHeight, unsigned int nStakeModifierChecksum);

// peercoin: block version supermajority calculation
bool IsSuperMajority(int minVersion, const CBlockIndex* pstart, unsigned int nRequired, unsigned int nToCheck);
unsigned int HowSuperMajority(int minVersion, const CBlockIndex* pstart, unsigned int nRequired, unsigned int nToCheck);

// peercoin: entropy bit for stake modifier if chosen by modifier
unsigned int GetStakeEntropyBit(const CBlock& block);

#endif // PEERCOIN_KERNEL_H
