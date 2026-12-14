/**
 * @file       graphsync_dagsyncer_test.cpp
 * @brief      Logic-level unit suite for the GraphsyncDAGSyncer attribution
 *             carry (dagsync-reliability plan 01-01).
 *
 * Fixture recipe (D-07 unit half, pubsub_graphsync_test.cpp:93-139 form):
 * one GossipPubSub per fixture supplies the real libp2p host StartSync
 * requires (the unit half does NOT need the address-advertisement form -
 * that is fleet-only); an in-memory IpfsDatastore, the FakeGraphsync
 * double, and the ManualClock injected through the trailing SteadyClockFn
 * constructor parameter complete the seam. Undialability is constructed
 * via fabricated routes (D-08) - dead peer = fabricated PeerId/address.
 *
 * getNode runs synchronously on a worker thread while the test thread
 * scripts the fake (deliverBlock / failRequest / completeRequest) - the
 * scenario transitions themselves are deterministic, never real-network
 * waits; ASSERT_WAIT_FOR_CONDITION is used only for host startup.
 */

#include <chrono>
#include <gtest/gtest.h>

// Boost.Asio must come before anything that pulls <windows.h>
// (testutil/wait_condition.hpp -> color_support.hpp), or WinSock.h (v1)
// precedes WinSock2.h and boost/asio/detail/socket_types.hpp errors out -
// the same ordering discipline globaldb_erase_test.cpp applies.
#include <boost/asio/io_context.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "testutil/wait_condition.hpp"

#include <boost/optional.hpp>
#include <ipfs_lite/ipfs/impl/in_memory_datastore.hpp>
#include <ipfs_lite/ipld/impl/ipld_node_impl.hpp>
#include <ipfs_pubsub/gossip_pubsub.hpp>
#include <libp2p/log/configurator.hpp>
#include <libp2p/log/logger.hpp>
#include <libp2p/multi/multihash.hpp>

#include "crdt/graphsync_dagsyncer.hpp"
#include "blacklist_backoff_guard.hpp"
#include "fake_graphsync.hpp"
#include "manual_clock.hpp"

namespace
{
    std::string GetLoggingSystem( const std::string & )
    {
        std::string config = R"(
 # ----------------
 sinks:
   - name: console
     type: console
     color: true
 groups:
   - name: gossip_pubsub_test
     sink: console
     level: error
     children:
       - name: libp2p
       - name: Gossip
       - name: debug
 # ----------------
     )";
        return config;
    }

    /// Deterministic wait on a scenario predicate (5 ms poll); bounded so a
    /// scripted transition that never lands fails the test instead of
    /// hanging it.
    bool waitUntil( const std::function<bool()> &predicate, std::chrono::milliseconds timeout )
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while ( std::chrono::steady_clock::now() < deadline )
        {
            if ( predicate() )
            {
                return true;
            }
            std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
        }
        return predicate();
    }

    /// Fabricated PeerId (D-08): deterministic, never dialable, zero
    /// infrastructure.
    sgns::crdt::GraphsyncDAGSyncer::PeerId makePeerId( uint8_t seed )
    {
        std::vector<uint8_t> digest( 32, 0 );
        digest[0] = seed;
        auto hash = libp2p::multi::Multihash::create( libp2p::multi::HashType::sha256, digest );
        return libp2p::peer::PeerId::fromHash( hash.value() ).value();
    }

    /// Fabricated address list for the registry (the fake never dials, so
    /// any parseable multiaddress serves).
    std::vector<sgns::crdt::GraphsyncDAGSyncer::Multiaddress> makeAddresses( uint16_t port )
    {
        auto address =
            libp2p::multi::Multiaddress::create( "/ip4/10.11.12.13/tcp/" + std::to_string( port ) ).value();
        return { std::move( address ) };
    }

    /// Joins a worker thread on every exit path (including ASSERT
    /// fatalities) so a test body can never abandon a live getNode.
    class ThreadJoinGuard
    {
    public:
        explicit ThreadJoinGuard( std::thread thread ) : thread_( std::move( thread ) ) {}

        ~ThreadJoinGuard()
        {
            if ( thread_.joinable() )
            {
                thread_.join();
            }
        }

        ThreadJoinGuard( const ThreadJoinGuard & )            = delete;
        ThreadJoinGuard &operator=( const ThreadJoinGuard & ) = delete;

    private:
        std::thread thread_;
    };
} // namespace

namespace sgns::crdt
{
    class GraphsyncDAGSyncerTest : public ::testing::Test
    {
    protected:
        static void SetUpTestSuite()
        {
            auto logSystem = std::make_shared<soralog::LoggingSystem>( std::make_shared<soralog::ConfiguratorFromYAML>(
                // Original LibP2P logging config
                std::make_shared<libp2p::log::Configurator>(),
                // Additional logging config for application
                GetLoggingSystem( "" ) ) );
            auto result = logSystem->configure();

            libp2p::log::setLoggingSystem( logSystem );
            // NOTE: the enum is ERROR_ (soralog sidesteps the windows.h ERROR macro).
            libp2p::log::setLevelOfGroup( "gossip_pubsub_test", soralog::Level::ERROR_ );
            auto loggerDAGSyncer = sgns::base::createLogger( "GraphsyncDAGSyncer", "" );
            loggerDAGSyncer->set_level( spdlog::level::debug );
        }

        static void TearDownTestSuite() {}

        void SetUp() override
        {
            pubsub_ = std::make_shared<sgns::ipfs_pubsub::GossipPubSub>();
            auto start_future = pubsub_->Start( 0, {} );
            std::chrono::milliseconds startup_duration( 0 );
            ASSERT_WAIT_FOR_CONDITION(
                [&start_future]()
                {
                    return start_future.wait_for( std::chrono::milliseconds( 0 ) )
                        == std::future_status::ready;
                },
                std::chrono::milliseconds( 10000 ),
                "GossipPubSub host startup failed",
                &startup_duration );
            ASSERT_TRUE( !start_future.get() ) << "GossipPubSub Start returned an error";

            datastore_       = std::make_shared<ipfs_lite::ipfs::InMemoryDatastore>();
            fake_graphsync_  = std::make_shared<FakeGraphsync>();
            dag_syncer_      = std::make_shared<GraphsyncDAGSyncer>(
                datastore_, fake_graphsync_, pubsub_->GetHost(), clock_.toFn() );
            ASSERT_TRUE( dag_syncer_->StartSync() )
                << "StartSync must succeed with the fake graphsync and the real host";
        }

        void TearDown() override
        {
            // Stop the dagsyncer first so any stray wait loop exits before
            // the graphsync/host members it talks to go away.
            if ( dag_syncer_ )
            {
                dag_syncer_->Stop();
            }
            dag_syncer_.reset();
            fake_graphsync_.reset();
            if ( pubsub_ )
            {
                pubsub_->Stop();
            }
            pubsub_.reset();
        }

        /// @brief Leaf node helper - CID and raw bytes round-trip through
        ///        BlockReceivedCallback's createFromRawBytes path.
        std::shared_ptr<ipfs_lite::ipld::IPLDNode> makeLeafNode( const std::string &content )
        {
            return ipfs_lite::ipld::IPLDNodeImpl::createFromString( content );
        }

        ManualClock clock_;

        std::shared_ptr<sgns::ipfs_pubsub::GossipPubSub>         pubsub_;
        std::shared_ptr<ipfs_lite::ipfs::InMemoryDatastore>      datastore_;
        std::shared_ptr<FakeGraphsync>                           fake_graphsync_;
        std::shared_ptr<GraphsyncDAGSyncer>                      dag_syncer_;
    };

    // Tracer (plan 01-01 Task 1): armed request -> served block -> credit on
    // the serving peer. Under failover the dead route entry must never gain
    // fabricated ever_connected (ATTR-01/ATTR-02, SC#2) and the live peer
    // must accumulate the verification counters atomically with the credit
    // (P12/OBS-01).
    TEST_F( GraphsyncDAGSyncerTest, FailoverCreditLivePeerServed )
    {
        auto       node = makeLeafNode( "failover-payload" );
        const auto cid  = node->getCID();

        const auto dead_peer_id = makePeerId( 0xA1 );
        const auto live_peer_id = makePeerId( 0xB2 );
        dag_syncer_->AddRoute( cid, dead_peer_id, makeAddresses( 4401 ) );
        dag_syncer_->AddRoute( cid, live_peer_id, makeAddresses( 4402 ) );

        std::atomic<bool>                    get_node_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> get_node_result;

        ThreadJoinGuard join_guard( std::thread( [&]()
                                                 {
                                                     get_node_result = dag_syncer_->getNode( cid );
                                                     get_node_done   = true;
                                                 } ) );

        // Dead peer A is attempted first: its request fails with a
        // connection-class status so the blacklist path runs.
        ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                std::chrono::milliseconds( 5000 ) ) )
            << "dead peer request never issued";
        ASSERT_EQ( fake_graphsync_->requestLog().front().first.toBase58(), dead_peer_id.toBase58() );
        fake_graphsync_->failRequest( cid, FakeGraphsync::ResponseStatusCode::RS_CANNOT_CONNECT );

        // Failover reaches the live peer; its delivered block credits B -
        // the arming peer - not the route-list first entry (the dead peer).
        ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 2; },
                                std::chrono::milliseconds( 5000 ) ) )
            << "live peer request never issued";
        ASSERT_EQ( fake_graphsync_->requestLog().at( 1 ).first.toBase58(), live_peer_id.toBase58() );
        fake_graphsync_->deliverBlock( cid, node->serialize() );
        fake_graphsync_->completeRequest( cid );

        ASSERT_TRUE( waitUntil( [&]() { return get_node_done.load(); }, std::chrono::milliseconds( 5000 ) ) )
            << "getNode never returned";
        ASSERT_TRUE( get_node_result.has_value() && get_node_result.value().has_value() )
            << "getNode should return the fetched node";

        const auto request_log = fake_graphsync_->requestLog();
        ASSERT_EQ( request_log.size(), 2 );
        // A attempted before B (the route order the failover walked).
        EXPECT_EQ( request_log.front().first.toBase58(), dead_peer_id.toBase58() );
        EXPECT_EQ( request_log.back().first.toBase58(), live_peer_id.toBase58() );

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        // The registry assigns keys in AddRoute order: dead peer key 0, live
        // peer key 1 (peer_stats_ is keyed by the same registry PeerKey).
        const auto &dead_stats = stats.at( 0 );
        const auto &live_stats = stats.at( 1 );
        EXPECT_GE( dead_stats.dial_failures, 1 );
        EXPECT_EQ( dead_stats.blocks_served, 0 );
        EXPECT_EQ( live_stats.dial_attempts, 1 );
        EXPECT_EQ( live_stats.blocks_served, 1 );

        // The exact miscredit the old route-guess produced is now
        // impossible: the dead peer never gains ever_connected.
        const auto dead_snapshot = dag_syncer_->GetBlacklistSnapshot( dead_peer_id );
        EXPECT_GE( dead_snapshot.failures, 1 );
        EXPECT_FALSE( dead_snapshot.ever_connected );
    }
} // namespace sgns::crdt
