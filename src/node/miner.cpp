// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2022 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/miner.h>

#include <chain.h>
#include <chainparams.h>
#include <coins.h>
#include <consensus/amount.h>
#include <consensus/consensus.h>
#include <consensus/merkle.h>
#include <consensus/tx_verify.h>
#include <consensus/validation.h>
#include <policy/policy.h>
#include <pow.h>
#include <primitives/transaction.h>
#include <timedata.h>
#include <util/moneystr.h>
#include <util/system.h>
#include <util/threadnames.h>
#include <util/translation.h>
#include <validation.h>
#include <kernel.h>
#include <net.h>
#include <interfaces/chain.h>
#include <node/context.h>
#include <node/interface_ui.h>
#include <util/exception.h>
#include <util/string.h>
#include <util/thread.h>
#include <wallet/coincontrol.h>
#include <wallet/spend.h>
#include <wallet/wallet.h>

#include <atomic>
#include <thread>
#include <algorithm>
#include <utility>

#include <boost/thread.hpp>

using wallet::CWallet;
using wallet::COutput;
using wallet::CCoinControl;
using wallet::ReserveDestination;

int64_t nLastCoinStakeSearchInterval = 0;

using MinterThreads = std::map<std::string, std::pair<std::shared_ptr<CWallet>, std::thread>>;
// Guards m_minter_threads. Leaf lock: while holding it, do not join a thread
// and do not call into wallet or validation code.
static GlobalMutex g_minter_threads_mutex;
static MinterThreads m_minter_threads GUARDED_BY(g_minter_threads_mutex);

static std::atomic<bool> g_mining_active{false};
static std::thread g_mining_thread;

//! Number of blocks successfully mined by the CPU proof-of-work miner.
static std::atomic<uint64_t> g_cpu_blocks_mined{0};
//! Number of proof-of-stake blocks successfully minted.
static std::atomic<uint64_t> g_pos_blocks_minted{0};
//! Interval in seconds at which the mining and minting status is logged.
static constexpr int MINING_STATUS_LOG_INTERVAL_SECONDS{60};
//! Guards the mining status logger thread and its reference count.
static GlobalMutex g_status_logger_mutex;
//! Number of subsystems (CPU mining, stake minting) that need status logging.
static int g_status_logger_refs GUARDED_BY(g_status_logger_mutex){0};
static bool g_status_logger_running GUARDED_BY(g_status_logger_mutex){false};
static std::thread g_status_logger_thread GUARDED_BY(g_status_logger_mutex);

//! Bounds for the proof-of-stake search timeout.
//!
//! The timeout is passed to CreateCoinStake() as nSearchInterval, which is
//! measured in whole seconds and caps the number of kernel hashes tried per
//! coin. A timeout below 1s therefore yields nSearchInterval == 0, so the
//! coin scan (including a block header read per UTXO) is done for nothing.
//! The upper bound keeps a wallet with many UTXOs from stalling the minter.
static constexpr unsigned MIN_POS_TIMEOUT_MS{1000};
static constexpr unsigned MAX_POS_TIMEOUT_MS{2000};

//! Last proof-of-stake search time, per wallet.
//!
//! This used to be a single function-local static shared by every minter, so
//! whichever minter ran first advanced the cursor for all of them and left the
//! others with permanent gaps in kernel coverage. Keyed by wallet name instead.
//! Leaf lock: never acquire another lock while holding it.
static GlobalMutex g_last_coin_stake_search_time_mutex;
static std::map<std::string, int64_t> g_last_coin_stake_search_time GUARDED_BY(g_last_coin_stake_search_time_mutex);

//! Forget the proof-of-stake search cursor of a wallet that is no longer
//! minting, so the map does not grow without bound.
static void EraseCoinStakeSearchTime(const std::string& wallet_name)
{
    LOCK(g_last_coin_stake_search_time_mutex);
    g_last_coin_stake_search_time.erase(wallet_name);
}

namespace node {

//! Forward declarations of the mining status logger helpers. They are defined
//! further down in this file, but are needed by StartMintStake() above them.
static void StartMiningStatusLogger();
static void StopMiningStatusLogger();

// peercoin: sign block
bool SignBlock(CBlock& block, const CWallet& keystore)
{
    std::vector<std::vector<unsigned char>> vSolutions;
    const CTxOut& txout = block.IsProofOfStake()? block.vtx[1]->vout[1] : block.vtx[0]->vout[0];
    TxoutType type = Solver(txout.scriptPubKey, vSolutions);

    if (type == TxoutType::PUBKEY) {
        CPubKey pubKey(vSolutions[0]);
        PKHash pkhash(pubKey);
        SigningResult res = keystore.SignBlockHash(block.GetHash(), pkhash, block.vchBlockSig);
        return res == SigningResult::OK;
    } else if (type == TxoutType::WITNESS_V0_KEYHASH) {
        PKHash pkhash{uint160(vSolutions[0])};
        SigningResult res = keystore.SignBlockHash(block.GetHash(), pkhash, block.vchBlockSig);
        return res == SigningResult::OK;
    } else if (type == TxoutType::WITNESS_V1_TAPROOT) {
        XOnlyPubKey output_key(vSolutions[0]);
        if (!output_key.IsFullyValid())
            return false;

        auto provider = keystore.GetSolvingProvider(txout.scriptPubKey);
        if (!provider)
            return false;

        // The scriptPubKey contains the output key (tweaked). Retrieve the
        // TaprootSpendData to get the internal key and merkle root so we can
        // sign with the internal private key and apply the correct tweak.
        TaprootSpendData spenddata;
        if (!provider->GetTaprootSpendData(output_key, spenddata))
            return false;

        if (!spenddata.internal_key.IsFullyValid())
            return false;

        CKey key;
        if (!provider->GetKeyByXOnly(spenddata.internal_key, key))
            return false;

        std::vector<unsigned char> sig;
        sig.resize(64);
        if (!key.SignSchnorr(block.GetHash(), sig, &spenddata.merkle_root, {}))
            return false;

        block.vchBlockSig = sig;
        return true;
    }

    return false;
}

int64_t UpdateTime(CBlockHeader* pblock, const Consensus::Params& consensusParams, const CBlockIndex* pindexPrev)
{
    int64_t nOldTime = pblock->nTime;
    int64_t nNewTime{std::max<int64_t>(pindexPrev->GetMedianTimePast() + 1, TicksSinceEpoch<std::chrono::seconds>(GetAdjustedTime()))};

    if (nOldTime < nNewTime) {
        pblock->nTime = nNewTime;
    }

    // Updating time can change work required on testnet:
    if (consensusParams.fPowAllowMinDifficultyBlocks) {
        pblock->nBits = GetNextTargetRequired(pindexPrev, false, consensusParams);
    }

    return nNewTime - nOldTime;
}

void RegenerateCommitments(CBlock& block, ChainstateManager& chainman)
{
    CMutableTransaction tx{*block.vtx.at(0)};
    tx.vout.erase(tx.vout.begin() + GetWitnessCommitmentIndex(block));
    block.vtx.at(0) = MakeTransactionRef(tx);

    const CBlockIndex* prev_block = WITH_LOCK(::cs_main, return chainman.m_blockman.LookupBlockIndex(block.hashPrevBlock));
    chainman.GenerateCoinbaseCommitment(block, prev_block);

    block.hashMerkleRoot = BlockMerkleRoot(block);
}

static BlockAssembler::Options ClampOptions(BlockAssembler::Options options)
{
    // Limit weight to between 4K and DEFAULT_BLOCK_MAX_WEIGHT for sanity:
    options.nBlockMaxWeight = std::clamp<size_t>(options.nBlockMaxWeight, 4000, DEFAULT_BLOCK_MAX_WEIGHT);
    return options;
}

BlockAssembler::BlockAssembler(Chainstate& chainstate, const CTxMemPool* mempool, const Options& options)
    : chainparams{chainstate.m_chainman.GetParams()},
      m_mempool{mempool},
      m_chainstate{chainstate},
      m_options{ClampOptions(options)}
{
}

void ApplyArgsManOptions(const ArgsManager& args, BlockAssembler::Options& options)
{
    // Block resource limits
    // If -blockmaxweight is not given, limit to DEFAULT_BLOCK_MAX_WEIGHT
    options.nBlockMaxWeight = gArgs.GetIntArg("-blockmaxweight", DEFAULT_BLOCK_MAX_WEIGHT);
}
static BlockAssembler::Options ConfiguredOptions()
{
    BlockAssembler::Options options;
    ApplyArgsManOptions(gArgs, options);
    return options;
}

BlockAssembler::BlockAssembler(Chainstate& chainstate, const CTxMemPool* mempool)
    : BlockAssembler(chainstate, mempool, ConfiguredOptions()) {}

void BlockAssembler::resetBlock()
{
    inBlock.clear();

    // Reserve space for coinbase tx
    nBlockWeight = 4000;
    nBlockSigOpsCost = 400;

    // These counters do not include coinbase tx
    nBlockTx = 0;
    nFees = 0;
}

// peercoin: if pwallet != NULL it will attempt to create coinstake
std::unique_ptr<CBlockTemplate> BlockAssembler::CreateNewBlock(const CScript& scriptPubKeyIn, CWallet* pwallet, bool* pfPoSCancel, NodeContext* m_node, CTxDestination destination)
{
    const auto time_start{SteadyClock::now()};

    resetBlock();

    pblocktemplate.reset(new CBlockTemplate());

    if (!pblocktemplate.get()) {
        return nullptr;
    }
    CBlock* const pblock = &pblocktemplate->block; // pointer for convenience
    pblock->nTime = TicksSinceEpoch<std::chrono::seconds>(GetAdjustedTime());

    LOCK(::cs_main);

    CBlockIndex* pindexPrev = m_chainstate.m_chain.Tip();
    assert(pindexPrev != nullptr);
    nHeight = pindexPrev->nHeight + 1;

    // Create coinbase transaction.
    CMutableTransaction coinbaseTx;
    coinbaseTx.vin.resize(1);
    coinbaseTx.vin[0].prevout.SetNull();
    coinbaseTx.vout.resize(1);
    coinbaseTx.vout[0].scriptPubKey = scriptPubKeyIn;

    if (pwallet == nullptr) {
        pblock->nBits = GetNextTargetRequired(pindexPrev, false, chainparams.GetConsensus());
        coinbaseTx.vout[0].nValue = GetProofOfWorkReward(pblock->nBits, pblock->nTime);
    }

    // Add dummy coinbase tx as first transaction
    pblock->vtx.emplace_back();
    pblocktemplate->vTxFees.push_back(-1); // updated at end
    pblocktemplate->vTxSigOpsCost.push_back(-1); // updated at end

    // peercoin: if coinstake available add coinstake tx
    if (pwallet)  // attemp to find a coinstake
    {
        *pfPoSCancel = true;
        pblock->nBits = GetNextTargetRequired(pindexPrev, true, chainparams.GetConsensus());
        CMutableTransaction txCoinStake;
        int64_t nSearchTime = txCoinStake.nTime; // search to current time

        // Per-wallet search cursor, initialized to the block time on first use
        // so that a freshly started minter does not search the whole past.
        const std::string wallet_name = pwallet->GetName();
        int64_t nLastCoinStakeSearchTime{pblock->nTime};
        {
            LOCK(g_last_coin_stake_search_time_mutex);
            auto [it, inserted] = g_last_coin_stake_search_time.try_emplace(wallet_name, pblock->nTime);
            nLastCoinStakeSearchTime = it->second;
        }

        if (nSearchTime > nLastCoinStakeSearchTime)
        {
            if (pwallet->CreateCoinStake(*m_node->chainman, pwallet, pblock->nBits, nSearchTime-nLastCoinStakeSearchTime, txCoinStake, destination))
            {
                if (txCoinStake.nTime >= std::max(pindexPrev->GetMedianTimePast()+1, pindexPrev->GetBlockTime() - (IsProtocolV09(pindexPrev->GetBlockTime()) ? MAX_FUTURE_BLOCK_TIME : MAX_FUTURE_BLOCK_TIME_PREV9)))
                {   // make sure coinstake would meet timestamp protocol
                    // as it would be the same as the block timestamp
                    coinbaseTx.vout[0].SetEmpty();
                    coinbaseTx.nTime = txCoinStake.nTime;
                    pblock->vtx.push_back(MakeTransactionRef(CTransaction(txCoinStake)));
                    *pfPoSCancel = false;
                }
            }
            nLastCoinStakeSearchInterval = nSearchTime - nLastCoinStakeSearchTime;
            {
                LOCK(g_last_coin_stake_search_time_mutex);
                g_last_coin_stake_search_time[wallet_name] = nSearchTime;
            }
        }
        if (*pfPoSCancel)
            return nullptr; // peercoin: there is no point to continue if we failed to create coinstake
        pblock->nFlags = CBlockIndex::BLOCK_PROOF_OF_STAKE;
    }

    // -regtest only: allow overriding block.nVersion with
    // -blockversion=N to test forking scenarios
    if (chainparams.MineBlocksOnDemand()) {
        pblock->nVersion = gArgs.GetIntArg("-blockversion", pblock->nVersion);
    }

    pblock->nTime = TicksSinceEpoch<std::chrono::seconds>(GetAdjustedTime());
    m_lock_time_cutoff = pindexPrev->GetMedianTimePast();

    int nPackagesSelected = 0;
    int nDescendantsUpdated = 0;
    if (m_mempool) {
        LOCK(m_mempool->cs);
        addPackageTxs(*m_mempool, nPackagesSelected, nDescendantsUpdated, pblock->nTime);
    }

    const auto time_1{SteadyClock::now()};

    m_last_block_num_txs = nBlockTx;
    m_last_block_weight = nBlockWeight;

    coinbaseTx.vin[0].scriptSig = CScript() << nHeight << OP_0;
    pblock->vtx[0] = MakeTransactionRef(std::move(coinbaseTx));
    pblocktemplate->vchCoinbaseCommitment = m_chainstate.m_chainman.GenerateCoinbaseCommitment(*pblock, pindexPrev);
    pblocktemplate->vTxFees[0] = -nFees;

    LogPrintf("CreateNewBlock(): block weight: %u txs: %u fees: %ld sigops %d\n", GetBlockWeight(*pblock), nBlockTx, nFees, nBlockSigOpsCost);

    // Fill in header
    pblock->hashPrevBlock  = pindexPrev->GetBlockHash();
    if (pblock->IsProofOfStake())
        pblock->nTime      = pblock->vtx[1]->nTime; //same as coinstake timestamp
    pblock->nTime          = std::max(pindexPrev->GetMedianTimePast()+1, pblock->GetMaxTransactionTime());
    pblock->nTime          = std::max(pblock->GetBlockTime(), pindexPrev->GetBlockTime() - (IsProtocolV09(pindexPrev->GetBlockTime()) ? MAX_FUTURE_BLOCK_TIME : MAX_FUTURE_BLOCK_TIME_PREV9));
    if (pblock->IsProofOfWork())
        UpdateTime(pblock, chainparams.GetConsensus(), pindexPrev);
    pblock->nNonce         = 0;
    pblocktemplate->vTxSigOpsCost[0] = WITNESS_SCALE_FACTOR * GetLegacySigOpCount(*pblock->vtx[0]);

    BlockValidationState state;
    if (m_options.test_block_validity && !TestBlockValidity(state, chainparams, m_chainstate, *pblock, pindexPrev, GetAdjustedTime, false, false)) {
        throw std::runtime_error(strprintf("%s: TestBlockValidity failed: %s", __func__, state.ToString()));
    }
    const auto time_2{SteadyClock::now()};

    LogPrint(BCLog::BENCH, "CreateNewBlock() packages: %.2fms (%d packages, %d updated descendants), validity: %.2fms (total %.2fms)\n",
             Ticks<MillisecondsDouble>(time_1 - time_start), nPackagesSelected, nDescendantsUpdated,
             Ticks<MillisecondsDouble>(time_2 - time_1),
             Ticks<MillisecondsDouble>(time_2 - time_start));

    return std::move(pblocktemplate);
}

void BlockAssembler::onlyUnconfirmed(CTxMemPool::setEntries& testSet)
{
    for (CTxMemPool::setEntries::iterator iit = testSet.begin(); iit != testSet.end(); ) {
        // Only test txs not already in the block
        if (inBlock.count(*iit)) {
            testSet.erase(iit++);
        } else {
            iit++;
        }
    }
}

bool BlockAssembler::TestPackage(uint64_t packageSize, int64_t packageSigOpsCost) const
{
    // TODO: switch to weight-based accounting for packages instead of vsize-based accounting.
    if (nBlockWeight + WITNESS_SCALE_FACTOR * packageSize >= m_options.nBlockMaxWeight) {
        return false;
    }
    if (nBlockSigOpsCost + packageSigOpsCost >= MAX_BLOCK_SIGOPS_COST) {
        return false;
    }
    return true;
}

// Perform transaction-level checks before adding to block:
// - transaction finality (locktime)
// - premature witness (in case segwit transactions are added to mempool before
//   segwit activation)
bool BlockAssembler::TestPackageTransactions(const CTxMemPool::setEntries& package, uint32_t nTime) const
{
    for (CTxMemPool::txiter it : package) {
        if (!IsFinalTx(it->GetTx(), nHeight, m_lock_time_cutoff)) {
            return false;
        }
        // peercoin: timestamp limit
        if (it->GetTx().nTime > TicksSinceEpoch<std::chrono::seconds>(GetAdjustedTime()) || (nTime && it->GetTx().nTime > nTime))
            return false;
    }
    return true;
}

void BlockAssembler::AddToBlock(CTxMemPool::txiter iter)
{
    pblocktemplate->block.vtx.emplace_back(iter->GetSharedTx());
    pblocktemplate->vTxFees.push_back(iter->GetFee());
    pblocktemplate->vTxSigOpsCost.push_back(iter->GetSigOpCost());
    nBlockWeight += iter->GetTxWeight();
    ++nBlockTx;
    nBlockSigOpsCost += iter->GetSigOpCost();
    nFees += iter->GetFee();
    inBlock.insert(iter);

    bool fPrintPriority = gArgs.GetBoolArg("-printpriority", DEFAULT_PRINTPRIORITY);
    if (fPrintPriority) {
        LogPrintf("fee %d satoshi txid %s\n",
                  iter->GetModifiedFee(),
                  iter->GetTx().GetHash().ToString());
    }
}

/** Add descendants of given transactions to mapModifiedTx with ancestor
 * state updated assuming given transactions are inBlock. Returns number
 * of updated descendants. */
static int UpdatePackagesForAdded(const CTxMemPool& mempool,
                                  const CTxMemPool::setEntries& alreadyAdded,
                                  indexed_modified_transaction_set& mapModifiedTx) EXCLUSIVE_LOCKS_REQUIRED(mempool.cs)
{
    AssertLockHeld(mempool.cs);

    int nDescendantsUpdated = 0;
    for (CTxMemPool::txiter it : alreadyAdded) {
        CTxMemPool::setEntries descendants;
        mempool.CalculateDescendants(it, descendants);
        // Insert all descendants (not yet in block) into the modified set
        for (CTxMemPool::txiter desc : descendants) {
            if (alreadyAdded.count(desc)) {
                continue;
            }
            ++nDescendantsUpdated;
            modtxiter mit = mapModifiedTx.find(desc);
            if (mit == mapModifiedTx.end()) {
                CTxMemPoolModifiedEntry modEntry(desc);
                mit = mapModifiedTx.insert(modEntry).first;
            }
            mapModifiedTx.modify(mit, update_for_parent_inclusion(it));
        }
    }
    return nDescendantsUpdated;
}

void BlockAssembler::SortForBlock(const CTxMemPool::setEntries& package, std::vector<CTxMemPool::txiter>& sortedEntries)
{
    // Sort package by ancestor count
    // If a transaction A depends on transaction B, then A's ancestor count
    // must be greater than B's.  So this is sufficient to validly order the
    // transactions for block inclusion.
    sortedEntries.clear();
    sortedEntries.insert(sortedEntries.begin(), package.begin(), package.end());
    std::sort(sortedEntries.begin(), sortedEntries.end(), CompareTxIterByAncestorCount());
}

// This transaction selection algorithm orders the mempool based
// on feerate of a transaction including all unconfirmed ancestors.
// Since we don't remove transactions from the mempool as we select them
// for block inclusion, we need an alternate method of updating the feerate
// of a transaction with its not-yet-selected ancestors as we go.
// This is accomplished by walking the in-mempool descendants of selected
// transactions and storing a temporary modified state in mapModifiedTxs.
// Each time through the loop, we compare the best transaction in
// mapModifiedTxs with the next transaction in the mempool to decide what
// transaction package to work on next.
void BlockAssembler::addPackageTxs(const CTxMemPool& mempool, int& nPackagesSelected, int& nDescendantsUpdated, uint32_t nTime)
{
    AssertLockHeld(mempool.cs);

    // mapModifiedTx will store sorted packages after they are modified
    // because some of their txs are already in the block
    indexed_modified_transaction_set mapModifiedTx;
    // Keep track of entries that failed inclusion, to avoid duplicate work
    CTxMemPool::setEntries failedTx;

    CTxMemPool::indexed_transaction_set::index<ancestor_score>::type::iterator mi = mempool.mapTx.get<ancestor_score>().begin();
    CTxMemPool::txiter iter;

    // Limit the number of attempts to add transactions to the block when it is
    // close to full; this is just a simple heuristic to finish quickly if the
    // mempool has a lot of entries.
    const int64_t MAX_CONSECUTIVE_FAILURES = 1000;
    int64_t nConsecutiveFailed = 0;

    while (mi != mempool.mapTx.get<ancestor_score>().end() || !mapModifiedTx.empty()) {
        // First try to find a new transaction in mapTx to evaluate.
        //
        // Skip entries in mapTx that are already in a block or are present
        // in mapModifiedTx (which implies that the mapTx ancestor state is
        // stale due to ancestor inclusion in the block)
        // Also skip transactions that we've already failed to add. This can happen if
        // we consider a transaction in mapModifiedTx and it fails: we can then
        // potentially consider it again while walking mapTx.  It's currently
        // guaranteed to fail again, but as a belt-and-suspenders check we put it in
        // failedTx and avoid re-evaluation, since the re-evaluation would be using
        // cached size/sigops/fee values that are not actually correct.
        /** Return true if given transaction from mapTx has already been evaluated,
         * or if the transaction's cached data in mapTx is incorrect. */
        if (mi != mempool.mapTx.get<ancestor_score>().end()) {
            auto it = mempool.mapTx.project<0>(mi);
            assert(it != mempool.mapTx.end());
            if (mapModifiedTx.count(it) || inBlock.count(it) || failedTx.count(it)) {
                ++mi;
                continue;
            }
        }

        // Now that mi is not stale, determine which transaction to evaluate:
        // the next entry from mapTx, or the best from mapModifiedTx?
        bool fUsingModified = false;

        modtxscoreiter modit = mapModifiedTx.get<ancestor_score>().begin();
        if (mi == mempool.mapTx.get<ancestor_score>().end()) {
            // We're out of entries in mapTx; use the entry from mapModifiedTx
            iter = modit->iter;
            fUsingModified = true;
        } else {
            // Try to compare the mapTx entry to the mapModifiedTx entry
            iter = mempool.mapTx.project<0>(mi);
            if (modit != mapModifiedTx.get<ancestor_score>().end() &&
                    CompareTxMemPoolEntryByAncestorFee()(*modit, CTxMemPoolModifiedEntry(iter))) {
                // The best entry in mapModifiedTx has higher score
                // than the one from mapTx.
                // Switch which transaction (package) to consider
                iter = modit->iter;
                fUsingModified = true;
            } else {
                // Either no entry in mapModifiedTx, or it's worse than mapTx.
                // Increment mi for the next loop iteration.
                ++mi;
            }
        }

        // We skip mapTx entries that are inBlock, and mapModifiedTx shouldn't
        // contain anything that is inBlock.
        assert(!inBlock.count(iter));

        uint64_t packageSize = iter->GetSizeWithAncestors();
        int64_t packageSigOpsCost = iter->GetSigOpCostWithAncestors();
        if (fUsingModified) {
            packageSize = modit->nSizeWithAncestors;
            packageSigOpsCost = modit->nSigOpCostWithAncestors;
        }

        if (!TestPackage(packageSize, packageSigOpsCost)) {
            if (fUsingModified) {
                // Since we always look at the best entry in mapModifiedTx,
                // we must erase failed entries so that we can consider the
                // next best entry on the next loop iteration
                mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
            }

            ++nConsecutiveFailed;

            if (nConsecutiveFailed > MAX_CONSECUTIVE_FAILURES && nBlockWeight >
                    m_options.nBlockMaxWeight - 4000) {
                // Give up if we're close to full and haven't succeeded in a while
                break;
            }
            continue;
        }

        auto ancestors{mempool.AssumeCalculateMemPoolAncestors(__func__, *iter, CTxMemPool::Limits::NoLimits(), /*fSearchForParents=*/false)};

        onlyUnconfirmed(ancestors);
        ancestors.insert(iter);

        // Test if all tx's are Final
        if (!TestPackageTransactions(ancestors,nTime)) {
            if (fUsingModified) {
                mapModifiedTx.get<ancestor_score>().erase(modit);
                failedTx.insert(iter);
            }
            continue;
        }

        // This transaction will make it in; reset the failed counter.
        nConsecutiveFailed = 0;

        // Package can be added. Sort the entries in a valid order.
        std::vector<CTxMemPool::txiter> sortedEntries;
        SortForBlock(ancestors, sortedEntries);

        for (size_t i = 0; i < sortedEntries.size(); ++i) {
            AddToBlock(sortedEntries[i]);
            // Erase from the modified set, if present
            mapModifiedTx.erase(sortedEntries[i]);
        }

        ++nPackagesSelected;

        // Update transactions that depend on each of these
        nDescendantsUpdated += UpdatePackagesForAdded(mempool, ancestors, mapModifiedTx);
    }
}

void IncrementExtraNonce(CBlock* pblock, const CBlockIndex* pindexPrev, unsigned int& nExtraNonce)
{
    // Update nExtraNonce
    static uint256 hashPrevBlock;
    if (hashPrevBlock != pblock->hashPrevBlock) {
        nExtraNonce = 0;
        hashPrevBlock = pblock->hashPrevBlock;
    }
    ++nExtraNonce;
    unsigned int nHeight = pindexPrev->nHeight + 1; // Height first in coinbase required for block.version=2
    CMutableTransaction txCoinbase(*pblock->vtx[0]);
    txCoinbase.vin[0].scriptSig = (CScript() << nHeight << CScriptNum(nExtraNonce));
    assert(txCoinbase.vin[0].scriptSig.size() <= 100);

    pblock->vtx[0] = MakeTransactionRef(std::move(txCoinbase));
    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
}


static bool ProcessBlockFound(const CBlock* pblock, const CChainParams& chainparams, NodeContext& m_node)
{
    LogPrintf("%s\n", pblock->ToString());
    LogPrintf("generated %s\n", FormatMoney(pblock->vtx[0]->vout[0].nValue));

    // Found a solution
    {
        LOCK(cs_main);
        if (pblock->hashPrevBlock != m_node.chainman->ActiveChain().Tip()->GetBlockHash())
            return error("PeercoinMiner: generated block is stale");
    }

    // Process this block the same as if we had received it from another node
    std::shared_ptr<const CBlock> shared_pblock = std::make_shared<const CBlock>(*pblock);
    if (!m_node.chainman->ProcessNewBlock(shared_pblock, true, true, NULL))
        return error("ProcessNewBlock, block not accepted");

    return true;
}

void PoSMiner(NodeContext& m_node, CWallet* pwallet)
{
    CConnman* connman = m_node.connman.get();

    LogPrintf("CPUMiner started for proof-of-stake (wallet: %s)\n", pwallet->GetName());
    util::ThreadRename(("peercoin-stake-minter-" + pwallet->GetName()).c_str());

    unsigned int nExtraNonce = 0;

    CTxDestination dest;
    // Compute timeout for pos as sqrt(numUTXO)
    unsigned int pos_timio;
    {
        LOCK2(pwallet->cs_wallet, cs_main);
        const std::string label = "mintkey";
        pwallet->ForEachAddrBookEntry([&](const CTxDestination& _dest, const std::string& _label, bool _is_change, const std::optional<wallet::AddressPurpose>& _purpose) {
            if (_is_change) return;
            if (_label == label)
                dest = _dest;
        });

        if (std::get_if<CNoDestination>(&dest)) {
            // create mintkey address
            auto op_dest = pwallet->GetNewDestination(OutputType::LEGACY, label);
            if (!op_dest)
                throw std::runtime_error("Error: Keypool ran out, please call keypoolrefill first.");
            dest = *op_dest;
        }

        wallet::CoinsResult availableCoins;
        CCoinControl coincontrol;
        availableCoins = AvailableCoins(*pwallet, &coincontrol);
        pos_timio = std::clamp<unsigned>(500 + 30 * sqrt(availableCoins.Size()),
                                         MIN_POS_TIMEOUT_MS, MAX_POS_TIMEOUT_MS);
        LogPrintf("Set proof-of-stake timeout: %ums for %u UTXOs (wallet: %s)\n", pos_timio, availableCoins.Size(), pwallet->GetName());
    }

    try {
        while (!pwallet->m_should_stop_minting) {
            while (pwallet->IsLocked()) {
                if (pwallet->m_should_stop_minting) return;
                if (!connman->interruptNet.sleep_for(std::chrono::seconds(3)))
                    return;
            }

            if (Params().MiningRequiresPeers()) {
                // Busy-wait for the network to come online so we don't waste time mining
                // on an obsolete chain. In regtest mode we expect to fly solo.
                while(connman == nullptr || connman->GetNodeCount(ConnectionDirection::Both) == 0 || m_node.chainman->ActiveChainstate().IsInitialBlockDownload()) {
                    if (pwallet->m_should_stop_minting) return;
                    while(connman == nullptr) {UninterruptibleSleep(1s);}
                    if (!connman->interruptNet.sleep_for(std::chrono::seconds(10)))
                        return;
                    }
            }
            CBlockIndex* pindexPrev;
            // Wait until the chain is nearly synced. Take cs_main only to read
            // the tip: holding it across the sleep stalls validation, so the
            // tip could never advance and the wait would never end.
            while (true) {
                double progress;
                {
                    LOCK(cs_main);
                    pindexPrev = m_node.chainman->ActiveChain().Tip();
                    progress = GuessVerificationProgress(Params().TxData(), pindexPrev);
                }
                if (progress >= 0.996) break;
                if (pwallet->m_should_stop_minting) return;
                LogPrintf("Minter thread sleeps while sync at %f\n", progress);
                if (!connman->interruptNet.sleep_for(std::chrono::seconds(10)))
                    return;
            }

            //
            // Create new block
            //
            bool fPoSCancel = false;
            CBlock *pblock;
            std::unique_ptr<CBlockTemplate> pblocktemplate;

            {
                LOCK2(pwallet->cs_wallet, cs_main);
                try {
                    pblocktemplate = BlockAssembler(m_node.chainman->ActiveChainstate(), m_node.mempool.get()).CreateNewBlock(GetScriptForDestination(dest), pwallet, &fPoSCancel, &m_node, dest);
                }
                catch (const std::runtime_error &e)
                {
                    LogPrintf("PeercoinMiner runtime error: %s\n", e.what());
                    continue;
                }
            }

            if (!pblocktemplate.get())
            {
                if (fPoSCancel == true)
                {
                    if (!connman->interruptNet.sleep_for(std::chrono::milliseconds(pos_timio)))
                        return;
                    continue;
                }
                LogPrintf("Error in PeercoinMiner: Keypool ran out, please call keypoolrefill before restarting the mining thread\n");
                if (!connman->interruptNet.sleep_for(std::chrono::seconds(10)))
                   return;

                return;
            }
            pblock = &pblocktemplate->block;
            IncrementExtraNonce(pblock, pindexPrev, nExtraNonce);

            // peercoin: if proof-of-stake block found then process block
            if (pblock->IsProofOfStake())
            {
                {
                    LOCK2(pwallet->cs_wallet, cs_main);
                    if (!SignBlock(*pblock, *pwallet))
                    {
                        LogPrintf("PoSMiner(): failed to sign PoS block\n");
                        continue;
                    }
                }
                LogPrintf("CPUMiner : proof-of-stake block found %s\n", pblock->GetHash().ToString());
                try {
                    ProcessBlockFound(pblock, Params(), m_node);
                    ++g_pos_blocks_minted;
                }
                catch (const std::runtime_error &e)
                {
                    LogPrintf("PeercoinMiner runtime error: %s\n", e.what());
                    continue;
                }
                // Rest for ~3 minutes after successful block to preserve close quick
                if (!connman->interruptNet.sleep_for(std::chrono::seconds(60 + GetRand(4))))
                    return;
            }
            if (!connman->interruptNet.sleep_for(std::chrono::milliseconds(pos_timio)))
                return;

            continue;
        }
    }
    catch (::boost::thread_interrupted)
    {
        LogPrintf("PeercoinMiner terminated\n");
        return;
    }
    catch (const std::runtime_error &e)
    {
        LogPrintf("PeercoinMiner runtime error: %s\n", e.what());
        return;
    }
}

// peercoin: stake minter thread
void static ThreadStakeMinter(NodeContext& m_node, CWallet* pwallet)
{
    LogPrintf("ThreadStakeMinter started for wallet: %s\n", pwallet->GetName());
    while(true) {
        try
        {
            PoSMiner(m_node, pwallet);
            break;
        }
        catch (std::exception& e) {
            PrintExceptionContinue(&e, "ThreadStakeMinter()");
        } catch (...) {
            PrintExceptionContinue(NULL, "ThreadStakeMinter()");
        }
        // PoSMiner threw. Back off for 10 seconds before retrying so a
        // persistent failure cannot spin, and stop retrying once this minter
        // has been asked to stop or Interrupt() has been called:
        // StopMintStake() and StopAllMintStakes() join this thread and would
        // otherwise never return. Sleep in 1s slices so a per-wallet stop
        // does not have to wait out the whole back-off.
        bool stop{false};
        for (int i = 0; i < 10 && !stop; ++i) {
            CConnman* connman = m_node.connman.get();
            stop = pwallet->m_should_stop_minting || !connman ||
                   !connman->interruptNet.sleep_for(std::chrono::seconds(1));
        }
        if (stop) break;
    }
    LogPrintf("ThreadStakeMinter exiting\n");
}

void StartMintStake(NodeContext& m_node, std::shared_ptr<CWallet> wallet)
{
    const std::string name = wallet->GetName();
    {
        LOCK(g_minter_threads_mutex);
        if (m_minter_threads.count(name)) {
            // Assigning over a running std::thread would call std::terminate.
            LogPrintf("StartMintStake: minter already running for wallet %s\n", name);
            return;
        }
        auto thread = std::thread([&m_node, wallet]() {
            util::TraceThread("minter", [&m_node, wallet]() {
                ThreadStakeMinter(m_node, wallet.get());
            });
        });
        m_minter_threads.emplace(name, std::make_pair(wallet, std::move(thread)));
    }
    StartMiningStatusLogger();
}

bool GenerateBlocks(const CChainParams& params, Chainstate& chainstate, CTxMemPool* mempool, int nGenerate, const CScript& coinbase_script)
{
    int nHeightEnd = 0;
    int nHeight = 0;
    {
        LOCK(cs_main);
        nHeight = chainstate.m_chain.Height();
        nHeightEnd = nHeight + nGenerate;
    }

    unsigned int nExtraNonce = 0;
    while (chainstate.m_chain.Height() < nHeightEnd) {
        if (ShutdownRequested()) return false;

        const CChainParams& chainparams = params;
        CBlockIndex* pindexPrev;
        uint256 prev_tip_hash;
        {
            LOCK(cs_main);
            pindexPrev = chainstate.m_chain.Tip();
            prev_tip_hash = pindexPrev->GetBlockHash();
        }

        std::unique_ptr<CBlockTemplate> pblocktemplate;
        try {
            LOCK(cs_main);
            pblocktemplate = BlockAssembler(chainstate, mempool).CreateNewBlock(coinbase_script);
        } catch (const std::runtime_error& e) {
            LogPrintf("GenerateBlocks: %s\n", e.what());
            return false;
        }

        if (!pblocktemplate.get()) {
            LogPrintf("GenerateBlocks: failed to create block template\n");
            return false;
        }

        CBlock* pblock = &pblocktemplate->block;
        IncrementExtraNonce(pblock, pindexPrev, nExtraNonce);

        while (!ShutdownRequested()) {
            pblock->nNonce++;
            if (CheckProofOfWork(pblock->GetHash(), pblock->nBits, params.GetConsensus())) {
                break;
            }

            // Check if the chain tip has changed; if so, abandon this block
            // and rebuild from the new tip.
            uint256 current_tip;
            {
                LOCK(cs_main);
                current_tip = chainstate.m_chain.Tip()->GetBlockHash();
            }
            if (current_tip != prev_tip_hash) {
                LogPrintf("GenerateBlocks: chain tip changed, rebuilding block template\n");
                break;
            }
        }

        if (ShutdownRequested()) return false;

        // If tip changed, skip submitting this stale block and loop to rebuild
        {
            LOCK(cs_main);
            if (chainstate.m_chain.Tip()->GetBlockHash() != prev_tip_hash) {
                continue;
            }
        }

        std::shared_ptr<const CBlock> shared_pblock = std::make_shared<const CBlock>(*pblock);
        if (!chainstate.m_chainman.ProcessNewBlock(shared_pblock, true, true, nullptr)) {
            LogPrintf("GenerateBlocks: ProcessNewBlock failed\n");
            return false;
        }
        ++g_cpu_blocks_mined;
        LogPrintf("GenerateBlocks: proof-of-work block mined: %s\n", pblock->GetHash().ToString());
    }
    return true;
}

// Snapshot of the wallets that currently have a minter thread.
static std::vector<std::shared_ptr<CWallet>> MintingWallets()
{
    std::vector<std::shared_ptr<CWallet>> wallets;
    LOCK(g_minter_threads_mutex);
    for (const auto& [name, entry] : m_minter_threads) {
        wallets.push_back(entry.first);
    }
    return wallets;
}

//! Log what proof-of-work mining and proof-of-stake minting is currently
//! doing. Called periodically by the mining status logger thread.
static void LogMiningStatus()
{
    // MintingWallets() only copies shared pointers while holding the (leaf)
    // minter threads mutex; wallet state is queried after that lock has been
    // released again.
    std::vector<std::string> minters;
    for (const auto& wallet : MintingWallets()) {
        minters.push_back(strprintf("%s (%s%s)", wallet->GetName(),
                                    wallet->IsLocked() ? "locked" : "unlocked",
                                    wallet->m_should_stop_minting ? ", stopping" : ""));
    }

    const std::string minting{minters.empty() ? std::string("inactive (no wallets minting)")
                                              : Join(minters, ", ")};

    LogPrintf("Mining status: proof-of-work mining %s, %s block(s) mined; "
              "proof-of-stake minting %s, %s block(s) minted\n",
              g_mining_active.load(std::memory_order_relaxed) ? "active" : "inactive",
              std::to_string(g_cpu_blocks_mined.load(std::memory_order_relaxed)),
              minting,
              std::to_string(g_pos_blocks_minted.load(std::memory_order_relaxed)));
}

//! Periodically write the mining and minting status to the log.
static void MiningStatusLogger()
{
    util::ThreadRename("mining-status");
    do {
        LogMiningStatus();
        // Sleep in one second slices so that stopping the logger does not
        // have to wait out a full interval.
        for (int i = 0; i < MINING_STATUS_LOG_INTERVAL_SECONDS; ++i) {
            {
                LOCK(g_status_logger_mutex);
                if (!g_status_logger_running) break;
            }
            UninterruptibleSleep(std::chrono::seconds{1});
        }
    } while (WITH_LOCK(g_status_logger_mutex, return g_status_logger_running));
    LogPrintf("Mining status logger stopped\n");
}

//! Start logging the mining and minting status periodically. The logger is
//! reference counted, so it keeps running as long as at least one subsystem
//! (CPU mining or stake minting) still needs it.
static void StartMiningStatusLogger()
{
    LOCK(g_status_logger_mutex);
    if (++g_status_logger_refs > 1) return;
    assert(!g_status_logger_running);
    g_status_logger_running = true;
    g_status_logger_thread = std::thread(MiningStatusLogger);
}

//! Stop logging the mining and minting status once no subsystem needs it
//! anymore.
static void StopMiningStatusLogger()
{
    std::thread thread;
    {
        LOCK(g_status_logger_mutex);
        if (g_status_logger_refs == 0) return;
        if (--g_status_logger_refs > 0) return;
        g_status_logger_running = false;
        // Move the thread out so it can be joined without holding the lock,
        // which the logger thread needs to acquire to notice the stop.
        thread = std::move(g_status_logger_thread);
    }
    thread.join();
}

static void ThreadCPUminer(NodeContext& m_node)
{
    util::ThreadRename("miner");
    LogPrintf("CPU miner started\n");

    while (g_mining_active.load(std::memory_order_relaxed)) {
        // Collect all unlocked wallets. The map is only read inside
        // MintingWallets(); IsLocked() is called without the map lock held.
        std::vector<std::shared_ptr<CWallet>> unlocked_wallets;
        for (const auto& wallet : MintingWallets()) {
            if (!wallet->IsLocked()) unlocked_wallets.push_back(wallet);
        }

        if (unlocked_wallets.empty()) {
            LogPrintf("CPU miner: no unencrypted wallets available, sleeping\n");
            UninterruptibleSleep(std::chrono::seconds(10));
            continue;
        }

        // Randomly select one unlocked wallet
        size_t idx = GetRand(unlocked_wallets.size());
        const auto& selected_wallet = unlocked_wallets[idx];

        // Randomly select an output type
        static const std::vector<OutputType> output_types = {
            OutputType::LEGACY, OutputType::BECH32, OutputType::BECH32M
        };
        OutputType random_type = output_types[GetRand(output_types.size())];

        auto op_dest = selected_wallet->GetNewDestination(random_type, "miner");
        if (!op_dest) {
            LogPrintf("CPU miner: failed to get destination from selected wallet\n");
            UninterruptibleSleep(std::chrono::seconds(10));
            continue;
        }
        CScript coinbase_script = GetScriptForDestination(*op_dest);

        if (!GenerateBlocks(Params(), m_node.chainman->ActiveChainstate(), m_node.mempool.get(), 1, coinbase_script)) {
            break;
        }
    }

    LogPrintf("CPU miner stopped\n");
}

void StartMining(NodeContext& m_node)
{
    g_mining_active.store(true, std::memory_order_relaxed);
    g_mining_thread = std::thread([&m_node]() { ThreadCPUminer(m_node); });
    StartMiningStatusLogger();
}

void StopMining()
{
    g_mining_active.store(false, std::memory_order_relaxed);
    if (g_mining_thread.joinable()) {
        g_mining_thread.join();
    }
    StopMiningStatusLogger();
}

void StopMintStake(const std::string& wallet_name)
{
    MinterThreads::mapped_type entry;
    {
        LOCK(g_minter_threads_mutex);
        auto it = m_minter_threads.find(wallet_name);
        if (it == m_minter_threads.end()) return;
        entry = std::move(it->second);
        m_minter_threads.erase(it);
    }
    // Signal and join without the map lock: the join can take as long as the
    // minter's current sleep. m_should_stop_minting is atomic, so cs_wallet
    // is not needed to set it.
    entry.first->m_should_stop_minting = true;
    if (entry.second.joinable()) {
        entry.second.join();
    }
    EraseCoinStakeSearchTime(wallet_name);
    StopMiningStatusLogger();
}

void StopAllMintStakes()
{
    MinterThreads stopping;
    {
        LOCK(g_minter_threads_mutex);
        stopping.swap(m_minter_threads);
    }
    // Signal every minter first so they wind down in parallel, then join.
    for (auto& [name, entry] : stopping) {
        entry.first->m_should_stop_minting = true;
    }
    for (auto& [name, entry] : stopping) {
        if (entry.second.joinable()) {
            entry.second.join();
        }
        EraseCoinStakeSearchTime(name);
    }
    StopMiningStatusLogger();
}
} // namespace node
