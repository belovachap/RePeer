// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// Tests for the CVE-2025-46598 mitigation ported from NodePeer commit
// 879edcdb: the per-input sighash midstate cache and
// SpendsNonAnchorWitnessProg.

#include <coins.h>
#include <consensus/amount.h>
#include <hash.h>
#include <policy/policy.h>
#include <primitives/transaction.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <script/standard.h>
#include <uint256.h>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <iterator>
#include <random>
#include <vector>

namespace {

using Rng = std::mt19937_64;

CScript RandomScript(Rng& rng)
{
    static const opcodetype oplist[] = {OP_FALSE, OP_1, OP_2, OP_3, OP_CHECKSIG,
                                        OP_IF, OP_VERIF, OP_RETURN, OP_CODESEPARATOR};
    CScript script;
    const int ops = static_cast<int>(rng() % 10);
    for (int i = 0; i < ops; ++i) {
        script << oplist[rng() % std::size(oplist)];
    }
    return script;
}

uint256 RandomHash(Rng& rng)
{
    uint256 hash;
    for (unsigned char* p = hash.begin(); p != hash.end(); ++p) {
        *p = static_cast<unsigned char>(rng());
    }
    return hash;
}

CMutableTransaction RandomTransaction(Rng& rng, bool single)
{
    CMutableTransaction tx;
    // peercoin: nTime is only hashed for nVersion < 3, so cover both sides.
    static const int32_t versions[] = {1, 2, 3, 4};
    tx.nVersion = (rng() & 1) ? versions[rng() % std::size(versions)]
                              : static_cast<int32_t>(rng());
    tx.nTime = static_cast<uint32_t>(rng());
    tx.nLockTime = (rng() & 1) ? static_cast<uint32_t>(rng()) : 0;
    const int ins = 1 + static_cast<int>(rng() % 4);
    const int outs = single ? ins : 1 + static_cast<int>(rng() % 4);
    for (int i = 0; i < ins; ++i) {
        CTxIn txin;
        txin.prevout.hash = RandomHash(rng);
        txin.prevout.n = static_cast<uint32_t>(rng() % 4);
        txin.scriptSig = RandomScript(rng);
        txin.nSequence = (rng() & 1) ? static_cast<uint32_t>(rng()) : CTxIn::SEQUENCE_FINAL;
        tx.vin.push_back(txin);
    }
    for (int i = 0; i < outs; ++i) {
        CTxOut txout;
        txout.nValue = static_cast<CAmount>(rng() % 1000000000);
        txout.scriptPubKey = RandomScript(rng);
        tx.vout.push_back(txout);
    }
    return tx;
}

int RandomHashType(Rng& rng)
{
    switch (rng() % 4) {
    case 0:
        return static_cast<int>(rng() & 0xff);
    case 1:
        return static_cast<int>(static_cast<uint32_t>(rng()));
    default: {
        int type = 1 + static_cast<int>(rng() % 3); // ALL, NONE, SINGLE
        if (rng() & 1) type |= SIGHASH_ANYONECANPAY;
        // These bits do not select a cache slot. They must still change the
        // hash, because the hash type is appended after the cached midstate.
        if (rng() & 1) type |= SIGHASH_ANYPREVOUT;
        if (rng() & 1) type |= 0x20;
        return type;
    }
    }
}

} // namespace

BOOST_AUTO_TEST_SUITE(cve_2025_46598_tests)

BOOST_AUTO_TEST_CASE(sighash_caching)
{
    // Hashes computed through a SigHashCache must equal uncached hashes.
    Rng rng{46598};
    uint64_t cache_hits = 0;

    for (int i = 0; i < 1000; ++i) {
        const bool single = rng() & 1;
        const CTransaction tx{RandomTransaction(rng, single)};
        const unsigned int in_index = static_cast<unsigned int>(rng() % tx.vin.size());
        const CAmount amount = static_cast<CAmount>(rng() % 1000000000);
        // One input never mixes sigversions, so fix it per cache.
        const SigVersion sigversion = (rng() & 1) ? SigVersion::BASE : SigVersion::WITNESS_V0;

        // Alternate between a few scripts to get both hits and misses.
        CScript scripts[3];
        for (auto& script : scripts) script = RandomScript(rng);

        SigHashCache cache;
        for (int j = 0; j < 50; ++j) {
            const CScript& script_code = scripts[rng() % 3];
            const int hash_type = RandomHashType(rng);

            HashWriter probe{};
            if (cache.Load(hash_type, script_code, probe)) ++cache_hits;

            const uint256 expected = SignatureHash(script_code, tx, in_index, hash_type, amount, sigversion, nullptr, nullptr);
            const uint256 got = SignatureHash(script_code, tx, in_index, hash_type, amount, sigversion, nullptr, &cache);
            BOOST_CHECK(expected == got);

            const bool single_out_of_range = sigversion == SigVersion::BASE &&
                                             (hash_type & 0x1f) == SIGHASH_SINGLE &&
                                             in_index >= tx.vout.size();
            if (single_out_of_range) {
                // Returned before the cache is consulted or filled.
                BOOST_CHECK(got == uint256::ONE);
            } else {
                BOOST_CHECK(cache.Load(hash_type, script_code, probe));
            }
        }
    }

    // Make sure the cached path was really exercised.
    BOOST_CHECK(cache_hits > 1000);
}

BOOST_AUTO_TEST_CASE(spends_witness_prog)
{
    CCoinsView coins_dummy;
    CCoinsViewCache coins(&coins_dummy);
    uint32_t counter = 0;

    // Create a coin paying to spk; return a tx spending it with script_sig.
    const auto spend = [&](const CScript& spk, const CScript& script_sig) {
        CMutableTransaction tx_create;
        tx_create.nLockTime = counter++; // keep every creating txid unique
        tx_create.vout.emplace_back(COIN, spk);
        AddCoins(coins, CTransaction{tx_create}, 0, false, false);
        CMutableTransaction tx_spend;
        tx_spend.vin.emplace_back(tx_create.GetHash(), 0, script_sig);
        return CTransaction{tx_spend};
    };
    const auto push = [](const CScript& script) {
        return CScript() << std::vector<unsigned char>(script.begin(), script.end());
    };
    const auto p2sh = [](const CScript& redeem) {
        return GetScriptForDestination(ScriptHash(redeem));
    };

    const std::vector<unsigned char> hash20(20, 0x42);
    const std::vector<unsigned char> hash32(32, 0x42);
    const CScript p2pkh = CScript() << OP_DUP << OP_HASH160 << hash20 << OP_EQUALVERIFY << OP_CHECKSIG;
    const CScript p2wpkh = CScript() << OP_0 << hash20;
    const CScript p2wsh = CScript() << OP_0 << hash32;
    const CScript p2tr = CScript() << OP_1 << hash32;
    const CScript future_witness = CScript() << OP_16 << std::vector<unsigned char>(2, 0x42);

    // Legacy outputs are not witness programs.
    BOOST_CHECK(!SpendsNonAnchorWitnessProg(spend(p2pkh, CScript()), coins));
    BOOST_CHECK(!SpendsNonAnchorWitnessProg(spend(p2sh(p2pkh), push(p2pkh)), coins));

    // Native witness programs are detected, including undefined versions.
    BOOST_CHECK(SpendsNonAnchorWitnessProg(spend(p2wpkh, CScript()), coins));
    BOOST_CHECK(SpendsNonAnchorWitnessProg(spend(p2wsh, CScript()), coins));
    BOOST_CHECK(SpendsNonAnchorWitnessProg(spend(p2tr, CScript()), coins));
    BOOST_CHECK(SpendsNonAnchorWitnessProg(spend(future_witness, CScript()), coins));

    // P2SH-wrapped witness programs are detected through the scriptSig.
    BOOST_CHECK(SpendsNonAnchorWitnessProg(spend(p2sh(p2wpkh), push(p2wpkh)), coins));
    BOOST_CHECK(SpendsNonAnchorWitnessProg(spend(p2sh(p2wsh), push(p2wsh)), coins));

    // A P2SH spend whose scriptSig is empty or fails to evaluate is not
    // reported: it is invalid regardless of any witness.
    BOOST_CHECK(!SpendsNonAnchorWitnessProg(spend(p2sh(p2wpkh), CScript()), coins));
    BOOST_CHECK(!SpendsNonAnchorWitnessProg(spend(p2sh(p2wpkh), CScript() << OP_RETURN), coins));

    // One witness input among legacy inputs is enough.
    {
        const CTransaction legacy{spend(p2pkh, CScript())};
        const CTransaction witness{spend(p2wpkh, CScript())};
        CMutableTransaction mixed;
        mixed.vin.push_back(legacy.vin[0]);
        mixed.vin.push_back(witness.vin[0]);
        BOOST_CHECK(SpendsNonAnchorWitnessProg(CTransaction{mixed}, coins));
    }

    // Coinbases never spend a witness program.
    {
        CMutableTransaction coinbase;
        coinbase.vin.emplace_back();
        BOOST_CHECK(!SpendsNonAnchorWitnessProg(CTransaction{coinbase}, coins));
    }
}

BOOST_AUTO_TEST_SUITE_END()
