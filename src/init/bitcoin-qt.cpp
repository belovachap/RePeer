// Copyright (c) 2021-2022 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <interfaces/chain.h>
#include <interfaces/init.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <node/context.h>
#include <node/miner.h>
#include <util/check.h>
#include <util/system.h>
#include <walletinitinterface.h>
#include <wallet/wallet.h>

#include <memory>

namespace init {
namespace {
class BitcoinQtInit : public interfaces::Init
{
public:
    BitcoinQtInit()
    {
        m_node.args = &gArgs;
        m_node.init = this;
    }
    std::unique_ptr<interfaces::Node> makeNode() override { return interfaces::MakeNode(m_node); }
    std::unique_ptr<interfaces::Chain> makeChain() override { return interfaces::MakeChain(m_node); }
    void addWalletOptions(ArgsManager& argsman) override
    {
        g_wallet_init_interface.AddWalletOptions(argsman);
    }
    bool walletParameterInteraction() override
    {
        return g_wallet_init_interface.ParameterInteraction();
    }
    void constructWallet(node::NodeContext& node) override
    {
        g_wallet_init_interface.Construct(node);
    }
    void startMining(node::NodeContext& node) override
    {
        node::StartMining(node);
    }
    void stopMining() override
    {
        node::StopMining();
    }
    void stopAllMinting() override
    {
        if (!m_node.wallet_loader) return;
        auto* context = m_node.wallet_loader->context();
        if (!context) return;
        LOCK(context->wallets_mutex);
        for (const auto& wallet : context->wallets) {
            wallet->m_should_stop_minting = true;
            node::StopMintStake(wallet->GetName());
        }
    }
    node::NodeContext m_node;
};
} // namespace
} // namespace init

namespace interfaces {
std::unique_ptr<Init> MakeGuiInit(int argc, char* argv[])
{
    return std::make_unique<init::BitcoinQtInit>();
}
} // namespace interfaces
