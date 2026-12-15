// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-2022 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/miner.h>

#include <arith_uint256.h>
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
#include <util/translation.h>
#include <validation.h>
#include <kernel.h>
#include <net.h>
#include <interfaces/chain.h>
#include <node/context.h>
#include <node/interface_ui.h>
#include <util/exception.h>
#include <util/thread.h>
#include <wallet/coincontrol.h>
#include <wallet/spend.h>
#include <wallet/wallet.h>

#include <atomic>
#include <chrono>
#include <algorithm>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

using wallet::CWallet;
using wallet::COutput;
using wallet::CCoinControl;
using wallet::ReserveDestination;

int64_t nLastCoinStakeSearchInterval = 0;

namespace node {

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
std::unique_ptr<CBlockTemplate> BlockAssembler::CreateNewBlock(const CScript& scriptPubKeyIn, CWallet* pwallet, bool* pfPoSCancel, NodeContext* m_node, CTxDestination destination, const CMutableTransaction* preset_coinstake)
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

    if (pwallet == nullptr && preset_coinstake == nullptr) {
        pblock->nBits = GetNextTargetRequired(pindexPrev, false, chainparams.GetConsensus());
        coinbaseTx.vout[0].nValue = GetProofOfWorkReward(pblock->nBits, pblock->nTime);
    }

    // Add dummy coinbase tx as first transaction
    pblock->vtx.emplace_back();
    pblocktemplate->vTxFees.push_back(-1); // updated at end
    pblocktemplate->vTxSigOpsCost.push_back(-1); // updated at end

    // peercoin: if coinstake available add coinstake tx
    static int64_t nLastCoinStakeSearchTime = pblock->nTime;  // only initialized at startup

    if (pwallet || preset_coinstake)  // attemp to find a coinstake
    {
        *pfPoSCancel = true;
        pblock->nBits = GetNextTargetRequired(pindexPrev, true, chainparams.GetConsensus());
        CMutableTransaction txCoinStake;
        bool have_coinstake{false};

        if (preset_coinstake) {
            // The caller has already found the kernel, so use its coinstake
            // rather than searching for one a second time.
            txCoinStake = *preset_coinstake;
            have_coinstake = true;
        } else {
            int64_t nSearchTime = txCoinStake.nTime; // search to current time
            if (nSearchTime > nLastCoinStakeSearchTime)
            {
                have_coinstake = pwallet->CreateCoinStake(*m_node->chainman, pwallet, pblock->nBits, txCoinStake, destination);
                nLastCoinStakeSearchInterval = nSearchTime - nLastCoinStakeSearchTime;
                nLastCoinStakeSearchTime = nSearchTime;
            }
        }

        const int64_t earliest_coinstake_time{std::max(
            pindexPrev->GetMedianTimePast() + 1,
            pindexPrev->GetBlockTime() - (IsProtocolV09(pindexPrev->GetBlockTime()) ? MAX_FUTURE_BLOCK_TIME : MAX_FUTURE_BLOCK_TIME_PREV9))};

        std::cout << "[mint] CreateNewBlock: tip=" << pindexPrev->GetBlockHash().ToString()
                  << " height=" << pindexPrev->nHeight
                  << " time=" << pindexPrev->GetBlockTime()
                  << " mtp=" << pindexPrev->GetMedianTimePast()
                  << " earliest coinstake time=" << earliest_coinstake_time
                  << " have_coinstake=" << have_coinstake
                  << " preset_coinstake=" << (preset_coinstake != nullptr)
                  << " coinstake=" << txCoinStake.GetHash().ToString()
                  << " coinstake.nTime=" << txCoinStake.nTime
                  << std::endl;

        if (have_coinstake && txCoinStake.nTime >= earliest_coinstake_time)
        {   // make sure coinstake would meet timestamp protocol
            // as it would be the same as the block timestamp
            coinbaseTx.vout[0].SetEmpty();
            coinbaseTx.nTime = txCoinStake.nTime;
            pblock->vtx.push_back(MakeTransactionRef(CTransaction(txCoinStake)));
            *pfPoSCancel = false;
        }

        if (*pfPoSCancel) {
            std::cout << "[mint] CreateNewBlock: giving up, no coinstake that a block could carry"
                      << std::endl;
            return nullptr; // peercoin: there is no point to continue if we failed to create coinstake
        }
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

    // The merkle root commits to every transaction in the block, including the
    // coinbase, whose witness commitment has only just been appended to it. It
    // therefore has to be computed here, once the coinbase is final.
    //
    // It cannot be left to the caller. IncrementExtraNonce() and SetExtraNonce()
    // recompute it after they change the coinbase script signature, which is why
    // the proof-of-work paths never noticed that it was missing, but a block that
    // is assembled around an already found coinstake is submitted as it is, and
    // would otherwise be rejected with "bad-txnmrklroot". TestBlockValidity()
    // below does not catch that, because it is asked not to check the merkle
    // root.
    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);

    LogPrintf("CreateNewBlock(): block weight: %u txs: %u fees: %ld sigops %d\n", GetBlockWeight(*pblock), nBlockTx, nFees, nBlockSigOpsCost);

    std::cout << "[mint] CreateNewBlock: assembled block, weight=" << GetBlockWeight(*pblock)
              << " txs=" << pblock->vtx.size()
              << " nBits=" << strprintf("%08x", pblock->nBits)
              << " pos=" << pblock->IsProofOfStake()
              << std::endl;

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
    }
    return true;
}

//! Number of leading zero bits in a 256-bit hash.
static uint32_t HashLeadingZeroBits(const uint256& hash)
{
    // arith_uint256::bits() returns the number of bits required to represent
    // the value, so the number of leading zero bits is whatever is left over.
    return static_cast<uint32_t>(256 - UintToArith256(hash).bits());
}

//! Number of leading zero bits in the proof-of-work target encoded in nBits.
static uint32_t CompactTargetLeadingZeroBits(uint32_t nBits)
{
    const uint32_t exponent{(nBits >> 24) & 0xff};
    const uint32_t mantissa{nBits & 0x00ffffff};
    if (mantissa == 0) return 0;

    uint32_t mantissa_bits{0};
    for (uint32_t remaining{mantissa}; remaining != 0; remaining >>= 1) ++mantissa_bits;

    // The target is mantissa * 2^(8 * (exponent - 3)), so its bit length is the
    // bit length of the mantissa plus eight bits per unit of exponent.
    const int32_t shift{static_cast<int32_t>(exponent) - 3};
    if (shift <= 0) return 0;
    const int32_t leading_zero_bits{256 - static_cast<int32_t>(mantissa_bits) - 8 * shift};
    return leading_zero_bits > 0 ? static_cast<uint32_t>(leading_zero_bits) : 0;
}

//! Convert a compact difficulty target (nBits) into a floating point
//! difficulty, using the same formula that the wallet uses to report the
//! difficulty of a block, so that the numbers shown in the GUI are consistent
//! with the rest of the client.
static double CompactToDifficulty(uint32_t nBits)
{
    const uint32_t mantissa{nBits & 0x00ffffff};
    if (mantissa == 0) return 0;

    int32_t exponent{static_cast<int32_t>((nBits >> 24) & 0xff)};
    double difficulty{static_cast<double>(0x0000ffff) / static_cast<double>(mantissa)};
    while (exponent < 29) {
        difficulty *= 256.0;
        ++exponent;
    }
    while (exponent > 29) {
        difficulty /= 256.0;
        --exponent;
    }
    return difficulty;
}

//! Set the extra nonce in the coinbase of a freshly assembled block template,
//! and recompute its merkle root.
//!
//! Unlike IncrementExtraNonce(), this keeps no state between calls, so that it
//! can be used by several threads at once, each of which searches a block that
//! carries its own extra nonce.
static void SetExtraNonce(CBlock* pblock, const CBlockIndex* pindexPrev, uint32_t nExtraNonce)
{
    // CBlockIndex::nHeight is an int, so assign rather than brace-initialize
    // the unsigned height, which would be a narrowing conversion.
    unsigned int nHeight = pindexPrev->nHeight + 1;
    CMutableTransaction txCoinbase{*pblock->vtx[0]};
    txCoinbase.vin[0].scriptSig = CScript() << nHeight << CScriptNum(nExtraNonce);
    assert(txCoinbase.vin[0].scriptSig.size() <= 100);

    pblock->vtx[0] = MakeTransactionRef(std::move(txCoinbase));
    pblock->hashMerkleRoot = BlockMerkleRoot(*pblock);
}

//! The statistics of a single hashing thread, together with the number of
//! hashes that have already been merged into the shared statistics.
struct MiningThreadStats {
    MiningStats stats;
    uint64_t published_attempts{0};
};

//! Run a single proof-of-work search for at most the given duration.
//!
//! The block that is searched carries the given extra nonce, so that several
//! threads search blocks that differ from one another rather than computing the
//! very same hashes over and over.
//!
//! @param[in] shared_stats  The statistics shared between all threads.
//! @param[in] shared_lock   Guards the shared statistics.
//! @param[in] thread_stats  The statistics of this thread, merged into the
//!                          shared ones while the search runs. They are only
//!                          ever touched by this thread.
//! @param[in] nExtraNonce   The extra nonce that this thread's block carries.
//! @param[in] mined         Set once any thread has mined a block, so that the
//!                          other threads can stop searching.
static bool MineBlockForDurationSingle(ChainstateManager& chainman, std::chrono::milliseconds duration,
                                       const CScript& coinbase_script, MiningStats* shared_stats,
                                       Mutex* shared_lock, MiningThreadStats& thread_stats,
                                       uint32_t nExtraNonce, const std::atomic<bool>& mined)
{
    const CChainParams& params{chainman.GetParams()};
    Chainstate& chainstate{chainman.ActiveChainstate()};
    CTxMemPool* mempool{chainstate.GetMempool()};

    // Throttle progress notifications so that a listener (e.g. the GUI) is not
    // flooded with updates while the hashes are being computed.
    constexpr std::chrono::milliseconds PROGRESS_INTERVAL{100};
    auto progress_last{SteadyClock::now()};
    std::function<void(const MiningStats&)> progress_callback;
    if (shared_stats) progress_callback = shared_stats->progress_callback;

    // Merge the statistics of this thread into the shared ones, and notify the
    // listener of the combined result. The shared statistics are only ever
    // touched while the lock is held, and this thread's own statistics are only
    // ever touched by this thread, so no further synchronization is needed.
    auto notify_progress = [&](bool force = false) {
        if (!shared_stats || !progress_callback) return;
        const auto now{SteadyClock::now()};
        if (!force && now - progress_last < PROGRESS_INTERVAL) return;
        progress_last = now;

        MiningStats snapshot;
        {
            LOCK(*shared_lock);
            shared_stats->attempts += thread_stats.stats.attempts - thread_stats.published_attempts;
            thread_stats.published_attempts = thread_stats.stats.attempts;
            shared_stats->best_leading_zero_bits = std::max(shared_stats->best_leading_zero_bits, thread_stats.stats.best_leading_zero_bits);
            shared_stats->target_leading_zero_bits = std::max(shared_stats->target_leading_zero_bits, thread_stats.stats.target_leading_zero_bits);
            shared_stats->target_difficulty = std::max(shared_stats->target_difficulty, thread_stats.stats.target_difficulty);

            snapshot.attempts = shared_stats->attempts;
            snapshot.best_leading_zero_bits = shared_stats->best_leading_zero_bits;
            snapshot.target_leading_zero_bits = shared_stats->target_leading_zero_bits;
            snapshot.target_difficulty = shared_stats->target_difficulty;
        }
        progress_callback(snapshot);
    };

    const auto deadline{SteadyClock::now() + duration};

    // The deadline is checked here as well as in the inner loop below: once the
    // budget has been spent, the inner loop would not run at all, and without
    // this check the outer loop would rebuild block templates forever.
    while (!ShutdownRequested() && !mined.load() && SteadyClock::now() < deadline) {
        CBlockIndex* pindexPrev;
        uint256 prev_tip_hash;
        {
            LOCK(cs_main);
            pindexPrev = chainstate.m_chain.Tip();
            if (!pindexPrev) return false;
            prev_tip_hash = pindexPrev->GetBlockHash();
        }

        std::unique_ptr<CBlockTemplate> pblocktemplate;
        try {
            LOCK(cs_main);
            pblocktemplate = BlockAssembler(chainstate, mempool).CreateNewBlock(coinbase_script);
        } catch (const std::runtime_error& e) {
            LogPrintf("MineBlockForDuration: %s\n", e.what());
            return false;
        }
        if (!pblocktemplate) return false;

        CBlock* pblock = &pblocktemplate->block;
        SetExtraNonce(pblock, pindexPrev, nExtraNonce);

        {
            LOCK(*shared_lock);
            thread_stats.stats.target_leading_zero_bits = CompactTargetLeadingZeroBits(pblock->nBits);
            thread_stats.stats.target_difficulty = CompactToDifficulty(pblock->nBits);
        }
        notify_progress();

        // Check the chain tip only every so often, as taking cs_main on every
        // hash would dominate the cost of hashing.
        // hash would dominate the cost of mining.
        constexpr uint32_t TIP_CHECK_INTERVAL{4096};
        uint32_t hashes_since_tip_check{0};

        while (!ShutdownRequested() && !mined.load() && SteadyClock::now() < deadline) {
            ++pblock->nNonce;
            ++thread_stats.stats.attempts;

            const uint256 hash{pblock->GetHash()};
            const uint32_t leading_zero_bits{HashLeadingZeroBits(hash)};
            if (leading_zero_bits > thread_stats.stats.best_leading_zero_bits) {
                thread_stats.stats.best_leading_zero_bits = leading_zero_bits;
            }
            notify_progress();

            if (CheckProofOfWork(hash, pblock->nBits, params.GetConsensus())) {
                // The hash meets the target, so it is by definition the best
                // result of this search. Record it, and push the final
                // statistics to the listener before the block is processed and
                // broadcast, so that a listener shows the completed search
                // rather than the last notification that was throttled away.
                {
                    LOCK(*shared_lock);
                    thread_stats.stats.best_leading_zero_bits = std::max(thread_stats.stats.best_leading_zero_bits, leading_zero_bits);
                    thread_stats.stats.target_leading_zero_bits = CompactTargetLeadingZeroBits(pblock->nBits);
                    thread_stats.stats.target_difficulty = CompactToDifficulty(pblock->nBits);
                }
                notify_progress(/*force=*/true);

                const std::shared_ptr<const CBlock> mined_block{std::make_shared<const CBlock>(*pblock)};
                if (!chainman.ProcessNewBlock(mined_block, /*force_processing=*/true, /*min_pow_checked=*/true, nullptr)) {
                    LogPrintf("MineBlockForDuration: ProcessNewBlock failed\n");
                    return false;
                }
                return true;
            }

            if (++hashes_since_tip_check >= TIP_CHECK_INTERVAL) {
                hashes_since_tip_check = 0;
                LOCK(cs_main);
                if (chainstate.m_chain.Tip()->GetBlockHash() != prev_tip_hash) break;
            }
        }

        // Either the nonce space was exhausted or the chain tip moved on. In
        // both cases the template is stale, so rebuild it from the new tip.
    }

    return false;
}

bool MineBlockForDuration(ChainstateManager& chainman, std::chrono::milliseconds duration,
                          const CScript& coinbase_script, MiningStats* stats,
                          unsigned int num_threads)
{
    num_threads = std::max(1U, num_threads);

    Mutex stats_lock;
    std::vector<MiningThreadStats> thread_stats(num_threads);
    std::atomic<bool> mined{false};

    // The first thread runs on the calling thread, so that a caller which wants
    // to keep one of its own threads free does not have to spawn a thread just
    // to wait for the search to finish.
    std::vector<std::thread> threads;
    threads.reserve(num_threads - 1);
    for (unsigned int i = 1; i < num_threads; ++i) {
        threads.emplace_back([&, i]() {
            if (MineBlockForDurationSingle(chainman, duration, coinbase_script, stats, &stats_lock, thread_stats[i], i, mined)) {
                mined.store(true);
            }
        });
    }

    const bool found{MineBlockForDurationSingle(chainman, duration, coinbase_script, stats, &stats_lock, thread_stats[0], 0, mined)};
    if (found) mined.store(true);

    for (std::thread& thread : threads) thread.join();

    // Merge whatever the last progress notification of each thread did not
    // publish yet, so that the caller sees the complete result of the search.
    if (stats) {
        LOCK(stats_lock);
        for (const MiningThreadStats& thread : thread_stats) {
            stats->attempts += thread.stats.attempts - thread.published_attempts;
            stats->best_leading_zero_bits = std::max(stats->best_leading_zero_bits, thread.stats.best_leading_zero_bits);
            stats->target_leading_zero_bits = std::max(stats->target_leading_zero_bits, thread.stats.target_leading_zero_bits);
            stats->target_difficulty = std::max(stats->target_difficulty, thread.stats.target_difficulty);
        }
    }

    return mined.load();
}

bool SubmitCoinStake(ChainstateManager& chainman, const CMutableTransaction& txCoinStake)
{
    Chainstate& chainstate{chainman.ActiveChainstate()};
    CTxMemPool* mempool{chainstate.GetMempool()};

    std::cout << "[mint] SubmitCoinStake: coinstake " << txCoinStake.GetHash().ToString()
              << " nTime=" << txCoinStake.nTime
              << " vin=" << txCoinStake.vin.size()
              << " vout=" << txCoinStake.vout.size()
              << " mempool=" << (mempool != nullptr)
              << std::endl;

    // The block is assembled by the same code that assembles a proof-of-work
    // block, so that the coinbase commitment, the merkle root, the timestamp
    // clamping and the validity test are all handled in exactly one place. The
    // coinstake that was already found is handed to it, so that the kernel is
    // not searched for a second time.
    //
    // The proof-of-stake coinbase output is empty - the reward is paid by the
    // coinstake itself - so no coinbase script is needed here.
    bool pfPoSCancel{false};
    std::unique_ptr<CBlockTemplate> pblocktemplate;
    try {
        LOCK(cs_main);
        pblocktemplate = BlockAssembler(chainstate, mempool)
                             .CreateNewBlock(CScript(), /*pwallet=*/nullptr, &pfPoSCancel,
                                             /*m_node=*/nullptr, CNoDestination(), &txCoinStake);
    } catch (const std::runtime_error& e) {
        LogPrintf("SubmitCoinStake: %s\n", e.what());
        std::cout << "[mint] SubmitCoinStake: FAILED, assembling the block threw: " << e.what() << std::endl;
        return false;
    }
    if (!pblocktemplate) {
        std::cout << "[mint] SubmitCoinStake: FAILED, no block template was assembled" << std::endl;
        return false;
    }

    const std::shared_ptr<const CBlock> block{std::make_shared<const CBlock>(pblocktemplate->block)};
    std::cout << "[mint] SubmitCoinStake: submitting block " << block->GetHash().ToString()
              << " txs=" << block->vtx.size()
              << " nTime=" << block->nTime
              << " nBits=" << strprintf("%08x", block->nBits)
              << std::endl;
    const bool accepted{chainman.ProcessNewBlock(block, /*force_processing=*/true, /*min_pow_checked=*/true, nullptr)};
    std::cout << "[mint] SubmitCoinStake: ProcessNewBlock " << (accepted ? "accepted the block" : "REJECTED the block") << std::endl;
    return accepted;
}

} // namespace node
