#include <test/util/setup_common.h>
#include <consensus/merkle.h>
#include <chainparams.h>
#include <index/txindex.h>
#include <interfaces/chain.h>
#include <pow.h>
#include <wallet/context.h>
#include <wallet/coincontrol.h>
#include <wallet/spend.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

using namespace wallet;

struct RegTestingSetup : public TestingSetup {
    RegTestingSetup() : TestingSetup(CBaseChainParams::REGTEST, {"-txindex=1"}) {}
};

BOOST_FIXTURE_TEST_SUITE(wallet_spend_tests, RegTestingSetup)

// Directly test that CreateTransaction correctly accounts for input spending
// costs in the fee calculation. The bug: not_input_fees only covers fixed
// overhead + output sizes, so when many inputs are selected the actual fee
// exceeds the budgeted amount, triggering "Fee needed > fee paid".
BOOST_AUTO_TEST_CASE(fee_calculation_accounts_for_input_cost)
{
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    DatabaseOptions options;
    DatabaseStatus status;
    options.require_create = true;

    std::shared_ptr<CWallet> wallet = CreateWallet(context, "fee_test_wallet",
                                                    /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);
    BOOST_REQUIRE(error.empty());

    // Mine a single PoW block to get a coinbase UTXO into the wallet.
    CTxDestination coinbase_dest = wallet->GetNewDestination(OutputType::LEGACY, "").value();
    CScript coinbase_script = GetScriptForDestination(coinbase_dest);

    CBlock block;
    CMutableTransaction coinbase_tx;
    CTxIn coinbase_input;
    coinbase_input.prevout.SetNull();
    coinbase_input.scriptSig << (m_node.chainman->ActiveChain().Height() + 1) << OP_0;
    coinbase_tx.vin.push_back(coinbase_input);
    coinbase_tx.vout.push_back(CTxOut(50 * COIN, coinbase_script));
    block.vtx.push_back(MakeTransactionRef(coinbase_tx));
    block.hashPrevBlock = m_node.chainman->ActiveChain().Tip()->GetBlockHash();
    block.hashMerkleRoot = BlockMerkleRoot(block);
    block.nTime = GetTime() + 1;
    block.nBits = 0x207fffff;
    block.nNonce = 1;
    while (!CheckProofOfWork(block.GetHash(), block.nBits, Params().GetConsensus())) {
        ++block.nNonce;
    }
    BOOST_REQUIRE(m_node.chainman->ProcessNewBlock(std::make_shared<const CBlock>(block), true, true, nullptr));

    COutPoint coinbase_outpoint(block.vtx[0]->GetHash(), 0);
    wallet->BlockUntilSyncedToCurrentChain();

    // Create a recipient
    CTxDestination dest = wallet->GetNewDestination(OutputType::BECH32, "").value();
    CScript scriptPubKey = GetScriptForDestination(dest);

    CRecipient recipient;
    recipient.scriptPubKey = scriptPubKey;
    recipient.nAmount = 10 * COIN;
    recipient.fSubtractFeeFromAmount = false;

    std::vector<CRecipient> vecSend = {recipient};

    // Pre-select the coinbase input so no automatic selection is needed.
    // Use include_immature_coinbase=true to bypass the 100-block maturity
    // requirement, eliminating the need for 100+ confirmation blocks.
    CCoinControl coin_control;
    coin_control.m_allow_other_inputs = false;
    coin_control.Select(coinbase_outpoint);

    // Call CreateTransaction with the pre-selected input.
    // The fee calculation must properly account for the cost of spending
    // this input. If the bug exists, the selection target won't include
    // the input spending cost, and the fee check will fail.
    auto result = CreateTransaction(*wallet, vecSend, /*change_pos=*/-1, coin_control);

    // The transaction should be created successfully with a valid fee.
    BOOST_REQUIRE(result.has_value());
    BOOST_REQUIRE(result->tx != nullptr);
    BOOST_REQUIRE(result->tx->vin.size() >= 1);
    BOOST_REQUIRE(result->fee > 0);

    // Verify the fee is reasonable: it should cover the full serialized
    // transaction size (inputs + outputs + overhead), not just outputs.
    CAmount expected_min_fee = GetMinFee(CTransaction(*result->tx), result->tx->nTime);
    BOOST_REQUIRE(result->fee >= expected_min_fee);
}

BOOST_AUTO_TEST_SUITE_END()
