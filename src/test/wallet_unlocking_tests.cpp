#include <interfaces/wallet.h>
#include <test/util/setup_common.h>
#include <wallet/context.h>
#include <wallet/wallet.h>

#include <boost/test/unit_test.hpp>

BOOST_FIXTURE_TEST_SUITE(wallet_unlocking_tests, TestingSetup)

BOOST_AUTO_TEST_CASE(unlock_is_per_wallet)
{
    // Create two encrypted wallets
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    SecureString passphrase{"testpassphrase"};

    // Create wallet A
    options.require_create = true;
    options.create_passphrase = passphrase;
    std::shared_ptr<CWallet> wallet_a = CreateWallet(context, "wallet_a", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet_a != nullptr);
    BOOST_REQUIRE(wallet_a->IsCrypted());
    BOOST_REQUIRE(wallet_a->IsLocked());

    // Create wallet B
    options.create_passphrase = passphrase;
    std::shared_ptr<CWallet> wallet_b = CreateWallet(context, "wallet_b", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet_b != nullptr);
    BOOST_REQUIRE(wallet_b->IsCrypted());
    BOOST_REQUIRE(wallet_b->IsLocked());

    // Unlock wallet A
    BOOST_REQUIRE(wallet_a->Unlock(passphrase));
    BOOST_REQUIRE(!wallet_a->IsLocked());

    // Unlocking wallet A must not affect wallet B
    BOOST_REQUIRE(wallet_b->IsLocked());

    // Clean up
    wallet_a->Lock();
    wallet_b->Lock();
}

BOOST_AUTO_TEST_CASE(lock_relocks_wallet)
{
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    SecureString passphrase{"testpassphrase"};
    options.require_create = true;
    options.create_passphrase = passphrase;

    std::shared_ptr<CWallet> wallet = CreateWallet(context, "test_wallet", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);
    BOOST_REQUIRE(wallet->IsCrypted());
    BOOST_REQUIRE(wallet->IsLocked());

    // Unlock
    BOOST_REQUIRE(wallet->Unlock(passphrase));
    BOOST_REQUIRE(!wallet->IsLocked());

    // Lock the wallet
    BOOST_REQUIRE(wallet->Lock());
    BOOST_REQUIRE(wallet->IsLocked());
}

BOOST_AUTO_TEST_CASE(unencrypted_wallet_is_unlocked)
{
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    // Create an unencrypted wallet
    options.require_create = true;
    options.create_passphrase = SecureString{};
    std::shared_ptr<CWallet> wallet = CreateWallet(context, "unencrypted_wallet", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);
    BOOST_REQUIRE(!wallet->IsCrypted());
    BOOST_REQUIRE(!wallet->IsLocked());
}

BOOST_AUTO_TEST_CASE(unlock_survives_relock_cycle)
{
    WalletContext context;
    context.chain = m_node.chain.get();
    context.args = m_node.args;

    DatabaseOptions options;
    DatabaseStatus status;
    bilingual_str error;
    std::vector<bilingual_str> warnings;

    SecureString passphrase{"testpassphrase"};
    options.require_create = true;
    options.create_passphrase = passphrase;

    std::shared_ptr<CWallet> wallet = CreateWallet(context, "cycle_wallet", /*load_on_start=*/false, options, status, error, warnings);
    BOOST_REQUIRE(wallet != nullptr);

    // Unlock
    BOOST_REQUIRE(wallet->Unlock(passphrase));
    BOOST_REQUIRE(!wallet->IsLocked());

    // Lock
    BOOST_REQUIRE(wallet->Lock());
    BOOST_REQUIRE(wallet->IsLocked());

    // Unlock again
    BOOST_REQUIRE(wallet->Unlock(passphrase));
    BOOST_REQUIRE(!wallet->IsLocked());

    wallet->Lock();
}

BOOST_AUTO_TEST_SUITE_END()
