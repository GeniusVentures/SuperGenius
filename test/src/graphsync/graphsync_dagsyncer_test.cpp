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

#include <algorithm>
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

        /// @brief Parent node with two named link children (ATTR-03 child
        ///        routes): addChild invalidates the cached IPLDBlock, so
        ///        getCID()/serialize() reflect content+links afterwards -
        ///        the exact node shape BlockReceivedCallback's
        ///        TraverseCIDsLinks walks.
        std::shared_ptr<ipfs_lite::ipld::IPLDNode> makeNodeWithLinks(
            std::shared_ptr<ipfs_lite::ipld::IPLDNode> &out_child_a,
            std::shared_ptr<ipfs_lite::ipld::IPLDNode> &out_child_b )
        {
            out_child_a = makeLeafNode( "link-child-a" );
            out_child_b = makeLeafNode( "link-child-b" );
            auto parent       = makeLeafNode( "link-parent" );
            auto parent_impl  = std::static_pointer_cast<ipfs_lite::ipld::IPLDNodeImpl>( parent );
            (void) parent_impl->addChild( "child_a", out_child_a );
            (void) parent_impl->addChild( "child_b", out_child_b );
            return parent;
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

    // D-01/D-02/D-03: a request the vendored layer REJECTS was never tried.
    // Three rejection shapes, none of which may blame the target peer:
    // (1) the pre-check observes the one-in-flight guard IN_PROGRESS;
    // (2) makeRequest is rejected outright (RS_REJECTED_LOCALLY via the
    //     async notify, request never tracked -> wait-loop state-miss);
    // (3) the rejection notify arrives MID-wait while the tracked state is
    //     still IN_PROGRESS (e.g. stop()-driven cancellation leaves the
    //     tracked entry behind).
    // All three fail fast with Error::IN_FLIGHT_BLOCKED, increment the
    // in-flight-blocked counter, and leave no blacklist entry and no
    // CID-failure suppression for the target peer.
    TEST_F( GraphsyncDAGSyncerTest, InFlightBlockedFailsFastWithoutBlame )
    {
        // Wait for N makeRequest calls for one specific CID: the global
        // log size is unusable across multi-part scenarios (earlier parts'
        // retry requests already occupy it).
        auto countRequestsFor = [&]( const CID &wanted )
        {
            size_t count = 0;
            for ( const auto &request : fake_graphsync_->requestLog() )
            {
                if ( request.second == wanted )
                {
                    ++count;
                }
            }
            return count;
        };

        const auto node  = makeLeafNode( "inflight-payload" );
        const auto cid   = node->getCID();
        const auto peerA = makePeerId( 0xE5 );
        dag_syncer_->AddRoute( cid, peerA, makeAddresses( 4403 ) );

        // ---- (1) pre-check: scripted IN_PROGRESS blocks before any dial ----
        fake_graphsync_->setRequestState( cid, FakeGraphsync::RequestState::IN_PROGRESS );
        const auto blocked = dag_syncer_->getNode( cid );
        ASSERT_TRUE( blocked.has_failure() );
        EXPECT_TRUE( blocked.error() == GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED );
        // The peer was not tried: no request was ever issued for it.
        EXPECT_TRUE( fake_graphsync_->requestLog().empty() );
        // No blame: default blacklist state, counter at 1.
        const auto snapshot_a = dag_syncer_->GetBlacklistSnapshot( peerA );
        EXPECT_EQ( snapshot_a.failures, 0 );
        EXPECT_FALSE( snapshot_a.ever_connected );
        EXPECT_EQ( dag_syncer_->GetSkipReasonCounters().in_flight_blocked, 1 );

        // The blocked attempt left no CID-failure suppression: once the
        // in-flight state clears, the peer is attempted again.
        fake_graphsync_->silentCleanup( cid );
        std::atomic<bool>                    retry_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> retry_result;
        {
            ThreadJoinGuard retry_guard( std::thread( [&]()
                                                      {
                                                          retry_result = dag_syncer_->getNode( cid );
                                                          retry_done   = true;
                                                      } ) );
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "peer skipped after an in-flight-blocked attempt - CID-failure suppression leaked";
            ASSERT_EQ( fake_graphsync_->requestLog().front().first.toBase58(), peerA.toBase58() );
            fake_graphsync_->deliverBlock( cid, node->serialize() );
            fake_graphsync_->completeRequest( cid );
            ASSERT_TRUE( waitUntil( [&]() { return retry_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( retry_result.has_value() && retry_result.value().has_value() );

        // ---- (2) makeRequest rejected outright (one-in-flight guard) ----
        const auto node2 = makeLeafNode( "inflight-rejected-payload" );
        const auto cid2  = node2->getCID();
        const auto peerC = makePeerId( 0xE6 );
        dag_syncer_->AddRoute( cid2, peerC, makeAddresses( 4404 ) );

        fake_graphsync_->setRejectNext();
        const auto rejected = dag_syncer_->getNode( cid2 );
        ASSERT_TRUE( rejected.has_failure() );
        // A vendored rejection is an immediate terminal for THIS attempt,
        // distinct from budget expiry (D-02) - never ROUTE_NOT_FOUND.
        EXPECT_TRUE( rejected.error() == GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED )
            << "rejected request blamed/failed over instead of failing fast: "
            << rejected.error().message();
        EXPECT_EQ( dag_syncer_->GetSkipReasonCounters().in_flight_blocked, 2 );
        // No blacklist entry and no CID-failure record for the never-dialed peer.
        const auto snapshot_c = dag_syncer_->GetBlacklistSnapshot( peerC );
        EXPECT_EQ( snapshot_c.failures, 0 );
        EXPECT_FALSE( snapshot_c.ever_connected );

        // The rejected peer remains dialable immediately (no suppression):
        // the next attempt issues a real request to it.
        std::atomic<bool>                    retry2_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> retry2_result;
        {
            ThreadJoinGuard retry2_guard( std::thread( [&]()
                                                       {
                                                           retry2_result = dag_syncer_->getNode( cid2 );
                                                           retry2_done   = true;
                                                       } ) );
            ASSERT_TRUE( waitUntil(
                [&]() { return countRequestsFor( cid2 ) >= 2; },
                std::chrono::milliseconds( 5000 ) ) )
                << "rejected peer was skipped on retry - blame leaked from the rejection path";
            const auto cid2_requests = fake_graphsync_->requestLog();
            ASSERT_EQ( cid2_requests.back().first.toBase58(), peerC.toBase58() );
            fake_graphsync_->deliverBlock( cid2, node2->serialize() );
            fake_graphsync_->completeRequest( cid2 );
            ASSERT_TRUE( waitUntil( [&]() { return retry2_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( retry2_result.has_value() && retry2_result.value().has_value() );

        // ---- (3) rejection notify observed MID-wait (tracked IN_PROGRESS) ----
        const auto node3 = makeLeafNode( "inflight-midwait-payload" );
        const auto cid3  = node3->getCID();
        const auto peerD = makePeerId( 0xE7 );
        dag_syncer_->AddRoute( cid3, peerD, makeAddresses( 4405 ) );

        std::atomic<bool>                    midwait_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> midwait_result;
        {
            ThreadJoinGuard midwait_guard( std::thread( [&]()
                                                        {
                                                            midwait_result = dag_syncer_->getNode( cid3 );
                                                            midwait_done   = true;
                                                        } ) );
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid3 ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            // The request is accepted and tracked IN_PROGRESS; the terminal
            // rejection notify now fires while the tracked entry lives -
            // the wait loop must observe the rejection and exit at once
            // (not spin to the 20 s budget).
            fake_graphsync_->failStaleRequest( cid3,
                                               FakeGraphsync::ResponseStatusCode::RS_REJECTED_LOCALLY );
            ASSERT_TRUE( waitUntil( [&]() { return midwait_done.load(); }, std::chrono::milliseconds( 5000 ) ) )
                << "mid-wait rejection did not fail fast (still waiting on IN_PROGRESS)";
        }
        ASSERT_TRUE( midwait_result.has_value() && midwait_result.value().has_failure() );
        EXPECT_TRUE( midwait_result.value().error() == GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED );
        EXPECT_EQ( dag_syncer_->GetSkipReasonCounters().in_flight_blocked, 3 );
        const auto snapshot_d = dag_syncer_->GetBlacklistSnapshot( peerD );
        EXPECT_EQ( snapshot_d.failures, 0 );
        EXPECT_FALSE( snapshot_d.ever_connected );
    }

    // VEND-02: a block arriving with no attribution context is stored
    // WITHOUT credit, WITHOUT route mutation, and WITHOUT any stats event
    // (T-01-01: unsolicited blocks cannot farm connection credit).
    TEST_F( GraphsyncDAGSyncerTest, UnsolicitedBlockStoredWithoutCredit )
    {
        std::shared_ptr<ipfs_lite::ipld::IPLDNode> child_a, child_b;
        const auto parent = makeNodeWithLinks( child_a, child_b );
        const auto cid     = parent->getCID();
        const auto link_a  = child_a->getCID();
        const auto link_b  = child_b->getCID();

        // A pre-existing route for the delivered CID (announcement-shaped):
        // the unsolicited delivery must not mutate it, and the old
        // route-guess code would have created child routes off it.
        const auto route_peer = makePeerId( 0xF8 );
        dag_syncer_->AddRoute( cid, route_peer, makeAddresses( 4406 ) );

        // No request was ever armed for this CID.
        fake_graphsync_->deliverBlock( cid, parent->serialize() );

        // Stored: retrievable without a request.
        const auto stored = dag_syncer_->GetNodeWithoutRequest( cid );
        ASSERT_TRUE( stored.has_value() ) << stored.error().message();

        // No credit, no stats event for any peer.
        EXPECT_TRUE( dag_syncer_->GetPeerStatsSnapshot().empty() );
        const auto route_peer_snapshot = dag_syncer_->GetBlacklistSnapshot( route_peer );
        EXPECT_EQ( route_peer_snapshot.failures, 0 );
        EXPECT_FALSE( route_peer_snapshot.ever_connected );

        // No route mutation: the link CIDs gained no routes (the old
        // first-entry-guess credit would have added child routes pointing
        // at route_peer), so fetching a link finds no route at all.
        const auto link_fetch = dag_syncer_->getNode( link_a );
        ASSERT_TRUE( link_fetch.has_failure() );
        EXPECT_TRUE( link_fetch.error() == GraphsyncDAGSyncer::Error::ROUTE_NOT_FOUND );
        const auto link_b_fetch = dag_syncer_->getNode( link_b );
        ASSERT_TRUE( link_b_fetch.has_failure() );
        // Stats still untouched by the failed link fetches: no dial was
        // issued (no route), so no dial attempt was recorded either.
        EXPECT_TRUE( dag_syncer_->GetPeerStatsSnapshot().empty() );
        EXPECT_TRUE( fake_graphsync_->requestLog().empty() );
    }

    // VEND-02: terminal-status teardown is request-scoped. After the
    // request fails terminally, the entry is gone - a later identical
    // delivery behaves as unsolicited (no second credit).
    TEST_F( GraphsyncDAGSyncerTest, StaleEntryTeardownOnTerminalStatus )
    {
        const auto node  = makeLeafNode( "teardown-payload" );
        const auto cid   = node->getCID();
        const auto peerA = makePeerId( 0x11 );
        dag_syncer_->AddRoute( cid, peerA, makeAddresses( 4407 ) );

        std::atomic<bool>                    get_node_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> get_node_result;
        {
            ThreadJoinGuard join_guard( std::thread( [&]()
                                                     {
                                                         get_node_result = dag_syncer_->getNode( cid );
                                                         get_node_done   = true;
                                                     } ) );
            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            // Terminal status (connection-class, so the blacklist path also
            // runs): the progress callback and the FAILED branch both tear
            // the entry down generation-matched.
            fake_graphsync_->failRequest( cid, FakeGraphsync::ResponseStatusCode::RS_CANNOT_CONNECT );
            ASSERT_TRUE( waitUntil( [&]() { return get_node_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( get_node_result.has_value() && get_node_result.value().has_failure() );

        // The entry is gone: the late delivery is unsolicited - stored
        // without credit (blocks_served stays 0) and without the
        // ever_connected flip a credit would have produced.
        fake_graphsync_->deliverBlock( cid, node->serialize() );
        ASSERT_TRUE( dag_syncer_->GetNodeWithoutRequest( cid ).has_value() );

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 );
        const auto &peer_stats = stats.at( 0 );
        EXPECT_EQ( peer_stats.dial_attempts, 1 );
        EXPECT_GE( peer_stats.dial_failures, 1 );
        EXPECT_EQ( peer_stats.blocks_served, 0 ) << "late delivery after teardown was credited";

        const auto snapshot = dag_syncer_->GetBlacklistSnapshot( peerA );
        EXPECT_GE( snapshot.failures, 1 );
        EXPECT_FALSE( snapshot.ever_connected ) << "late delivery after teardown flipped ever_connected";
    }

    // VEND-02: a terminal signal belonging to an OLDER attempt must not
    // tear down a newer arm - the fresh entry survives the stale signal
    // and still credits its peer on delivery.
    TEST_F( GraphsyncDAGSyncerTest, GenerationMismatchDoesNotTearDown )
    {
        const auto node  = makeLeafNode( "generation-payload" );
        const auto cid   = node->getCID();
        const auto peerA = makePeerId( 0x22 );
        const auto peerB = makePeerId( 0x33 );
        dag_syncer_->AddRoute( cid, peerA, makeAddresses( 4408 ) );
        dag_syncer_->AddRoute( cid, peerB, makeAddresses( 4409 ) );

        std::atomic<bool>                    get_node_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> get_node_result;
        {
            ThreadJoinGuard join_guard( std::thread( [&]()
                                                     {
                                                         get_node_result = dag_syncer_->getNode( cid );
                                                         get_node_done   = true;
                                                     } ) );

            // Attempt 1 arms the entry for A (generation 1); the vendored
            // tracked entry then vanishes silently (cleanup sweep with no
            // notify), which fails the fetch over to B.
            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            ASSERT_EQ( fake_graphsync_->requestLog().front().first.toBase58(), peerA.toBase58() );
            fake_graphsync_->silentCleanup( cid );

            // Attempt 2 re-arms the entry for B with a fresh generation.
            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 2; },
                                    std::chrono::milliseconds( 5000 ) ) );
            ASSERT_EQ( fake_graphsync_->requestLog().at( 1 ).first.toBase58(), peerB.toBase58() );

            // A STALE terminal signal from attempt 1 fires while the entry
            // holds attempt 2's generation - teardown must not match.
            fake_graphsync_->failStaleRequest( cid, FakeGraphsync::ResponseStatusCode::RS_CANNOT_CONNECT );

            // The fresh entry survives: B's block is credited to B.
            fake_graphsync_->deliverBlock( cid, node->serialize() );
            fake_graphsync_->completeRequest( cid );
            ASSERT_TRUE( waitUntil( [&]() { return get_node_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( get_node_result.has_value() && get_node_result.value().has_value() )
            << "getNode should return the fetched node";

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        // Registry keys: A = 0, B = 1.
        ASSERT_EQ( stats.size(), 2 );
        EXPECT_EQ( stats.at( 0 ).dial_attempts, 1 );
        EXPECT_GE( stats.at( 0 ).dial_failures, 1 ); // blacklisted at the state-miss failover
        EXPECT_EQ( stats.at( 0 ).blocks_served, 0 );
        EXPECT_EQ( stats.at( 1 ).blocks_served, 1 ) << "stale terminal signal tore down the fresh entry";
    }

    // ATTR-03: link CIDs of a served block gain the ACTUAL serving peer in
    // their route lists, so subtree fetchability no longer depends on the
    // publisher's dialability. The uninvolved third peer (the root's
    // first-route entry - the old code's child-route target) must never
    // receive a link fetch.
    TEST_F( GraphsyncDAGSyncerTest, ChildRoutesTargetServingPeer )
    {
        std::shared_ptr<ipfs_lite::ipld::IPLDNode> child_a, child_b;
        const auto parent = makeNodeWithLinks( child_a, child_b );
        const auto cid     = parent->getCID();
        const auto link_a  = child_a->getCID();
        const auto link_b  = child_b->getCID();

        const auto uninvolved_peer = makePeerId( 0x44 );
        const auto serving_peer    = makePeerId( 0x55 );
        dag_syncer_->AddRoute( cid, uninvolved_peer, makeAddresses( 4410 ) );
        dag_syncer_->AddRoute( cid, serving_peer, makeAddresses( 4411 ) );

        std::atomic<bool>                    root_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> root_result;
        {
            ThreadJoinGuard join_guard( std::thread( [&]()
                                                     {
                                                         root_result = dag_syncer_->getNode( cid );
                                                         root_done   = true;
                                                     } ) );
            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            ASSERT_EQ( fake_graphsync_->requestLog().front().first.toBase58(), uninvolved_peer.toBase58() );
            // Content-class failure (no blacklist): the uninvolved peer
            // stays ROUTABLE, so a link fetch routed to it would be issued.
            fake_graphsync_->failRequest( cid, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );

            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 2; },
                                    std::chrono::milliseconds( 5000 ) ) );
            ASSERT_EQ( fake_graphsync_->requestLog().at( 1 ).first.toBase58(), serving_peer.toBase58() );
            fake_graphsync_->deliverBlock( cid, parent->serialize() );
            fake_graphsync_->completeRequest( cid );
            ASSERT_TRUE( waitUntil( [&]() { return root_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( root_result.has_value() && root_result.value().has_value() );

        // Every link CID's only route is the serving peer: fetching each
        // link issues the request to the serving peer, never to the
        // uninvolved first-route peer (the old bug's target).
        for ( const auto &link_cid : { link_a, link_b } )
        {
            std::atomic<bool>                    link_done{ false };
            boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> link_result;
            {
                ThreadJoinGuard link_guard( std::thread( [&]()
                                                         {
                                                             link_result = dag_syncer_->getNode( link_cid );
                                                             link_done   = true;
                                                         } ) );
                ASSERT_TRUE( waitUntil(
                    [&]() { return !fake_graphsync_->requestLog().empty()
                                    && fake_graphsync_->requestLog().back().second == link_cid; },
                    std::chrono::milliseconds( 5000 ) ) )
                    << "link fetch never issued a request - no route for the link CID";
                EXPECT_EQ( fake_graphsync_->requestLog().back().first.toBase58(), serving_peer.toBase58() )
                    << "link fetch went to a peer other than the serving peer";
                const auto link_payload =
                    ( link_cid == link_a ) ? child_a->serialize() : child_b->serialize();
                fake_graphsync_->deliverBlock( link_cid, link_payload );
                fake_graphsync_->completeRequest( link_cid );
                ASSERT_TRUE( waitUntil( [&]() { return link_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
            }
            ASSERT_TRUE( link_result.has_value() && link_result.value().has_value() );
        }

        // The uninvolved peer was never asked for any link CID.
        for ( const auto &request : fake_graphsync_->requestLog() )
        {
            if ( request.second == link_a || request.second == link_b )
            {
                EXPECT_EQ( request.first.toBase58(), serving_peer.toBase58() );
            }
        }
    }

    // ATTR-02: a never-dialable provider escalates the never-connected
    // 10 s -> 30 min backoff ladder UNINTERRUPTED with no fabricated
    // ever_connected - arithmetic assertions on the pure snapshot, never
    // eyeballed. Pure-state test on the never-started form
    // (crdt_erase_test.cpp's null graphsync/host construction): AddToBlackList
    // and GetBlacklistSnapshot need no started graphsync. Also proves the
    // snapshot accessor is side-effect-free (P13): repeated reads return
    // byte-identical fields - unlike IsOnBlackList, whose expiry branch
    // writes backoff_attempts and timestamp.
    TEST_F( GraphsyncDAGSyncerTest, LadderEscalationNeverConnected )
    {
        // Never-started instance: in-memory datastore, null graphsync,
        // null host (the 3-argument ctor form globaldb.cpp keeps using).
        auto never_started = std::make_shared<GraphsyncDAGSyncer>(
            std::make_shared<ipfs_lite::ipfs::InMemoryDatastore>(), nullptr, nullptr );
        const auto peer = makePeerId( 0x88 );

        // 10 blacklist events: the 9th reaches the cap (10000 * 2^8 =
        // 2560000 > 1800000), the 10th pins it - the full series including
        // the step exactly at the cap and one failure beyond it, with
        // failures never resetting between consecutive events.
        for ( uint64_t blacklist_events = 1; blacklist_events <= 10; ++blacklist_events )
        {
            never_started->AddToBlackList( peer );
            const auto snapshot = never_started->GetBlacklistSnapshot( peer );
            EXPECT_EQ( snapshot.failures, blacklist_events )
                << "failures must escalate uninterrupted (event " << blacklist_events << ")";
            const auto expected_backoff = std::min<uint64_t>( 10000ULL << ( blacklist_events - 1 ), 1800000ULL );
            EXPECT_EQ( snapshot.backoff_timeout_ms, expected_backoff )
                << "never-connected ladder broke at event " << blacklist_events;
            EXPECT_FALSE( snapshot.ever_connected )
                << "blacklisting alone must never fabricate ever_connected";
        }

        // Snapshot purity: repeated reads of a blacklisted entry are
        // byte-identical across every field including backoff_attempts.
        const auto read_one = never_started->GetBlacklistSnapshot( peer );
        const auto read_two = never_started->GetBlacklistSnapshot( peer );
        const auto read_three = never_started->GetBlacklistSnapshot( peer );
        EXPECT_EQ( read_one.failures, 10 );
        EXPECT_EQ( read_two.failures, 10 );
        EXPECT_EQ( read_three.failures, 10 );
        EXPECT_EQ( read_one.backoff_attempts, read_two.backoff_attempts );
        EXPECT_EQ( read_two.backoff_attempts, read_three.backoff_attempts );
        EXPECT_EQ( read_one.backoff_timeout_ms, read_two.backoff_timeout_ms );
        EXPECT_EQ( read_two.backoff_timeout_ms, read_three.backoff_timeout_ms );
        EXPECT_EQ( read_one.ever_connected, read_two.ever_connected );
        EXPECT_EQ( read_two.ever_connected, read_three.ever_connected );
    }

    // ATTR-02: the ever-connected 5 s -> 30 s short ladder, entered only
    // through real credit (an attributed serve that resets failures and
    // flips ever_connected) - then escalating uninterrupted to its cap.
    TEST_F( GraphsyncDAGSyncerTest, LadderEscalationEverConnected )
    {
        const auto node = makeLeafNode( "ever-connected-payload" );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0x99 );
        dag_syncer_->AddRoute( cid, peer, makeAddresses( 4414 ) );

        // Pre-existing blacklist entry so the serve's credit has something
        // to flip (RecordSuccessfulConnection is existing-entry-only);
        // flat 100 ms override RAII-guarded, with the expiry-bump gaps held
        // above it by the 150 ms sleeps (the IsOnBlackList expiry branch
        // rewrites the timestamp on every expired check).
        {
            BlacklistBackoffGuard backoff_guard( 100 );
            dag_syncer_->AddToBlackList( peer );
            ASSERT_TRUE( waitUntil( [&]() { return !dag_syncer_->IsOnBlackList( peer ); },
                                    std::chrono::milliseconds( 5000 ) ) );
            std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );

            // Credit through the fake: armed request + delivered block.
            std::atomic<bool>                    served_done{ false };
            boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> served_result;
            {
                ThreadJoinGuard join_guard( std::thread( [&]()
                                                         {
                                                             served_result = dag_syncer_->getNode( cid );
                                                             served_done   = true;
                                                         } ) );
                ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                        std::chrono::milliseconds( 5000 ) ) );
                ASSERT_EQ( fake_graphsync_->requestLog().front().first.toBase58(), peer.toBase58() );
                // Past the fetch's blacklist-gate bump before the delivery.
                std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );
                fake_graphsync_->deliverBlock( cid, node->serialize() );
                fake_graphsync_->completeRequest( cid );
                ASSERT_TRUE( waitUntil( [&]() { return served_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
            }
            ASSERT_TRUE( served_result.has_value() && served_result.value().has_value() );
        }
        // Guard released: the ladder assertions below use the PRODUCTION
        // formula (no override).
        const auto credited = dag_syncer_->GetBlacklistSnapshot( peer );
        EXPECT_TRUE( credited.ever_connected ) << "the attributed serve did not flip ever_connected";
        EXPECT_EQ( credited.failures, 0 ) << "the attributed serve did not reset failures";

        // 5 blacklist events: the 4th reaches the short cap (5000 * 2^3 =
        // 40000 > 30000), the 5th pins it, ever_connected stays true.
        for ( uint64_t blacklist_events = 1; blacklist_events <= 5; ++blacklist_events )
        {
            dag_syncer_->AddToBlackList( peer );
            const auto snapshot = dag_syncer_->GetBlacklistSnapshot( peer );
            EXPECT_EQ( snapshot.failures, blacklist_events )
                << "failures must escalate uninterrupted after the credit reset (event " << blacklist_events
                << ")";
            const auto expected_backoff = std::min<uint64_t>( 5000ULL << ( blacklist_events - 1 ), 30000ULL );
            EXPECT_EQ( snapshot.backoff_timeout_ms, expected_backoff )
                << "ever-connected ladder broke at event " << blacklist_events;
            EXPECT_TRUE( snapshot.ever_connected );
        }
    }

    // RS_TIMEOUT is deliberately excluded from connection-blacklisting
    // (IsConnectionFailureStatus): a slow peer is NEVER banned for up to
    // 30 minutes - slow peers are handled by the short CID-specific
    // failure suppression instead. Regression pin for the allowlist.
    TEST_F( GraphsyncDAGSyncerTest, RSTimeoutDoesNotBlacklist )
    {
        const auto node = makeLeafNode( "rstimeout-payload" );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0xAA );
        dag_syncer_->AddRoute( cid, peer, makeAddresses( 4415 ) );

        std::atomic<bool>                    get_node_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> get_node_result;
        {
            ThreadJoinGuard join_guard( std::thread( [&]()
                                                     {
                                                         get_node_result = dag_syncer_->getNode( cid );
                                                         get_node_done   = true;
                                                     } ) );
            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            // Terminal failure with the timeout status (content-class in
            // the allowlist's eyes, not connection-class).
            fake_graphsync_->failRequest( cid, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
            ASSERT_TRUE( waitUntil( [&]() { return get_node_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( get_node_result.has_value() && get_node_result.value().has_failure() );

        // No blacklist entry at all for the timed-out peer.
        const auto snapshot = dag_syncer_->GetBlacklistSnapshot( peer );
        EXPECT_EQ( snapshot.failures, 0 );
        EXPECT_FALSE( snapshot.ever_connected );
        EXPECT_EQ( snapshot.backoff_attempts, 0 );

        // The peer remains dialable immediately: a subsequent fetch of a
        // DIFFERENT CID through the same peer issues a real request (the
        // timeout recorded only a per-(peer, CID) suppression, which never
        // blocks other CIDs).
        const auto node2 = makeLeafNode( "rstimeout-dialable-payload" );
        const auto cid2  = node2->getCID();
        dag_syncer_->AddRoute( cid2, peer, makeAddresses( 4416 ) );

        std::atomic<bool>                    retry_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> retry_result;
        {
            ThreadJoinGuard retry_guard( std::thread( [&]()
                                                      {
                                                          retry_result = dag_syncer_->getNode( cid2 );
                                                          retry_done   = true;
                                                      } ) );
            ASSERT_TRUE( waitUntil(
                [&]() { return !fake_graphsync_->requestLog().empty()
                                && fake_graphsync_->requestLog().back().second == cid2; },
                std::chrono::milliseconds( 5000 ) ) )
                << "peer was skipped after an RS_TIMEOUT failure - timeout blacklisted the peer";
            ASSERT_EQ( fake_graphsync_->requestLog().back().first.toBase58(), peer.toBase58() );
            fake_graphsync_->deliverBlock( cid2, node2->serialize() );
            fake_graphsync_->completeRequest( cid2 );
            ASSERT_TRUE( waitUntil( [&]() { return retry_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
        }
        ASSERT_TRUE( retry_result.has_value() && retry_result.value().has_value() );

        // Still no blacklist interaction from the successful re-dial.
        const auto final_snapshot = dag_syncer_->GetBlacklistSnapshot( peer );
        EXPECT_EQ( final_snapshot.failures, 0 );
        EXPECT_FALSE( final_snapshot.ever_connected );
    }

    // SC#1/VEND-01 zombie window: the first fetch is abandoned at the REAL
    // 20 s total budget with the entry still armed; a retry while the
    // zombie lives returns IN_FLIGHT_BLOCKED promptly (counter 1); the
    // late delivery then credits the ARMING peer - not the peer the retry
    // targeted. Sequenced last: it pays one real 20 s budget expiry
    // (Pitfall 6, documented and accepted - kTotalFetchTimeout is a
    // file-local production constant with no test override).
    //
    // Blacklist timing note: a pre-existing (expired) entry on the arming
    // peer makes the credit's ever_connected flip observable. IsOnBlackList
    // bumps the entry timestamp on every EXPIRED check, so consecutive
    // checks must sit > the flat override apart; the 150 ms sleeps below
    // hold both gaps deterministically above the guard's 100 ms.
    TEST_F( GraphsyncDAGSyncerTest, ZombieLateDeliveryCreditsArmingPeer )
    {
        const auto node = makeLeafNode( "zombie-payload" );
        const auto cid  = node->getCID();

        const auto arming_peer = makePeerId( 0x66 );
        const auto retry_peer  = makePeerId( 0x77 );
        dag_syncer_->AddRoute( cid, arming_peer, makeAddresses( 4412 ) );
        dag_syncer_->AddRoute( cid, retry_peer, makeAddresses( 4413 ) );

        // A pre-existing (expired) blacklist entry on the arming peer makes
        // the late-delivery credit's ever_connected flip observable; the
        // flat 100 ms override is RAII-guarded (roadmap constraint).
        BlacklistBackoffGuard backoff_guard( 100 );
        dag_syncer_->AddToBlackList( arming_peer );
        ASSERT_TRUE( waitUntil( [&]() { return !dag_syncer_->IsOnBlackList( arming_peer ); },
                                std::chrono::milliseconds( 5000 ) ) )
            << "blacklist entry never expired under the flat test backoff";
        // Past the expiry-bump the passing poll just wrote.
        std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );

        std::atomic<bool>                    first_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> first_result;
        {
            ThreadJoinGuard join_guard( std::thread( [&]()
                                                     {
                                                         first_result = dag_syncer_->getNode( cid );
                                                         first_done   = true;
                                                     } ) );
            ASSERT_TRUE( waitUntil( [&]() { return fake_graphsync_->requestLog().size() >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            ASSERT_EQ( fake_graphsync_->requestLog().front().first.toBase58(), arming_peer.toBase58() );
            // The fake keeps the request IN_PROGRESS and holds the
            // callback: the fetch runs to the real 20 s budget and is
            // abandoned WITHOUT teardown (SC#1 - the request is still live
            // in the vendored layer).
            ASSERT_TRUE( waitUntil( [&]() { return first_done.load(); },
                                    std::chrono::milliseconds( 30000 ) ) )
                << "the real 20 s fetch budget never expired";
        }
        // Only the arming peer was dialed: the budget was exhausted before
        // the retry peer's turn (ROUTE_NOT_FOUND - the retry ladder owns
        // the re-attempt).
        ASSERT_TRUE( first_result.has_value() && first_result.value().has_failure() );

        // Retry while the zombie lives: the arming peer is CID-suppressed
        // (the budget-expiry recorded a CID failure for it), so the retry
        // reaches the SECOND route peer - and the pre-check blocks it
        // immediately with IN_FLIGHT_BLOCKED (D-02 fail fast).
        std::atomic<bool>                    retry_done{ false };
        boost::optional<outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>> retry_result;
        {
            ThreadJoinGuard retry_guard( std::thread( [&]()
                                                      {
                                                          retry_result = dag_syncer_->getNode( cid );
                                                          retry_done   = true;
                                                      } ) );
            ASSERT_TRUE( waitUntil( [&]() { return retry_done.load(); }, std::chrono::milliseconds( 5000 ) ) )
                << "retry while the zombie lives did not fail fast";
        }
        ASSERT_TRUE( retry_result.has_value() && retry_result.value().has_failure() );
        EXPECT_TRUE( retry_result.value().error() == GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED );
        EXPECT_EQ( dag_syncer_->GetSkipReasonCounters().in_flight_blocked, 1 );
        // The retry never dialed anyone: only the arming request exists.
        ASSERT_EQ( fake_graphsync_->requestLog().size(), 1 );

        // Past the arming peer's blacklist-gate bump from the retry walk.
        std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );

        // The late zombie delivery: credit lands on the ARMING peer - the
        // entry survived the abandonment (ATTR-01's whole point).
        fake_graphsync_->deliverBlock( cid, node->serialize() );
        ASSERT_TRUE( dag_syncer_->GetNodeWithoutRequest( cid ).has_value() );

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        // Registry keys: arming peer = 0; the retry peer never reached dial
        // bookkeeping (the pre-check returns before it), so NO entry for it.
        ASSERT_EQ( stats.size(), 1 );
        EXPECT_EQ( stats.at( 0 ).dial_attempts, 1 );
        EXPECT_EQ( stats.at( 0 ).blocks_served, 1 ) << "late zombie delivery did not credit the arming peer";

        const auto arming_snapshot = dag_syncer_->GetBlacklistSnapshot( arming_peer );
        EXPECT_TRUE( arming_snapshot.ever_connected ) << "credit did not flip ever_connected on the arming peer";
        EXPECT_EQ( arming_snapshot.failures, 0 );
        // The never-dialed retry peer keeps its default state.
        const auto retry_snapshot = dag_syncer_->GetBlacklistSnapshot( retry_peer );
        EXPECT_EQ( retry_snapshot.failures, 0 );
        EXPECT_FALSE( retry_snapshot.ever_connected );
    }
} // namespace sgns::crdt
