#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <boost/asio/post.hpp>
#include "testutil/genius_node_test_access.hpp"
#include <boost/dll.hpp>
#include <boost/json.hpp>
#include <gtest/gtest.h>
#include <ipfs_pubsub/gossip_pubsub_topic.hpp>
#include <libp2p/multi/multiaddress.hpp>
#include <libp2p/peer/peer_id.hpp>

#include "account/GeniusAccount.hpp"
#include "account/GeniusNode.hpp"
#include "testutil/local_trust_setup.hpp"
#include "blockchain/Blockchain.hpp"
#include "local_secure_storage/impl/MemorySecureStorage.hpp"
#include "testutil/remove_all.hpp"
#include "testutil/wait_condition.hpp"

namespace sgns
{
    namespace
    {
        std::string UnreachableAddress( const libp2p::peer::PeerId &id )
        {
            return "/ip4/127.0.0.1/tcp/1/p2p/" + id.toBase58();
        }

        /**
         * @brief Queries connectedness on the pubsub io thread that owns the host.
         *
         * libp2p's ConnectionManagerImpl guards its connection table with nothing
         * at all — it assumes single-threaded access on the host's io_context.
         * Polling Host::connectedness() from the test thread while the pubsub
         * thread tears connections down walks a mutating unordered_set and
         * segfaults on a torn shared_ptr. Post the query onto the owning context
         * instead of reading the table from here.
         */
        libp2p::Host::Connectedness ConnectednessOnHostThread( const std::shared_ptr<GeniusNode>   &node,
                                                               const libp2p::peer::PeerInfo &peer )
        {
            auto pubsub = node->GetPubSub();
            if ( !pubsub )
            {
                return libp2p::Host::Connectedness::NOT_CONNECTED;
            }
            auto host = pubsub->GetHost();
            if ( !host )
            {
                return libp2p::Host::Connectedness::NOT_CONNECTED;
            }
            auto context = pubsub->GetAsioContext();
            if ( !context || context->stopped() || context->get_executor().running_in_this_thread() )
            {
                return host->connectedness( peer );
            }

            auto promise = std::make_shared<std::promise<libp2p::Host::Connectedness>>();
            auto future  = promise->get_future();
            boost::asio::post( *context,
                               [host, peer, promise]() { promise->set_value( host->connectedness( peer ) ); } );
            if ( future.wait_for( std::chrono::seconds( 5 ) ) != std::future_status::ready )
            {
                return libp2p::Host::Connectedness::NOT_CONNECTED;
            }
            return future.get();
        }
    } // namespace

    class GeniusNodeBootstrapReconnectTest : public ::testing::Test
    {
    protected:
        static constexpr std::string_view FULL_NODE_PRIVATE_KEY =
            "9389e5f08c01e791dc436abab7a61a502515ddc7f91cb09f10289e147c651780";
        /**
         * @brief Fixed PubSub port for the bootstrap full node.
         *
         * The client is configured with the bootstrap multiaddress BEFORE the bootstrap
         * exists, so the port has to be known up front and has to survive the
         * destroy/recreate cycle in the test body. It must NOT come from the OS ephemeral
         * pool, and every other node test draws from it (port_seed=0), while libp2p's
         * listener sets SO_REUSEPORT unconditionally, so re-binding a port another
         * live process already holds SUCCEEDS silently and the kernel then splits inbound
         * SYNs between the two listeners by 4-tuple hash.
         */
        static constexpr unsigned int kBootstrapPubsubPort = 21000u;

        static constexpr std::string_view CLIENT_PRIVATE_KEY =
            "19c2f2db8e7cb27e5438093cf377d27888ddd4b257827baddd0418eefacedd02";

        void SetUp() override
        {
            GeniusAccount::SetSecureStorageFactory(
                []( const std::string &identifier ) -> std::shared_ptr<ISecureStorage>
                { return std::make_shared<MemorySecureStorage>( identifier ); } );

            const auto binary_path       = boost::dll::program_location().parent_path().string();
            full_config_.BaseWritePath   = binary_path + "/bootstrap_reconnect_full/";
            client_config_.BaseWritePath = binary_path + "/bootstrap_reconnect_client/";

            test::removeAllWithRetry( full_config_.BaseWritePath );
            test::removeAllWithRetry( client_config_.BaseWritePath );

            // WriteNetworkConfig can only emit port_seed, and a seed still resolves into the
            // ephemeral pool.
            std::filesystem::create_directories( full_config_.BaseWritePath );
            {
                std::ofstream config( full_config_.BaseWritePath + "network_config.json" );
                ASSERT_TRUE( config.good() );
                config << R"({ "pubsub_port": ")" << kBootstrapPubsubPort
                       << R"(", "auto_dht": false, "upnp_enabled": false })";
            }
            sgns::test::WriteLocalTrustSgnsConfig( full_config_.BaseWritePath,
                                                   "Full",
                                                   /*is_processor=*/false,
                                                   /*rpc_catchup=*/false,
                                                   std::string( FULL_NODE_PRIVATE_KEY ) );
            {
                std::ofstream config( full_config_.BaseWritePath + "bridge_chains_config.json" );
                ASSERT_TRUE( config.good() );
                config << "{}";
            }

            ASSERT_NO_FATAL_FAILURE( StartBootstrap() );

            // The node must still be booted once here: the PeerId inside bootstrap_address_
            // comes from the randomly generated, per-directory pubs_processor keypair, so it
            // can only be learned from a live node. That key file is not deleted before the
            // node is recreated, so the identity -- and now the port -- are stable.
            bootstrap_address_ = full_node_->GetPubSub()->GetInterfaceAddress();
            ASSERT_FALSE( bootstrap_address_.empty() );
            ASSERT_NE( bootstrap_address_.find( "/tcp/" ), std::string::npos );
            // Fails loudly if the pubsub_port override ever regresses and the node silently
            // falls back to an ephemeral port, which is what made this test flaky.
            ASSERT_EQ( full_node_->GetPubsubPort(), kBootstrapPubsubPort );
            auto multiaddress_result = libp2p::multi::Multiaddress::create( bootstrap_address_ );
            ASSERT_TRUE( multiaddress_result.has_value() );
            auto multiaddress = std::move( multiaddress_result.value() );

            auto peer_id_text = multiaddress.getPeerId();
            ASSERT_TRUE( peer_id_text.has_value() );
            auto peer_id_result = libp2p::peer::PeerId::fromBase58( peer_id_text.value() );
            ASSERT_TRUE( peer_id_result.has_value() );
            bootstrap_peer_ = libp2p::peer::PeerInfo{ peer_id_result.value(), { multiaddress } };
        }

        void StopBootstrap()
        {
            // Stop synchronously before destruction: a delayed-teardown zombie keeps the
            // listener on port 21000 alive past reset(), the client then connects to the
            // dying node (breaking the offline precondition) and the recreated full node
            // cannot retake the port (never reaches READY). Same pattern as 2fc30a78e.
            sgns::GeniusNodeTestAccess::StopNode( full_node_ );
            full_node_.reset();
        }

        void StartBootstrap()
        {
            full_node_ = GeniusNode::New( full_config_, FromPrivateKey{ std::string( FULL_NODE_PRIVATE_KEY ) } );
            ASSERT_TRUE( full_node_ );
            Blockchain::SetAuthorizedFullNodeAddress( full_node_->GetAddress() );

            ASSERT_NO_FATAL_FAILURE( sgns::test::MakeNodeReadyWithLocalTrust( full_node_ ) );
        }

        void CreateClient( unsigned                  reconnect_delay_sec,
                           const boost::json::array &fullnodes,
                           const boost::json::array &peers = {} )
        {
            std::filesystem::create_directories( client_config_.BaseWritePath );
            {
                std::ofstream config( client_config_.BaseWritePath + "bridge_chains_config.json" );
                ASSERT_TRUE( config.good() );
                config << "{}";
            }
            {
                const std::string client_self =
                    sgns::test::TrustAddressFromPrivateKey( client_config_.BaseWritePath, std::string( CLIENT_PRIVATE_KEY ) );
                std::ofstream config( client_config_.BaseWritePath + "sgns_config.json" );
                ASSERT_TRUE( config.good() );
                config << "{ \"node_type\": \"Light\", \"is_processor\": false, \"bootstrap_fullnodes\": "
                       << fullnodes << ", \"trusted_peers\": [\"" << client_self
                       << "\"], \"bootstrapper_node\": \"" << client_self
                       << "\", \"trusted_peer_quorum_threshold\": 1, \"burn_config_quorum_threshold\": 1 }";
            }
            {
                std::ofstream config( client_config_.BaseWritePath + "network_config.json" );
                ASSERT_TRUE( config.good() );
                const auto interval = peers.empty() ? 1 : 60;
                config << "{ \"port_seed\": 0, \"auto_dht\": false, \"upnp_enabled\": false, "
                       << "\"bootstrap_addresses\": " << peers << ", "
                       << "\"bootstrap_reconnect_base_delay_sec\": " << reconnect_delay_sec << ", "
                       << "\"bootstrap_reconnect_max_delay_sec\": " << reconnect_delay_sec << ", "
                       << "\"bootstrap_health_check_interval_sec\": " << interval << ", "
                       << "\"bootstrap_health_check_disconnected_interval_sec\": " << interval << " }";
            }

            client_node_ = GeniusNode::New( client_config_, FromPrivateKey{ std::string( CLIENT_PRIVATE_KEY ) } );
            ASSERT_TRUE( client_node_ );
        }

        void StartClient( unsigned reconnect_delay_sec )
        {
            StopBootstrap();
            ASSERT_NO_FATAL_FAILURE( CreateClient( reconnect_delay_sec, { bootstrap_address_ } ) );
            ASSERT_NO_FATAL_FAILURE( sgns::test::assertWaitForCondition(
                [&]() { return GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ) != 0u; },
                std::chrono::seconds( 20 ),
                "initial bootstrap dial did not fail" ) );
        }

        void WaitForHealthCheckReconnect()
        {
            // The initial dial's retry cannot run within the three-second test window.
            ASSERT_NO_FATAL_FAILURE( StartClient( 60 ) );
            const auto attempt = GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ );
            GeniusNodeTestAccess::PerformHealthCheck( client_node_ );
            ASSERT_EQ( GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ), attempt );
            GeniusNodeTestAccess::ClearBootstrapReconnectAttempts( client_node_ );
            ASSERT_NO_FATAL_FAILURE( sgns::test::assertWaitForCondition(
                [&]()
                {
                    GeniusNodeTestAccess::StartBootstrapHealthCheck( client_node_ );
                    return GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ) != 0;
                },
                std::chrono::seconds( 3 ),
                "pending health check did not schedule a bootstrap reconnect",
                nullptr,
                std::chrono::milliseconds( 100 ) ) );
        }

        void WaitForBootstrapConnection()
        {
            ASSERT_NO_FATAL_FAILURE( sgns::test::assertWaitForCondition(
                [&]()
                {
                    return ConnectednessOnHostThread( client_node_, *bootstrap_peer_ ) ==
                               libp2p::Host::Connectedness::CONNECTED &&
                           GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ) == 0u;
                },
                std::chrono::seconds( 20 ),
                "client did not connect to its configured bootstrap" ) );
        }

        void WaitForBootstrapGossip()
        {
            ipfs_pubsub::GossipPubSubTopic client( client_node_->GetPubSub(), "bootstrap-reconnect" );
            ipfs_pubsub::GossipPubSubTopic bootstrap( full_node_->GetPubSub(), "bootstrap-reconnect" );
            client.Subscribe( []( const auto & ) {}, true );
            bootstrap.Subscribe( []( const auto & ) {}, true );
            ASSERT_NO_FATAL_FAILURE( test::assertWaitForCondition(
                [&]()
                {
                    const auto peers = client.getAllPeers();
                    return std::find( peers.begin(), peers.end(), bootstrap_peer_->id ) != peers.end();
                },
                std::chrono::seconds( 20 ),
                "late bootstrap did not join the gossip topic" ) );
        }

        void TearDown() override
        {
            if ( client_node_ )
            {
                sgns::GeniusNodeTestAccess::StopNode( client_node_ );
            }
            if ( full_node_ )
            {
                sgns::GeniusNodeTestAccess::StopNode( full_node_ );
            }
            client_node_.reset();
            full_node_.reset();
        }

        DevConfig                   full_config_   = { "0xcafe", "0.35", "1.0", TokenID::FromBytes( { 0x00 } ), {} };
        DevConfig                   client_config_ = { "0xcafe", "0.35", "1.0", TokenID::FromBytes( { 0x00 } ), {} };
        std::shared_ptr<GeniusNode>           full_node_;
        std::shared_ptr<GeniusNode>           client_node_;
        std::string                           bootstrap_address_;
        std::optional<libp2p::peer::PeerInfo> bootstrap_peer_;
    };

    TEST_F( GeniusNodeBootstrapReconnectTest, RepeatedStartsDoNotPostponePendingHealthCheck )
    {
        ASSERT_NO_FATAL_FAILURE( WaitForHealthCheckReconnect() );
        ASSERT_NE( GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ), 0u );
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, RepeatedHealthChecksKeepOnePendingReconnect )
    {
        ASSERT_NO_FATAL_FAILURE( WaitForHealthCheckReconnect() );
        const auto attempt = GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ );
        for ( int i = 0; i < 5; ++i )
        {
            GeniusNodeTestAccess::PerformHealthCheck( client_node_ );
            ASSERT_EQ( GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ), attempt );
        }
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, InitialDialUsesSecondAddressForSameBootstrap )
    {
        const auto dead = UnreachableAddress( bootstrap_peer_->id );
        ASSERT_NO_FATAL_FAILURE( CreateClient( 60, { dead, bootstrap_address_ } ) );
        ASSERT_NO_FATAL_FAILURE( WaitForBootstrapConnection() );
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, AddPeerUsesNewAddressForConfiguredBootstrap )
    {
        ASSERT_NO_FATAL_FAILURE( CreateClient( 60, {}, { UnreachableAddress( bootstrap_peer_->id ) } ) );
        client_node_->AddPeer( bootstrap_address_ );
        ASSERT_NO_FATAL_FAILURE( WaitForBootstrapConnection() );
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, AddPeerDialsNewAddressWhileBootstrapRetryIsPending )
    {
        ASSERT_NO_FATAL_FAILURE( CreateClient( 60, {}, { UnreachableAddress( bootstrap_peer_->id ) } ) );
        GeniusNodeTestAccess::PerformHealthCheck( client_node_ );
        // The retry of the configured (unreachable) address is due in 60s.
        const auto pending = GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ );
        ASSERT_EQ( pending, 1u );

        client_node_->AddPeer( bootstrap_address_ );
        ASSERT_NO_FATAL_FAILURE( test::assertWaitForCondition(
            [&]()
            {
                return ConnectednessOnHostThread( client_node_, *bootstrap_peer_ ) ==
                       libp2p::Host::Connectedness::CONNECTED;
            },
            std::chrono::seconds( 20 ),
            "AddPeer did not connect to the new bootstrap address while a retry was pending" ) );
        // The pending chain is untouched: still exactly one, same count.
        EXPECT_EQ( GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ), pending );
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, HealthCheckSkipsOwnPeerId )
    {
        ASSERT_NO_FATAL_FAILURE( CreateClient( 60, {} ) );
        const auto self = client_node_->GetPubSub()->GetHost()->getId();
        GeniusNodeTestAccess::StopNode( client_node_ );
        client_node_.reset();

        ASSERT_NO_FATAL_FAILURE( CreateClient( 60, {}, { UnreachableAddress( self ) } ) );
        ASSERT_EQ( client_node_->GetPubSub()->GetHost()->getId(), self );
        GeniusNodeTestAccess::PerformHealthCheck( client_node_ );
        EXPECT_EQ( GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ), 0u );
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, HealthCheckConnectsLateNetworkBootstrapPeer )
    {
        StopBootstrap();
        ASSERT_NO_FATAL_FAILURE( CreateClient( 1, {}, { bootstrap_address_ } ) );
        GeniusNodeTestAccess::PerformHealthCheck( client_node_ );
        ASSERT_NO_FATAL_FAILURE( test::assertWaitForCondition(
            [&]() { return GeniusNodeTestAccess::SoleBootstrapReconnectAttempt( client_node_ ) > 1u; },
            std::chrono::seconds( 20 ),
            "health check did not retry the offline bootstrap peer" ) );

        ASSERT_NO_FATAL_FAILURE( StartBootstrap() );
        ASSERT_NO_FATAL_FAILURE( WaitForBootstrapConnection() );
    }

    TEST_F( GeniusNodeBootstrapReconnectTest, ConnectsWhenConfiguredBootstrapStartsLateAndReconnectsAfterRestart )
    {
        ASSERT_NO_FATAL_FAILURE( StartClient( 1 ) );
        EXPECT_EQ( ConnectednessOnHostThread( client_node_, *bootstrap_peer_ ),
                   libp2p::Host::Connectedness::CAN_CONNECT );

        ASSERT_NO_FATAL_FAILURE( StartBootstrap() );
        ASSERT_NO_FATAL_FAILURE( sgns::test::MakeNodeReadyWithLocalTrust( client_node_ ) );
        ASSERT_NO_FATAL_FAILURE( WaitForBootstrapConnection() );
        ASSERT_NO_FATAL_FAILURE( WaitForBootstrapGossip() );

        // Plain reset here, NOT StopNode: the client must OBSERVE the bootstrap going
        // offline — StopNode's immediate shutdown does not propagate a disconnect the
        // peer's host registers within the wait window. The zombie dies naturally in
        // the ~20s offline window, freeing port 21000 for the restart below.
        full_node_.reset();

        ASSERT_NO_FATAL_FAILURE( sgns::test::assertWaitForCondition(
            [&]()
            {
                return ConnectednessOnHostThread( client_node_, *bootstrap_peer_ ) !=
                       libp2p::Host::Connectedness::CONNECTED;
            },
            std::chrono::seconds( 20 ),
            "client did not observe the configured bootstrap going offline" ) );

        ASSERT_NO_FATAL_FAILURE( StartBootstrap() );
        ASSERT_NO_FATAL_FAILURE( WaitForBootstrapConnection() );
    }
} // namespace sgns
