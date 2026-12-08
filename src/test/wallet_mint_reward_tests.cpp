#include <test/util/setup_common.h>

#include <consensus/amount.h>
#include <key.h>
#include <policy/feerate.h>
#include <primitives/transaction.h>
#include <pubkey.h>
#include <script/signingprovider.h>
#include <script/standard.h>
#include <uint256.h>
#include <util/translation.h>
#include <wallet/coincontrol.h>
#include <wallet/context.h>
#include <wallet/spend.h>
#include <wallet/transaction.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

using namespace wallet;

BOOST_FIXTURE_TEST_SUITE(wallet_mint_reward_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(fee_rate_does_not_wrap_negative_input_size)
{
    // CalculateMaximumSignedInputSize() reports an undeterminable input size
    // as -1. CFeeRate::GetFee() must not reinterpret that as a huge unsigned
    // size.
    const CFeeRate rate{1000, 1000}; // 1000 sat per kvB
    BOOST_CHECK_EQUAL(rate.GetFee(-1), 0);
    BOOST_CHECK_EQUAL(rate.GetFee(0), 0);
    BOOST_CHECK_EQUAL(rate.GetFee(1000), 1000);
}

BOOST_AUTO_TEST_CASE(mint_reward_p2pk_output_is_listed_with_zero_fee)
{
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;
    options.require_create = true;

    std::shared_ptr<CWallet> wallet = CreateWallet(context, "mint_reward_wallet",
                                                   /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);

    // Take a key from the LEGACY (pkh) descriptor and build the bare P2PK
    // script for it, exactly as CreateCoinStake() does for the mint reward.
    CTxDestination dest;
    auto op_dest = wallet->GetNewDestination(OutputType::LEGACY, "mintkey");
    BOOST_REQUIRE(op_dest.has_value());
    dest = *op_dest;

    auto* pkh = std::get_if<PKHash>(&dest);
    BOOST_REQUIRE(pkh != nullptr);

    std::unique_ptr<SigningProvider> provider;
    CPubKey pubkey;
    {
        LOCK(wallet->cs_wallet);
        provider = wallet->GetSolvingProvider(GetScriptForDestination(dest));
        BOOST_REQUIRE(provider != nullptr);
        BOOST_REQUIRE(provider->GetPubKey(ToKeyID(*pkh), pubkey));
    }

    const CScript reward_script = GetScriptForRawPubKey(pubkey);

    // Record it as a confirmed output, the way a minted reward would arrive.
    {
        LOCK(wallet->cs_wallet);
        CMutableTransaction tx;
        tx.vin.emplace_back(COutPoint(uint256S("01"), 0));
        tx.vout.emplace_back(CAmount{5 * COIN}, reward_script);
        wallet->AddToWallet(MakeTransactionRef(std::move(tx)),
                            TxStateConfirmed{m_node.chainman->ActiveChain().Tip()->GetBlockHash(),
                                             m_node.chainman->ActiveChain().Height(), 0});
    }

    CCoinControl cc;
    cc.m_allow_other_inputs = true;

    // Without a feerate the output is listed with an unknown size and zero fee.
    {
        LOCK(wallet->cs_wallet);
        const CoinsResult coins = AvailableCoins(*wallet, &cc, /*feerate=*/std::nullopt);
        BOOST_REQUIRE_EQUAL(coins.Size(), 1);
        const COutput& out = coins.All().front();
        BOOST_CHECK_EQUAL(out.input_bytes, -1);
        BOOST_CHECK(out.spendable);
        BOOST_CHECK_EQUAL(out.GetFee(), 0);
    }

    // With a feerate -- which is what CreateTransaction() passes -- the fee
    // must still be zero for an output whose size could not be determined.
    {
        LOCK(wallet->cs_wallet);
        const CFeeRate feerate{1000, 1000};
        const CoinsResult coins = AvailableCoins(*wallet, &cc, feerate);
        BOOST_REQUIRE_EQUAL(coins.Size(), 1);
        const COutput& out = coins.All().front();
        BOOST_CHECK_EQUAL(out.input_bytes, -1);
        BOOST_CHECK_EQUAL(out.GetFee(), 0);
    }
}

BOOST_AUTO_TEST_SUITE_END()
