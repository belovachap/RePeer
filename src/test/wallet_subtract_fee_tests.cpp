#include <interfaces/chain.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <test/util/setup_common.h>
#include <wallet/coincontrol.h>
#include <wallet/context.h>
#include <wallet/spend.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

using namespace wallet;

BOOST_FIXTURE_TEST_SUITE(wallet_subtract_fee_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(subtract_fee_from_output_reduces_amount_and_creates_change)
{
    // Create a wallet
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    options.require_create = true;
    std::shared_ptr<CWallet> wallet = CreateWallet(context, "subtract_fee_wallet", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);
    BOOST_REQUIRE(!wallet->IsCrypted());

    // Generate a new address for the large input
    CTxDestination input_dest;
    {
        LOCK(wallet->cs_wallet);
        auto op_dest = wallet->GetNewDestination(OutputType::BECH32, "input");
        BOOST_REQUIRE(op_dest.has_value());
        input_dest = *op_dest;
    }

    // Create a coinbase transaction with a large output to serve as our input
    CAmount large_input_amount = COIN * 10; // 10 coins
    CScript input_script = GetScriptForDestination(input_dest);

    // Use a non-coinbase transaction so it's not subject to coinbase maturity
    CMutableTransaction input_tx;
    input_tx.vin.resize(1);
    input_tx.vin[0].prevout = COutPoint(uint256S("1"), 0);
    input_tx.vin[0].scriptSig << OP_0;
    input_tx.vout.resize(1);
    input_tx.vout[0] = CTxOut(large_input_amount, input_script);
    CTransactionRef input_ref = MakeTransactionRef(std::move(input_tx));

    // Add the transaction to the wallet so it becomes available as a UTXO
    {
        LOCK(wallet->cs_wallet);
        TxStateConfirmed state{m_node.chainman->ActiveChain().Tip()->GetBlockHash(),
                               m_node.chainman->ActiveChain().Height(), 0};
        wallet->AddToWallet(input_ref, state);
    }

    // Verify the wallet now has the large UTXO available
    {
        LOCK(wallet->cs_wallet);
        CCoinControl cc;
        cc.m_allow_other_inputs = true;
        CoinsResult available = AvailableCoins(*wallet, &cc);
        BOOST_REQUIRE(available.Size() >= 1);
        BOOST_REQUIRE(available.GetTotalAmount() == large_input_amount);
    }

    // Now create a transaction with a small output and subtract fee from output
    CAmount small_output_amount = COIN; // 1 coin
    CTxDestination output_dest;
    {
        LOCK(wallet->cs_wallet);
        auto op_dest = wallet->GetNewDestination(OutputType::BECH32, "output");
        BOOST_REQUIRE(op_dest.has_value());
        output_dest = *op_dest;
    }
    CScript output_script = GetScriptForDestination(output_dest);

    CRecipient recipient;
    recipient.scriptPubKey = output_script;
    recipient.nAmount = small_output_amount;
    recipient.fSubtractFeeFromAmount = true;

    std::vector<CRecipient> vecSend = {recipient};

    CCoinControl coin_control;
    coin_control.m_allow_other_inputs = true;

    auto result = CreateTransaction(*wallet, vecSend, /*change_pos=*/-1, coin_control);
    BOOST_REQUIRE(result.has_value());

    const CTransaction& tx = *result->tx;

    // The transaction should have at least 2 outputs: the payment output and a change output
    BOOST_REQUIRE(tx.vout.size() >= 2);

    // Find the payment output (the one sent to output_dest)
    CTxOut payment_output;
    bool found_payment = false;
    for (size_t i = 0; i < tx.vout.size(); i++) {
        const CTxOut& out = tx.vout[i];
        CTxDestination dest;
        if (ExtractDestination(out.scriptPubKey, dest) && dest == output_dest) {
            payment_output = out;
            found_payment = true;
            break;
        }
    }
    BOOST_REQUIRE(found_payment);

    // The payment output should be less than the requested amount because fee was subtracted
    BOOST_REQUIRE(payment_output.nValue < small_output_amount);

    // The fee paid should equal the difference between requested and actual output
    CAmount fee_paid = result->fee;
    BOOST_REQUIRE(fee_paid > 0);
    BOOST_REQUIRE(payment_output.nValue == small_output_amount - fee_paid);

    // Verify there is a change output with the remaining coins
    // Total input = large_input_amount
    // Total output = payment_output.nValue + change_output.nValue
    // fee = large_input_amount - (payment_output.nValue + change_output.nValue)
    CAmount total_output = 0;
    for (const CTxOut& out : tx.vout) {
        total_output += out.nValue;
    }
    BOOST_REQUIRE(large_input_amount - total_output == fee_paid);

    // Verify change output exists and contains the leftover coins
    CAmount change_amount = large_input_amount - small_output_amount;
    BOOST_REQUIRE(change_amount > 0);

    // The change output should be the one NOT going to output_dest
    bool found_change = false;
    for (const CTxOut& out : tx.vout) {
        CTxDestination dest;
        if (ExtractDestination(out.scriptPubKey, dest) && dest != output_dest) {
            BOOST_REQUIRE(out.nValue == change_amount);
            found_change = true;
            break;
        }
    }
    BOOST_REQUIRE(found_change);
}

BOOST_AUTO_TEST_CASE(subtract_fee_from_multiple_outputs_mixed_sffo)
{
    // Create a wallet
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    options.require_create = true;
    std::shared_ptr<CWallet> wallet = CreateWallet(context, "mixed_sffo_wallet", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);
    BOOST_REQUIRE(!wallet->IsCrypted());

    // Generate a new address for the large input
    CTxDestination input_dest;
    {
        LOCK(wallet->cs_wallet);
        auto op_dest = wallet->GetNewDestination(OutputType::BECH32, "input");
        BOOST_REQUIRE(op_dest.has_value());
        input_dest = *op_dest;
    }

    // Create a coinbase transaction with a large output to serve as our input
    CAmount large_input_amount = COIN * 10; // 10 coins
    CScript input_script = GetScriptForDestination(input_dest);

    CMutableTransaction input_tx;
    input_tx.vin.resize(1);
    input_tx.vin[0].prevout = COutPoint(uint256S("1"), 0);
    input_tx.vin[0].scriptSig << OP_0;
    input_tx.vout.resize(1);
    input_tx.vout[0] = CTxOut(large_input_amount, input_script);
    CTransactionRef input_ref = MakeTransactionRef(std::move(input_tx));

    // Add the transaction to the wallet so it becomes available as a UTXO
    {
        LOCK(wallet->cs_wallet);
        TxStateConfirmed state{m_node.chainman->ActiveChain().Tip()->GetBlockHash(),
                               m_node.chainman->ActiveChain().Height(), 0};
        wallet->AddToWallet(input_ref, state);
    }

    // Create three recipients: two with SFFO, one without
    CAmount sffo_amount_1 = COIN;       // 1 coin, SFFO enabled
    CAmount sffo_amount_2 = 2 * COIN;    // 2 coins, SFFO enabled
    CAmount non_sffo_amount = 3 * COIN;  // 3 coins, SFFO disabled

    CTxDestination dest_1, dest_2, dest_3;
    {
        LOCK(wallet->cs_wallet);
        auto op1 = wallet->GetNewDestination(OutputType::BECH32, "sffo1");
        BOOST_REQUIRE(op1.has_value());
        dest_1 = *op1;
        auto op2 = wallet->GetNewDestination(OutputType::BECH32, "sffo2");
        BOOST_REQUIRE(op2.has_value());
        dest_2 = *op2;
        auto op3 = wallet->GetNewDestination(OutputType::BECH32, "non_sffo");
        BOOST_REQUIRE(op3.has_value());
        dest_3 = *op3;
    }

    CScript script_1 = GetScriptForDestination(dest_1);
    CScript script_2 = GetScriptForDestination(dest_2);
    CScript script_3 = GetScriptForDestination(dest_3);

    CRecipient recipient_1;
    recipient_1.scriptPubKey = script_1;
    recipient_1.nAmount = sffo_amount_1;
    recipient_1.fSubtractFeeFromAmount = true;

    CRecipient recipient_2;
    recipient_2.scriptPubKey = script_2;
    recipient_2.nAmount = sffo_amount_2;
    recipient_2.fSubtractFeeFromAmount = true;

    CRecipient recipient_3;
    recipient_3.scriptPubKey = script_3;
    recipient_3.nAmount = non_sffo_amount;
    recipient_3.fSubtractFeeFromAmount = false;

    std::vector<CRecipient> vecSend = {recipient_1, recipient_2, recipient_3};

    CCoinControl coin_control;
    coin_control.m_allow_other_inputs = true;

    auto result = CreateTransaction(*wallet, vecSend, /*change_pos=*/-1, coin_control);
    BOOST_REQUIRE(result.has_value());

    const CTransaction& tx = *result->tx;
    CAmount fee_paid = result->fee;
    BOOST_REQUIRE(fee_paid > 0);

    // The transaction should have at least 4 outputs: 3 payments + 1 change
    BOOST_REQUIRE(tx.vout.size() >= 4);

    // Find each output by its destination
    CTxOut out_1, out_2, out_3;
    bool found_1 = false, found_2 = false, found_3 = false;
    for (size_t i = 0; i < tx.vout.size(); i++) {
        const CTxOut& out = tx.vout[i];
        CTxDestination dest;
        if (ExtractDestination(out.scriptPubKey, dest)) {
            if (dest == dest_1) { out_1 = out; found_1 = true; }
            else if (dest == dest_2) { out_2 = out; found_2 = true; }
            else if (dest == dest_3) { out_3 = out; found_3 = true; }
        }
    }
    BOOST_REQUIRE(found_1);
    BOOST_REQUIRE(found_2);
    BOOST_REQUIRE(found_3);

    // The non-SFFO output should retain its exact requested amount
    BOOST_REQUIRE(out_3.nValue == non_sffo_amount);

    // The SFFO outputs should have reduced amounts
    BOOST_REQUIRE(out_1.nValue < sffo_amount_1);
    BOOST_REQUIRE(out_2.nValue < sffo_amount_2);

    // The total reduction from SFFO outputs should equal the fee paid
    CAmount reduction_1 = sffo_amount_1 - out_1.nValue;
    CAmount reduction_2 = sffo_amount_2 - out_2.nValue;
    BOOST_REQUIRE(reduction_1 + reduction_2 == fee_paid);

    // Verify total output equals total input minus fee
    CAmount total_output = 0;
    for (const CTxOut& out : tx.vout) {
        total_output += out.nValue;
    }
    BOOST_REQUIRE(large_input_amount - total_output == fee_paid);

    // Verify change output exists and contains the remaining coins
    CAmount expected_change = large_input_amount - sffo_amount_1 - sffo_amount_2 - non_sffo_amount;
    BOOST_REQUIRE(expected_change > 0);
    bool found_change = false;
    for (const CTxOut& out : tx.vout) {
        CTxDestination dest;
        if (ExtractDestination(out.scriptPubKey, dest)) {
            if (dest != dest_1 && dest != dest_2 && dest != dest_3) {
                BOOST_REQUIRE(out.nValue == expected_change);
                found_change = true;
                break;
            }
        }
    }
    BOOST_REQUIRE(found_change);
}

BOOST_AUTO_TEST_SUITE_END()
