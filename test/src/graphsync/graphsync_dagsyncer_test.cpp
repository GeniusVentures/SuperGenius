/**
 * @file       graphsync_dagsyncer_test.cpp
 * @brief      Logic-level unit suite for the GraphsyncDAGSyncer attribution
 *             carry (dagsync-reliability plan 01-01) plus the reliability-
 *             statistics and advisory-ordering suites (plan 01-02), the
 *             job-level observability terminals (plan 01-03), and the
 *             exact-count ground-truth scenario (plan 02-02).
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
 * Determinism (02-01, SC#2): blacklist expiry, backoff windows, and CID
 * suppression are ManualClock-driven - every release or suppression
 * elapse in this suite is a clock_.advance plus a bounded observation on
 * the observable, never a wall-time margin sleep. The one documented
 * real-time exception: the plan 01 zombie budget expiry (~20 s,
 * kTotalFetchTimeout keeps its own wall-clock source by design),
 * sequenced last in the file.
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
#include "crdt/crdt_datastore.hpp"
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

        /// Injected-clock invocation count behind installCountingClock
        /// (the CR-04 counting wrapper's counter; a fresh fixture per
        /// TEST_F keeps it test-local).
        std::atomic<uint64_t> clock_invocations_{ 0 };

        std::shared_ptr<sgns::ipfs_pubsub::GossipPubSub>         pubsub_;
        std::shared_ptr<ipfs_lite::ipfs::InMemoryDatastore>      datastore_;
        std::shared_ptr<FakeGraphsync>                           fake_graphsync_;
        std::shared_ptr<GraphsyncDAGSyncer>                      dag_syncer_;

        /// @name Scenario-cycle helpers (plan 01-02)
        /// Verified events are driven through the plan 01 seam (a fake
        /// request = dial event, a fake delivery = serve event) with the
        /// established thread + waitUntil idiom - scenario transitions
        /// only, never decay/ladder state waits (P14).
        ///@{
        using NodePtr    = std::shared_ptr<ipfs_lite::ipld::IPLDNode>;
        using NodeResult = outcome::result<NodePtr>;

        /// Requests issued for @p cid so far. Multi-part scenarios count
        /// per CID: earlier parts' retry requests already occupy the
        /// global log (the plan 01-01 lesson).
        size_t countRequestsFor( const CID &cid ) const
        {
            size_t count = 0;
            for ( const auto &request : fake_graphsync_->requestLog() )
            {
                if ( request.second == cid )
                {
                    ++count;
                }
            }
            return count;
        }

        /// Peers of every request issued for @p cid, in request order -
        /// the ground truth the ordering assertions read.
        std::vector<GraphsyncDAGSyncer::PeerId> requestPeersFor( const CID &cid ) const
        {
            std::vector<GraphsyncDAGSyncer::PeerId> peers;
            for ( const auto &request : fake_graphsync_->requestLog() )
            {
                if ( request.second == cid )
                {
                    peers.push_back( request.first );
                }
            }
            return peers;
        }

        /// @brief Full successful fetch cycle: route, getNode on a worker
        ///        thread, delivered block, terminal completion.
        /// @return the getNode result. The serve credit lands on the
        ///         arming peer (blocks_served++, last_serve = the injected
        ///         clock's current value).
        NodeResult serveBlockFromPeer( const NodePtr                     &node,
                                       const GraphsyncDAGSyncer::PeerId &peer,
                                       uint16_t                          port )
        {
            const auto      cid = node->getCID();
            dag_syncer_->AddRoute( cid, peer, makeAddresses( port ) );
            std::atomic<bool>       done{ false };
            boost::optional<NodeResult> result;
            {
                ThreadJoinGuard guard( std::thread( [&]() { result = dag_syncer_->getNode( cid ); done = true; } ) );
                EXPECT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) >= 1; },
                                        std::chrono::milliseconds( 5000 ) ) )
                    << "serve cycle: request never issued";
                fake_graphsync_->deliverBlock( cid, node->serialize() );
                fake_graphsync_->completeRequest( cid );
                EXPECT_TRUE( waitUntil( [&]() { return done.load(); }, std::chrono::milliseconds( 5000 ) ) )
                    << "serve cycle: getNode never returned";
            }
            return result.value();
        }

        /// @brief Full connection-failure cycle: route, getNode on a
        ///        worker thread, terminal failure with a connection-class
        ///        status (the blacklist + dial_failures path - a
        ///        connection-class failure records NO CID suppression).
        /// @return the getNode result.
        NodeResult failConnectionFromPeer( const NodePtr                     &node,
                                           const GraphsyncDAGSyncer::PeerId &peer,
                                           uint16_t                          port )
        {
            const auto      cid = node->getCID();
            dag_syncer_->AddRoute( cid, peer, makeAddresses( port ) );
            std::atomic<bool>       done{ false };
            boost::optional<NodeResult> result;
            {
                ThreadJoinGuard guard( std::thread( [&]() { result = dag_syncer_->getNode( cid ); done = true; } ) );
                EXPECT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) >= 1; },
                                        std::chrono::milliseconds( 5000 ) ) )
                    << "failure cycle: request never issued";
                fake_graphsync_->failRequest( cid, FakeGraphsync::ResponseStatusCode::RS_CANNOT_CONNECT );
                EXPECT_TRUE( waitUntil( [&]() { return done.load(); }, std::chrono::milliseconds( 5000 ) ) )
                    << "failure cycle: getNode never returned";
            }
            return result.value();
        }

        /// @brief Seeds "one dial failure THEN one served block" on one
        ///        peer with zero real-time waits. The serve's request is
        ///        armed and held IN_PROGRESS first (its dial gate passes
        ///        before the failure blacklists the peer); the dial
        ///        failure lands on a different CID; the serve block is
        ///        then delivered while the request is still held - the
        ///        io-thread callback credits the arming peer (no admission
        ///        re-check since the CR-01 fix, so a just-blacklisted
        ///        arming peer still receives its serve credit) - and the
        ///        held request completes via setRequestState(COMPLETED),
        ///        whose cache-grab success resets the blacklist for later
        ///        fetch cycles.
        /// @note The SC#3 ordering seed: dial_failures is recorded BEFORE
        ///       the serve, so a serve that zeroed failure history would
        ///       be caught by the caller's snapshot assertions.
        void seedFailureThenServeOnSamePeer( const NodePtr                     &serve_node,
                                             const NodePtr                     &fail_node,
                                             const GraphsyncDAGSyncer::PeerId &peer,
                                             uint16_t                          serve_port,
                                             uint16_t                          fail_port )
        {
            const auto serve_cid = serve_node->getCID();
            const auto fail_cid  = fail_node->getCID();
            dag_syncer_->AddRoute( serve_cid, peer, makeAddresses( serve_port ) );
            dag_syncer_->AddRoute( fail_cid, peer, makeAddresses( fail_port ) );

            // 1. Arm the serve request (its gate passes: no failure yet).
            std::atomic<bool>       serve_done{ false };
            boost::optional<NodeResult> serve_result;
            {
                ThreadJoinGuard serve_guard(
                    std::thread( [&]() { serve_result = dag_syncer_->getNode( serve_cid ); serve_done = true; } ) );
                EXPECT_TRUE( waitUntil( [&]() { return countRequestsFor( serve_cid ) >= 1; },
                                        std::chrono::milliseconds( 5000 ) ) )
                    << "serve request never issued";

                // 2. The dial failure on a different CID: dial_failures=1
                //    and a blacklist entry, while the serve request stays
                //    armed and held.
                const auto failed = failConnectionFromPeer( fail_node, peer, fail_port );
                EXPECT_TRUE( failed.has_failure() );

                // 3. Deliver the serve block: the io-thread callback
                //    credits the arming peer and tears the entry down
                //    post-credit (no admission re-check since the CR-01
                //    fix - the just-blacklisted arming peer still receives
                //    its serve credit; net behavior identical to the old
                //    loop-side credit).
                fake_graphsync_->deliverBlock( serve_cid, serve_node->serialize() );

                // 4. Complete WITHOUT a terminal notify: the COMPLETED
                //    branch's armed-lookup miss (the callback already tore
                //    the entry down) keeps blocks_served == 1 - no second
                //    credit - and the cache-grab success resets the
                //    blacklist for later fetch cycles.
                fake_graphsync_->setRequestState( serve_cid, FakeGraphsync::RequestState::COMPLETED );
                EXPECT_TRUE( waitUntil( [&]() { return serve_done.load(); }, std::chrono::milliseconds( 5000 ) ) )
                    << "held serve request never completed";
            }
            EXPECT_TRUE( serve_result.has_value() && serve_result.value().has_value() )
                << "the seeded serve fetch must return its block";
        }
        ///@}

        /// @name Private-surface accessors (test friendship)
        /// The gtest TEST_F body is a DERIVED class, which does not inherit
        /// friendship - so every private-member touch goes through a
        /// fixture member (the class the production headers befriend).
        ///@{
        /// The stats idle retention horizon (private constant).
        std::chrono::minutes statsIdleHorizon() const
        {
            return GraphsyncDAGSyncer::kStatsIdleHorizon;
        }

        /// Seeds an all-zero stats entry directly (no public surface
        /// creates one; the read purity is what the neutral-mid case pins).
        void seedZeroEntryStats( GraphsyncDAGSyncer::PeerKey key )
        {
            dag_syncer_->peer_stats_[key] = GraphsyncDAGSyncer::PeerReliabilityStats{};
        }

        /// CID-suppression window (private constant in the dagsyncer).
        std::chrono::seconds cidFailureSuppression() const
        {
            return GraphsyncDAGSyncer::CID_FAILURE_SUPPRESSION;
        }

        /// Failed-root retry base delay (private constant in
        /// CrdtDatastore - the other side of the cross-layer invariant).
        std::chrono::seconds failedRootRetryBaseDelay() const
        {
            return CrdtDatastore::FAILED_ROOT_RETRY_BASE_DELAY;
        }

        /// Route-list observation (private GetRouteKeys through the test
        /// friendship): the registry keys in @p cid's route list, in
        /// stored order; empty when no route entry exists.
        std::vector<GraphsyncDAGSyncer::PeerKey> routeKeysFor( const CID &cid ) const
        {
            auto result = dag_syncer_->GetRouteKeys( cid );
            if ( result.has_value() )
            {
                return result.value();
            }
            return {};
        }

        /// Counting-clock install (plan 01-05, CR-04): reassigns the
        /// dagsyncer's private steady_now_ member with a wrapper that
        /// delegates to the ManualClock while counting invocations, so
        /// the injected clock's read count is observable around one
        /// getNode; a fresh fixture per TEST_F means no cross-test
        /// pollution.
        void installCountingClock()
        {
            dag_syncer_->steady_now_ = [this]()
            {
                clock_invocations_.fetch_add( 1, std::memory_order_relaxed );
                return clock_.now();
            };
        }

        /// Reinstalls the plain ManualClock (the counting wrapper is a
        /// single-section instrument).
        void reinstallPlainClock()
        {
            dag_syncer_->steady_now_ = clock_.toFn();
        }

        void resetClockInvocations()
        {
            clock_invocations_.store( 0, std::memory_order_relaxed );
        }

        uint64_t clockInvocations() const
        {
            return clock_invocations_.load( std::memory_order_relaxed );
        }

        /// Forwards a serve event for @p key through the private
        /// RecordPeerServed - the concurrent-mutation hammer's primitive
        /// (stats-table mutation from a non-getNode thread).
        void hammerServe( GraphsyncDAGSyncer::PeerKey key ) const
        {
            dag_syncer_->RecordPeerServed( key );
        }

        /// Registry-key lookup for a PeerId (private FindPeerKey through
        /// the test friendship) - the hammer targets a registry key.
        boost::optional<GraphsyncDAGSyncer::PeerKey> peerKeyFor(
            const GraphsyncDAGSyncer::PeerId &peer ) const
        {
            return dag_syncer_->FindPeerKey( peer );
        }
        ///@}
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
        EXPECT_EQ( dag_syncer_->GetSkipCounters().in_flight_blocked, 1 );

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
        EXPECT_EQ( dag_syncer_->GetSkipCounters().in_flight_blocked, 2 );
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
        EXPECT_EQ( dag_syncer_->GetSkipCounters().in_flight_blocked, 3 );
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
        // flat 100 ms override RAII-guarded. The paired clock advances
        // below pace ONLY the getNode ADMISSION gate (the IsOnBlackList
        // expiry branch rewrites the timestamp on every expired check, so
        // the second advance holds the renewed window past the override
        // before the fetch starts); the delivery itself needs no pacing -
        // the callback credit path carries no admission gate since the
        // CR-01 fix.
        {
            BlacklistBackoffGuard backoff_guard( 100 );
            dag_syncer_->AddToBlackList( peer );
            // Past the flat override window: the entry releases.
            clock_.advance( std::chrono::milliseconds( 150 ) );
            ASSERT_TRUE( waitUntil( [&]() { return !dag_syncer_->IsOnBlackList( peer ); },
                                    std::chrono::milliseconds( 5000 ) ) );
            // Past the expiry-bump the passing poll just wrote.
            clock_.advance( std::chrono::milliseconds( 150 ) );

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
                // Deliver immediately - the old 150 ms sleep here paced the
                // callback's removed admission re-check; the credit path
                // has no gate since the CR-01 fix, so the block may land
                // inside the fetch's renewed blacklist window.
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
    // checks must sit > the flat override apart; the paired clock_.advance
    // calls below hold the admission gap deterministically above the
    // guard's 100 ms (they pace the getNode ADMISSION gate, which still
    // renews on expiry). The late delivery itself needs no pacing: the
    // callback credit path carries no admission gate since the CR-01 fix,
    // so the block may land inside the retry walk's renewed blacklist
    // window.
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
        // Past the flat override window: the entry releases.
        clock_.advance( std::chrono::milliseconds( 150 ) );
        ASSERT_TRUE( waitUntil( [&]() { return !dag_syncer_->IsOnBlackList( arming_peer ); },
                                std::chrono::milliseconds( 5000 ) ) )
            << "blacklist entry never expired under the flat test backoff";
        // Past the expiry-bump the passing poll just wrote.
        clock_.advance( std::chrono::milliseconds( 150 ) );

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
        EXPECT_EQ( dag_syncer_->GetSkipCounters().in_flight_blocked, 1 );
        // The retry never dialed anyone: only the arming request exists.
        ASSERT_EQ( fake_graphsync_->requestLog().size(), 1 );

        // The late zombie delivery, immediate - the old 150 ms sleep here
        // paced the callback's removed admission re-check (the retry walk's
        // expiry renewal had re-armed the window); the credit path has no
        // gate since the CR-01 fix, so the block may land inside the renewed
        // window. Credit lands on the ARMING peer - the entry survived the
        // abandonment (ATTR-01's whole point).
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

    // CR-01 (01-VERIFICATION.md gap 1): the recovery-path single-admission
    // regression. The getNode admission gate renews a flat-backoff
    // blacklist entry on expiry and admits the retry; the block then lands
    // INSIDE that renewed window - exactly the window the old
    // callback-side second admission gate dropped the whole credit
    // transition in. The armed attribution entry IS the admission proof
    // (it was armed only after the peer-selection gate passed), so the
    // callback must run the FULL success transition - credit,
    // CID-failure clear, serve count, child routes, generation-matched
    // teardown - with no second admission check, and the loop-side
    // COMPLETED branch's armed-lookup miss keeps blocks_served exactly 1.
    // Zero sleep_for in the scenario: the delivery fires the instant the
    // request log observes the admitted request (the yield()-paced retry
    // loop and the deadline bound keep the fetcher tame without sleeps).
    TEST_F( GraphsyncDAGSyncerTest, RecoveryRetryDeliveryCreditsChildRoutes )
    {
        std::shared_ptr<ipfs_lite::ipld::IPLDNode> child_a, child_b;
        const auto parent = makeNodeWithLinks( child_a, child_b );
        const auto cid     = parent->getCID();
        const auto link_a  = child_a->getCID();
        const auto link_b  = child_b->getCID();

        // The SOLE route for the parent CID: the serving peer P (registry
        // key 0 - the only peer this fixture registers).
        const auto serving_peer = makePeerId( 0x5C );
        const GraphsyncDAGSyncer::PeerKey serving_key = 0;
        dag_syncer_->AddRoute( cid, serving_peer, makeAddresses( 4420 ) );

        // One blacklist event under the flat 100 ms override: an attempt
        // before the window expires fails fast with ALL_ROUTES_EXHAUSTED
        // (the admission gate skips P); the first attempt AFTER expiry
        // renews the window (backoff_attempts++ / timestamp=now) and ADMITS
        // the retry - the CR-01 defect window is the delivery landing
        // inside that renewed admission. The clock advance carries the
        // window past the override so the first fetcher attempt IS the
        // post-expiry admitting attempt (the release previously rode wall
        // time; expiry is ManualClock-driven since the 02-01 migration).
        BlacklistBackoffGuard backoff_guard( 100 );
        dag_syncer_->AddToBlackList( serving_peer );
        clock_.advance( std::chrono::milliseconds( 150 ) );

        std::atomic<bool>       fetch_success{ false };
        boost::optional<NodeResult> fetch_result;
        {
            // Deadline-bounded spin: a broken admission can never pin the
            // join when the driver below asserts out.
            const auto spin_deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 10 );
            ThreadJoinGuard fetcher_guard( std::thread( [&]()
            {
                while ( !fetch_success.load() && std::chrono::steady_clock::now() < spin_deadline )
                {
                    auto attempt = dag_syncer_->getNode( cid );
                    if ( attempt.has_value() )
                    {
                        fetch_result = attempt;
                        fetch_success.store( true );
                        break;
                    }
                    std::this_thread::yield();
                }
            } ) );

            // The admitting getNode renewed the window and issued the
            // request - observed the moment it lands in the log.
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "retry loop never admitted the fetch (blacklist never expired under the flat override)";

            // IMMEDIATE delivery, no pacing sleep: the block lands inside
            // the renewed admission window - the defect window itself.
            fake_graphsync_->deliverBlock( cid, parent->serialize() );
            fake_graphsync_->completeRequest( cid );

            ASSERT_TRUE( waitUntil( [&]() { return fetch_success.load(); },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "admitted fetch never completed";
        }
        ASSERT_TRUE( fetch_result.has_value() && fetch_result.value().has_value() )
            << "the recovery fetch must return the parent node";
        EXPECT_EQ( fetch_result.value().value()->getCID().toString().value(), cid.toString().value() );

        // The full success transition ran on the serving peer: the
        // callback credited and tore down, so the loop-side COMPLETED
        // branch's armed lookup missed - blocks_served EXACTLY 1 - and
        // only the admitting attempt dialed (the pre-admission skips
        // never reached dial bookkeeping).
        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 );
        EXPECT_EQ( stats.at( serving_key ).blocks_served, 1 )
            << "serve credit lost or double-counted on the recovery path";
        EXPECT_EQ( stats.at( serving_key ).dial_attempts, 1 ) << "a skipped pre-admission attempt dialed";

        // RecordSuccessfulConnection ran: failures cleared, ever_connected
        // flipped - the renewed admission and the recovered credit
        // coexist (ATTR-01's adjacent-but-separate structures).
        const auto blacklist = dag_syncer_->GetBlacklistSnapshot( serving_peer );
        EXPECT_EQ( blacklist.failures, 0 ) << "the recovery credit did not clear the failure";
        EXPECT_TRUE( blacklist.ever_connected ) << "the recovery credit did not flip ever_connected";

        // ATTR-03: EVERY link CID's route list gained the serving peer -
        // the callback is the sole full-transition site (the loop-side
        // COMPLETED recovery has no child AddRoute).
        for ( const auto &link_cid : { link_a, link_b } )
        {
            const auto link_routes = routeKeysFor( link_cid );
            ASSERT_FALSE( link_routes.empty() )
                << "link CID has no route - child AddRoute was skipped on the recovery path";
            EXPECT_TRUE( std::find( link_routes.begin(), link_routes.end(), serving_key )
                         != link_routes.end() )
                << "link CID's route list does not contain the serving peer";
        }

        // Child-route fetchability (the ChildRoutesTargetServingPeer
        // shape): each link fetch issues its request to the serving peer.
        for ( const auto &link_cid : { link_a, link_b } )
        {
            std::atomic<bool>       link_done{ false };
            boost::optional<NodeResult> link_result;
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
                const auto link_payload = ( link_cid == link_a ) ? child_a->serialize() : child_b->serialize();
                fake_graphsync_->deliverBlock( link_cid, link_payload );
                fake_graphsync_->completeRequest( link_cid );
                ASSERT_TRUE( waitUntil( [&]() { return link_done.load(); }, std::chrono::milliseconds( 5000 ) ) );
            }
            ASSERT_TRUE( link_result.has_value() && link_result.value().has_value() );
        }

        // The child fetches never left the serving route.
        for ( const auto &request : fake_graphsync_->requestLog() )
        {
            if ( request.second == link_a || request.second == link_b )
            {
                EXPECT_EQ( request.first.toBase58(), serving_peer.toBase58() );
            }
        }
    }

    // REL-01 (SC#3, P4): routes are discovery, not serving capability - the
    // pubsub-announcement analog (AddRoute) never creates or alters a stats
    // entry, before or after other peers accumulate verified history.
    TEST_F( GraphsyncDAGSyncerTest, AnnouncementDoesNotTouchStats )
    {
        const auto fresh_peer = makePeerId( 0xB5 );
        const auto other_peer = makePeerId( 0xB6 );

        // N announcements for the fresh peer (distinct CIDs, the announced
        // shape a pubsub broadcast produces).
        for ( uint8_t announcement = 0; announcement < 3; ++announcement )
        {
            const auto announced_cid = makeLeafNode( "announce-" + std::to_string( announcement ) )->getCID();
            dag_syncer_->AddRoute( announced_cid, fresh_peer, makeAddresses( 4494 ) );
        }
        EXPECT_TRUE( dag_syncer_->GetPeerStatsSnapshot().empty() )
            << "AddRoute (announcement) created a stats entry";

        // A verified event on a DIFFERENT peer creates that peer's entry -
        // and only that peer's.
        ASSERT_TRUE(
            serveBlockFromPeer( makeLeafNode( "announce-serve-payload" ), other_peer, 4495 ).has_value() );
        {
            const auto stats = dag_syncer_->GetPeerStatsSnapshot();
            ASSERT_EQ( stats.size(), 1 );
            EXPECT_EQ( stats.begin()->first, 1 ) << "the entry belongs to the served peer, not the announced peer";
            EXPECT_EQ( stats.begin()->second.dial_attempts, 1 );
            EXPECT_EQ( stats.begin()->second.blocks_served, 1 );
            EXPECT_EQ( stats.begin()->second.dial_failures, 0 );
        }

        // More announcements: the fresh peer STILL has no entry and the
        // served peer's entry is unchanged.
        const auto more_cid = makeLeafNode( "announce-more-payload" )->getCID();
        dag_syncer_->AddRoute( more_cid, fresh_peer, makeAddresses( 4496 ) );
        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 );
        EXPECT_EQ( stats.begin()->first, 1 );
        EXPECT_EQ( stats.begin()->second.dial_attempts, 1 );
        EXPECT_EQ( stats.begin()->second.blocks_served, 1 );
        EXPECT_EQ( stats.begin()->second.dial_failures, 0 );
    }

    // REL-01 (P6 asymmetry fix): a peer's FIRST verified event creates its
    // stats entry - here a fake-issued request (RecordPeerDialAttempt level)
    // on a fresh peer, with the other counters zeroed.
    TEST_F( GraphsyncDAGSyncerTest, FirstEventCreatesStatsEntry )
    {
        const auto node = makeLeafNode( "first-event-payload" );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0xB7 );
        dag_syncer_->AddRoute( cid, peer, makeAddresses( 4497 ) );

        std::atomic<bool>       done{ false };
        boost::optional<NodeResult> result;
        {
            ThreadJoinGuard guard( std::thread( [&]() { result = dag_syncer_->getNode( cid ); done = true; } ) );
            // The FIRST verified event: the request issuance itself.
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "request never issued";
            {
                const auto stats = dag_syncer_->GetPeerStatsSnapshot();
                ASSERT_EQ( stats.size(), 1 ) << "the first verified event must create the entry (P6 asymmetry fix)";
                EXPECT_EQ( stats.begin()->first, 0 );
                EXPECT_EQ( stats.begin()->second.dial_attempts, 1 );
                EXPECT_EQ( stats.begin()->second.dial_failures, 0 );
                EXPECT_EQ( stats.begin()->second.blocks_served, 0 );
            }
            // Terminal completion with no delivered block: the entry keeps
            // its first-event shape (no dial failure counted - only a
            // per-CID suppression, which never touches the stats table).
            fake_graphsync_->completeRequest( cid );
        }
        ASSERT_TRUE( result.has_value() && result.value().has_failure() );

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 );
        EXPECT_EQ( stats.begin()->second.dial_attempts, 1 );
        EXPECT_EQ( stats.begin()->second.dial_failures, 0 );
        EXPECT_EQ( stats.begin()->second.blocks_served, 0 );
    }

    // REL-01 (SC#3, D-06): decay is lazy on-read and fully deterministic
    // under the injected clock - a mixed peer (one failure, one serve, equal
    // weight) scores exactly 0.5, and as the ManualClock advances toward and
    // past the idle horizon the stale failure decays while the re-observed
    // serve stays fresh, so the score rises monotonically. No wall-clock
    // waits anywhere: every timestamp comes from the ManualClock.
    TEST_F( GraphsyncDAGSyncerTest, StatsDecayMonotonicUnderManualClock )
    {
        const auto serve_node = makeLeafNode( "decay-serve-payload" );
        const auto fail_node  = makeLeafNode( "decay-fail-payload" );
        const auto peer       = makePeerId( 0xB1 );
        seedFailureThenServeOnSamePeer( serve_node, fail_node, peer, 4471, 4472 );
        // Registry key 0: the first AddRoute inside the seed helper.
        const GraphsyncDAGSyncer::PeerKey peer_key = 0;

        // One dial failure and one served block, both at the frozen clock:
        // equal weight -> exactly 0.5.
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( peer_key ), 0.5 );

        // Decay steps: each advances the clock a quarter horizon, then
        // re-serves the peer AT the current clock so last_serve stays
        // fresh while last_dial_failure ages - the failure's decayed
        // weight shrinks, the serve's accumulates.
        double       previous_score = 0.5;
        size_t       strict_rises   = 0;
        const auto   quarter        = statsIdleHorizon() / 4;
        for ( int step = 1; step <= 5; ++step )
        {
            clock_.advance( quarter );
            const auto step_node = makeLeafNode( "decay-step-" + std::to_string( step ) );
            ASSERT_TRUE( serveBlockFromPeer( step_node, peer, 4471 ).has_value() )
                << "re-serve cycle failed at decay step " << step;
            const double score = dag_syncer_->ReliabilityScore( peer_key );
            EXPECT_GE( score, previous_score ) << "score regressed at decay step " << step;
            if ( score > previous_score )
            {
                ++strict_rises;
            }
            previous_score = score;
        }
        EXPECT_GE( strict_rises, 1 ) << "score never rose while the stale failure decayed";
        EXPECT_GT( previous_score, 0.5 ) << "the decayed failure never outweighed the fresh serve";
    }

    // REL-01 (D-04/D-05): stats-only idle retention. An entry with no
    // verified event past kStatsIdleHorizon is dropped by SweepStaleStats
    // (routing_ and peer_registry_ untouched); an entry refreshed inside the
    // horizon survives the same sweep.
    TEST_F( GraphsyncDAGSyncerTest, IdleEntryReapedPastHorizon )
    {
        const auto peer_x = makePeerId( 0xB2 );
        const auto peer_y = makePeerId( 0xB3 );

        // Two entries at the frozen clock (registry keys 0 and 1).
        ASSERT_TRUE( serveBlockFromPeer( makeLeafNode( "idle-x-payload" ), peer_x, 4481 ).has_value() );
        ASSERT_TRUE( serveBlockFromPeer( makeLeafNode( "idle-y-payload" ), peer_y, 4482 ).has_value() );
        ASSERT_EQ( dag_syncer_->GetPeerStatsSnapshot().size(), 2 );

        // Advance 2/3 of the horizon (30 min: inside), refresh Y's entry.
        clock_.advance( statsIdleHorizon() * 2 / 3 );
        ASSERT_TRUE(
            serveBlockFromPeer( makeLeafNode( "idle-y-refresh-payload" ), peer_y, 4483 ).has_value() );

        // Another 30 min: X is now idle 60 min (past the 45 min horizon),
        // Y's refresh is 30 min old (inside it).
        clock_.advance( statsIdleHorizon() * 2 / 3 );
        dag_syncer_->SweepStaleStats();

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 ) << "the sweep must drop exactly the stale entry";
        EXPECT_EQ( stats.begin()->first, 1 ) << "the surviving entry must be the refreshed one (peer Y)";
        EXPECT_EQ( stats.begin()->second.blocks_served, 2 ) << "the refreshed entry lost its history";
    }

    // REL-01 (SC#3): a successful connection does NOT zero a peer's failure
    // history - RecordPeerServed bumps blocks_served only, so dial_failures
    // survives alongside the serve credit.
    TEST_F( GraphsyncDAGSyncerTest, SuccessDoesNotZeroFailureHistory )
    {
        const auto peer = makePeerId( 0xB4 );
        seedFailureThenServeOnSamePeer(
            makeLeafNode( "sz-serve-payload" ), makeLeafNode( "sz-fail-payload" ), peer, 4491, 4492 );

        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 );
        const auto &peer_stats = stats.at( 0 );
        EXPECT_EQ( peer_stats.dial_failures, 1 )
            << "a successful serve zeroed the failure history (SC#3)";
        EXPECT_EQ( peer_stats.blocks_served, 1 );
        EXPECT_EQ( peer_stats.dial_attempts, 2 ) << "both the serve request and the failure request dialed the peer";
    }

    // REL-01 (SC#3): neutral-mid ranking semantics. A peer with no history
    // has NO entry and scores exactly 0.5 without creating one (reads are
    // pure); an all-zero entry also scores 0.5; a failures-only peer scores
    // 0.0 (below every unknown); a serves-only peer scores 1.0 (above every
    // unknown).
    TEST_F( GraphsyncDAGSyncerTest, NoHistoryPeerRanksNeutralMid )
    {
        // No entry: neutral-mid, and the read is pure (no entry created).
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( 998 ), 0.5 );
        EXPECT_TRUE( dag_syncer_->GetPeerStatsSnapshot().empty() ) << "a score read created an entry";

        // All-zero counters: also neutral-mid. No public surface creates
        // an all-zero entry, so seed one directly through the test
        // friendship - the read purity is what this case pins.
        seedZeroEntryStats( 999 );
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( 999 ), 0.5 );

        // Failures-only (registry key 0): exactly 0.0 - below every unknown.
        const auto bad_peer = makePeerId( 0xB8 );
        const auto bad = failConnectionFromPeer( makeLeafNode( "neutral-bad-payload" ), bad_peer, 4498 );
        ASSERT_TRUE( bad.has_failure() );
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( 0 ), 0.0 );

        // Serves-only (registry key 1): exactly 1.0 - above every unknown.
        const auto good_peer = makePeerId( 0xB9 );
        ASSERT_TRUE(
            serveBlockFromPeer( makeLeafNode( "neutral-good-payload" ), good_peer, 4499 ).has_value() );
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( 1 ), 1.0 );
    }

    // REL-02 (SC#4): route candidates are ordered by demonstrated
    // reliability before the failover loop. Peer A carries a verified dial
    // failure (blacklisted, then released by the guard's flat override so
    // IsOnBlackList's expiry branch frees it for retry within the test
    // window); peer B carries a verified serve. Route arrival order
    // [A, B] must be REQUESTED [B, A] - the proven peer first. Both
    // requests fail with a non-blacklisting terminal (RS_TIMEOUT) so both
    // dial attempts appear in the log. Deterministic across repeated runs:
    // 0.0 vs 1.0 is a strict ordering (stable_sort's arrival-order
    // tie-break only matters for equal scores).
    TEST_F( GraphsyncDAGSyncerTest, OrderingPrefersProvenPeer )
    {
        // Flat 100 ms backoff for A's release: the clock advance below the
        // walk carries the release deterministically past the override (the
        // expiry branch of IsOnBlackList frees the peer for retry - the
        // 02-01 conversion of the old CV-paced wall-time release).
        BlacklistBackoffGuard backoff_guard( 100 );

        const auto peer_a = makePeerId( 0xC1 );
        const auto peer_b = makePeerId( 0xC2 );

        // Seed: A = verified dial failure, B = verified serve.
        const auto failed =
            failConnectionFromPeer( makeLeafNode( "ordering-bad-payload" ), peer_a, 4451 );
        ASSERT_TRUE( failed.has_failure() );
        ASSERT_TRUE(
            serveBlockFromPeer( makeLeafNode( "ordering-good-payload" ), peer_b, 4452 ).has_value() );

        // The ranking the sort must consume: A failures-only (0.0), B
        // serves-only (1.0).
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( 0 ), 0.0 );
        EXPECT_DOUBLE_EQ( dag_syncer_->ReliabilityScore( 1 ), 1.0 );

        // The ordering fetch: route arrival order [A, B].
        const auto node_o = makeLeafNode( "ordering-payload" );
        const auto cid_o  = node_o->getCID();
        dag_syncer_->AddRoute( cid_o, peer_a, makeAddresses( 4451 ) );
        dag_syncer_->AddRoute( cid_o, peer_b, makeAddresses( 4452 ) );

        // A's release (02-01): the flat override window is carried past on
        // the injected clock so the failover dial's admission gate finds the
        // entry expired - previously the ~100 ms CV-paced walk cycles held
        // the release past the override on wall time.
        clock_.advance( std::chrono::milliseconds( 150 ) );

        std::atomic<bool>       done{ false };
        boost::optional<NodeResult> result;
        {
            ThreadJoinGuard guard( std::thread( [&]() { result = dag_syncer_->getNode( cid_o ); done = true; } ) );
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_o ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "ordering walk: the first request never issued";
            EXPECT_EQ( requestPeersFor( cid_o ).at( 0 ).toBase58(), peer_b.toBase58() )
                << "the proven peer was not requested first";
            fake_graphsync_->failRequest( cid_o, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
            // Failover to A: its released blacklist gate must admit the
            // dial (advisory ordering never vetoes the release).
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_o ) >= 2; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "ordering walk: the known-bad peer was never dialed (skipped by a gate)";
            fake_graphsync_->failRequest( cid_o, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
        }
        ASSERT_TRUE( result.has_value() && result.value().has_failure() );

        const auto order = requestPeersFor( cid_o );
        ASSERT_EQ( order.size(), 2 );
        EXPECT_EQ( order.at( 0 ).toBase58(), peer_b.toBase58() ) << "request log order must be [B, A]";
        EXPECT_EQ( order.at( 1 ).toBase58(), peer_a.toBase58() );
    }

    // REL-02 (SC#4): neutral-mid ranks strictly between proven-good and
    // known-bad. Route arrival order [bad, unknown, good]: the request log
    // must show the good peer first, the unknown peer second, the bad peer
    // last. The unknown peer has no stats entry (AddRoute creates none -
    // the announcement-invariance property), so it scores neutral-mid.
    TEST_F( GraphsyncDAGSyncerTest, UnknownPeerRanksBetweenBadAndGood )
    {
        BlacklistBackoffGuard backoff_guard( 100 );

        const auto peer_bad     = makePeerId( 0xD1 );
        const auto peer_unknown = makePeerId( 0xD2 );
        const auto peer_good    = makePeerId( 0xD3 );

        const auto failed =
            failConnectionFromPeer( makeLeafNode( "unknown-bad-payload" ), peer_bad, 4461 );
        ASSERT_TRUE( failed.has_failure() );
        ASSERT_TRUE(
            serveBlockFromPeer( makeLeafNode( "unknown-good-payload" ), peer_good, 4462 ).has_value() );

        // Arrival order [bad, unknown, good] - the unknown peer is only
        // ANNOUNCED (routed, never verified).
        const auto node_o = makeLeafNode( "unknown-payload" );
        const auto cid_o  = node_o->getCID();
        dag_syncer_->AddRoute( cid_o, peer_bad, makeAddresses( 4463 ) );
        dag_syncer_->AddRoute( cid_o, peer_unknown, makeAddresses( 4464 ) );
        dag_syncer_->AddRoute( cid_o, peer_good, makeAddresses( 4465 ) );

        // The bad peer's release (02-01): carried past the flat override on
        // the injected clock so the walk's last-candidate admission gate
        // finds the entry expired (previously wall time carried it).
        clock_.advance( std::chrono::milliseconds( 150 ) );

        std::atomic<bool>       done{ false };
        boost::optional<NodeResult> result;
        {
            ThreadJoinGuard guard( std::thread( [&]() { result = dag_syncer_->getNode( cid_o ); done = true; } ) );
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_o ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) );
            fake_graphsync_->failRequest( cid_o, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_o ) >= 2; },
                                    std::chrono::milliseconds( 5000 ) ) );
            fake_graphsync_->failRequest( cid_o, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_o ) >= 3; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "the bad peer was never dialed (skipped by a gate)";
            fake_graphsync_->failRequest( cid_o, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
        }
        ASSERT_TRUE( result.has_value() && result.value().has_failure() );

        const auto order = requestPeersFor( cid_o );
        ASSERT_EQ( order.size(), 3 );
        EXPECT_EQ( order.at( 0 ).toBase58(), peer_good.toBase58() ) << "proven-good peer must be requested first";
        EXPECT_EQ( order.at( 1 ).toBase58(), peer_unknown.toBase58() )
            << "the unknown peer must rank second (neutral-mid)";
        EXPECT_EQ( order.at( 2 ).toBase58(), peer_bad.toBase58() ) << "known-bad peer must be requested last";
    }

    // CR-04 (01-VERIFICATION.md gap 4): the route sort must consume ONE
    // consistent snapshot - a single GetPeerStatsSnapshot() copy plus a
    // single injected-clock read, scores computed from the retained
    // values, stable_sort over pure pair values. Section 1 pins the count
    // with a counting clock (the pre-fix comparator read the clock once
    // per ReliabilityScore call, at least 2 x (candidates - 1) times);
    // section 2 mutates a candidate's stats from a hammer thread DURING
    // route selection and asserts a valid order (a consistent snapshot
    // cannot produce an inconsistent comparator), then re-runs the same
    // scenario unhammered on FRESH peers and a FRESH target CID for the
    // deterministic [A, B, C] order.
    TEST_F( GraphsyncDAGSyncerTest, OrderingSortConsumesSingleSnapshot )
    {
        BlacklistBackoffGuard backoff_guard( 100 );

        // ---- Section 1: one clock read per sort (the deterministic RED) ----
        const auto peer_bad      = makePeerId( 0x24 );
        const auto peer_unknown1 = makePeerId( 0x25 );
        const auto peer_unknown2 = makePeerId( 0x26 );
        const auto peer_unknown3 = makePeerId( 0x27 );
        const auto peer_good     = makePeerId( 0x28 );

        // Seeding on distinct vehicle CIDs (the fixture's scenario
        // helpers): one proven-good peer (serve cycle), one known-bad peer
        // (connection-failure cycle), three no-history peers. The frozen
        // ManualClock keeps every event's recency at the same instant, so
        // the ranking is exactly [1.0, 0.5, 0.5, 0.5, 0.0].
        ASSERT_TRUE(
            failConnectionFromPeer( makeLeafNode( "ss1-bad-payload" ), peer_bad, 4421 ).has_failure() );
        ASSERT_TRUE(
            serveBlockFromPeer( makeLeafNode( "ss1-good-payload" ), peer_good, 4422 ).has_value() );

        // Arrival order [unknown1, bad, unknown2, good, unknown3].
        const auto node_s1 = makeLeafNode( "ss1-target-payload" );
        const auto cid_s1  = node_s1->getCID();
        dag_syncer_->AddRoute( cid_s1, peer_unknown1, makeAddresses( 4423 ) );
        dag_syncer_->AddRoute( cid_s1, peer_bad, makeAddresses( 4424 ) );
        dag_syncer_->AddRoute( cid_s1, peer_unknown2, makeAddresses( 4425 ) );
        dag_syncer_->AddRoute( cid_s1, peer_good, makeAddresses( 4426 ) );
        dag_syncer_->AddRoute( cid_s1, peer_unknown3, makeAddresses( 4427 ) );

        // The bad peer's release (02-01): carried past the flat override on
        // the injected clock (previously the CV-paced walk cycles carried it
        // on wall time) - the advance does not itself read the clock, so the
        // counting section below stays exact.
        clock_.advance( std::chrono::milliseconds( 150 ) );

        // The counting clock goes in AFTER seeding (the seeds' serve /
        // dial-failure events legitimately read the clock), with the
        // counter reset around the measured getNode.
        installCountingClock();
        resetClockInvocations();

        std::atomic<bool>       done{ false };
        boost::optional<NodeResult> result;
        {
            ThreadJoinGuard guard( std::thread( [&]() { result = dag_syncer_->getNode( cid_s1 ); done = true; } ) );
            for ( size_t request_index = 0; request_index < 5; ++request_index )
            {
                ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_s1 ) >= request_index + 1; },
                                        std::chrono::milliseconds( 5000 ) ) )
                    << "counting-clock walk: candidate " << request_index << " never requested";
                // Non-blacklisting terminal (the OrderingPrefersProvenPeer
                // driver idiom): RS_TIMEOUT records a CID-specific failure
                // only - no BlackListPeer, no RecordPeerDialFailure - so
                // the sort's clock read is the ONLY injected-clock
                // invocation inside getNode.
                fake_graphsync_->failRequest( cid_s1, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
            }
            ASSERT_TRUE( waitUntil( [&]() { return done.load(); }, std::chrono::milliseconds( 5000 ) ) )
                << "counting-clock walk never exhausted the candidates";
        }
        ASSERT_TRUE( result.has_value() && result.value().has_failure() );

        // The injected clock was invoked EXACTLY 7 times, every one accounted
        // for: 1 = the sort's single snapshot read (the CR-04 core); 5 = the
        // RecordCIDFailure epoch reads for the five RS_TIMEOUT walk terminals;
        // 1 = the bad peer's IsOnBlackList admission check - both of those
        // families moved onto the injected clock by the 02-01 timestamp
        // migration. The pre-CR-04 comparator read the clock once per
        // ReliabilityScore call (at least 2 x (5-1) MORE, on top of these
        // seven).
        EXPECT_EQ( clockInvocations(), 7 )
            << "the route sort re-read the injected clock (per-comparison reads, CR-04)";

        const auto order = requestPeersFor( cid_s1 );
        ASSERT_EQ( order.size(), 5 );
        EXPECT_EQ( order.at( 0 ).toBase58(), peer_good.toBase58() ) << "proven-good peer must be requested first";
        EXPECT_EQ( order.at( 1 ).toBase58(), peer_unknown1.toBase58() )
            << "equal-score ties must keep arrival order (first unknown)";
        EXPECT_EQ( order.at( 2 ).toBase58(), peer_unknown2.toBase58() )
            << "equal-score ties must keep arrival order (second unknown)";
        EXPECT_EQ( order.at( 3 ).toBase58(), peer_unknown3.toBase58() )
            << "equal-score ties must keep arrival order (third unknown)";
        EXPECT_EQ( order.at( 4 ).toBase58(), peer_bad.toBase58() ) << "known-bad peer must be requested last";

        // ---- Section 2: concurrent mutation (the semantic guard) ----
        // Plain ManualClock again: the counting wrapper is section 1's
        // instrument only.
        reinstallPlainClock();

        // Candidates: A (2 serves + 1 failure -> 2/3), B (no history -
        // hammered mid-walk), C (1 failure -> 0.0, cannot rise under any
        // mutation).
        const auto peer_a = makePeerId( 0x29 );
        const auto peer_b = makePeerId( 0x2A );
        const auto peer_c = makePeerId( 0x2B );

        ASSERT_TRUE( serveBlockFromPeer( makeLeafNode( "ss2-a-serve-1" ), peer_a, 4431 ).has_value() );
        ASSERT_TRUE( serveBlockFromPeer( makeLeafNode( "ss2-a-serve-2" ), peer_a, 4432 ).has_value() );
        ASSERT_TRUE( failConnectionFromPeer( makeLeafNode( "ss2-a-fail" ), peer_a, 4433 ).has_failure() );
        ASSERT_TRUE( failConnectionFromPeer( makeLeafNode( "ss2-c-fail" ), peer_c, 4434 ).has_failure() );

        const auto node_s2 = makeLeafNode( "ss2-target-payload" );
        const auto cid_s2  = node_s2->getCID();
        dag_syncer_->AddRoute( cid_s2, peer_a, makeAddresses( 4435 ) );
        dag_syncer_->AddRoute( cid_s2, peer_b, makeAddresses( 4436 ) );
        dag_syncer_->AddRoute( cid_s2, peer_c, makeAddresses( 4437 ) );

        // A's and C's releases (02-01): both connection-failure seeds
        // blacklisted their peers; the advance carries both windows past
        // the flat override so the walk's admission gates admit them
        // (previously the CV-paced walk cycles carried the releases).
        clock_.advance( std::chrono::milliseconds( 150 ) );

        // The mutation hammer: serve events for B's registry key land on a
        // background thread while the walk runs (B's score crossing 0.5
        // mid-walk must never reorder a pair inconsistently - one snapshot
        // cannot).
        const auto b_key = peerKeyFor( peer_b );
        ASSERT_TRUE( b_key.has_value() ) << "the hammered peer was never registered";
        std::atomic<bool> stop_hammer{ false };
        {
            // Deadline-bounded so an ASSERT failure in the walk below
            // still joins cleanly (the guard fires).
            ThreadJoinGuard hammer_guard( std::thread( [&]()
            {
                const auto hammer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 10 );
                while ( !stop_hammer.load() && std::chrono::steady_clock::now() < hammer_deadline )
                {
                    hammerServe( *b_key );
                    // Paced only to bound the debug-log volume; the ~1 kHz
                    // cadence still lands hundreds of serve events inside
                    // the walk.
                    std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
                }
            } ) );

            std::atomic<bool>       done2{ false };
            boost::optional<NodeResult> result2;
            {
                ThreadJoinGuard guard2(
                    std::thread( [&]() { result2 = dag_syncer_->getNode( cid_s2 ); done2 = true; } ) );
                for ( size_t request_index = 0; request_index < 3; ++request_index )
                {
                    ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_s2 ) >= request_index + 1; },
                                            std::chrono::milliseconds( 5000 ) ) )
                        << "mutation walk: candidate " << request_index << " never requested";
                    fake_graphsync_->failRequest( cid_s2, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
                }
                ASSERT_TRUE( waitUntil( [&]() { return done2.load(); }, std::chrono::milliseconds( 5000 ) ) )
                    << "mutation walk never exhausted the candidates";
            }
            ASSERT_TRUE( result2.has_value() && result2.value().has_failure() );

            // Join the hammer BEFORE asserting (the sorted order must be
            // final).
            stop_hammer.store( true );
        }

        const auto order2 = requestPeersFor( cid_s2 );
        ASSERT_EQ( order2.size(), 3 )
            << "the concurrent-mutation walk must request every candidate exactly once";
        for ( const auto &requested : order2 )
        {
            const auto base58 = requested.toBase58();
            EXPECT_TRUE( base58 == peer_a.toBase58() || base58 == peer_b.toBase58()
                         || base58 == peer_c.toBase58() )
                << "a peer outside the candidate set was requested";
        }
        // C's score cannot rise under any mutation (failures-only): the
        // first-requested peer is A or B, never C.
        EXPECT_NE( order2.at( 0 ).toBase58(), peer_c.toBase58() )
            << "the failures-only peer was requested first under concurrent mutation";

        // ---- Re-run without the hammer: the deterministic order ----
        // FRESH peers and a FRESH target CID: on reused state the
        // hammer-mutated B sorts first (score 1.0), and the section-2
        // target CID's candidates sit in the 4 s CID_FAILURE_SUPPRESSION
        // window their RS_TIMEOUT walk failures armed.
        const auto peer_a2 = makePeerId( 0x2C );
        const auto peer_b2 = makePeerId( 0x2D );
        const auto peer_c2 = makePeerId( 0x2E );

        ASSERT_TRUE( serveBlockFromPeer( makeLeafNode( "ss2b-a-serve-1" ), peer_a2, 4441 ).has_value() );
        ASSERT_TRUE( serveBlockFromPeer( makeLeafNode( "ss2b-a-serve-2" ), peer_a2, 4442 ).has_value() );
        ASSERT_TRUE( failConnectionFromPeer( makeLeafNode( "ss2b-a-fail" ), peer_a2, 4443 ).has_failure() );
        ASSERT_TRUE( failConnectionFromPeer( makeLeafNode( "ss2b-c-fail" ), peer_c2, 4444 ).has_failure() );

        const auto node_s2b = makeLeafNode( "ss2b-target-payload" );
        const auto cid_s2b  = node_s2b->getCID();
        dag_syncer_->AddRoute( cid_s2b, peer_a2, makeAddresses( 4445 ) );
        dag_syncer_->AddRoute( cid_s2b, peer_b2, makeAddresses( 4446 ) );
        dag_syncer_->AddRoute( cid_s2b, peer_c2, makeAddresses( 4447 ) );

        // A2's and C2's releases (02-01): the same advance idiom as the
        // hammered section - both seeds blacklisted their peers, and the
        // walk must dial all three candidates.
        clock_.advance( std::chrono::milliseconds( 150 ) );

        std::atomic<bool>       done3{ false };
        boost::optional<NodeResult> result3;
        {
            ThreadJoinGuard guard3(
                std::thread( [&]() { result3 = dag_syncer_->getNode( cid_s2b ); done3 = true; } ) );
            for ( size_t request_index = 0; request_index < 3; ++request_index )
            {
                ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_s2b ) >= request_index + 1; },
                                        std::chrono::milliseconds( 5000 ) ) )
                    << "no-mutation re-run: candidate " << request_index << " never requested";
                fake_graphsync_->failRequest( cid_s2b, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
            }
            ASSERT_TRUE( waitUntil( [&]() { return done3.load(); }, std::chrono::milliseconds( 5000 ) ) )
                << "no-mutation re-run never exhausted the candidates";
        }
        ASSERT_TRUE( result3.has_value() && result3.value().has_failure() );

        const auto order3 = requestPeersFor( cid_s2b );
        ASSERT_EQ( order3.size(), 3 );
        EXPECT_EQ( order3.at( 0 ).toBase58(), peer_a2.toBase58() )
            << "no-mutation re-run: A (2 serves vs 1 failure) must lead";
        EXPECT_EQ( order3.at( 1 ).toBase58(), peer_b2.toBase58() )
            << "no-mutation re-run: neutral-mid B must rank second";
        EXPECT_EQ( order3.at( 2 ).toBase58(), peer_c2.toBase58() )
            << "no-mutation re-run: failures-only C must rank last";
    }

    // SC#4 cross-layer timing invariant: the CID-suppression window (4 s)
    // must stay STRICTLY below the failed-root retry base (5 s), or local
    // retries against a sole route no-op (the CID_FAILURE_SUPPRESSION
    // WHY-comment scenario: at 30 s the first two retries at t+5s/t+15s
    // deterministically skip the only route and burn their budget). Both
    // constants are read through the fixture friendship - they are private
    // in their owning classes. The RS_TIMEOUT exclusion from
    // connection-blacklisting is pinned live by RSTimeoutDoesNotBlacklist
    // (plan 01-01) - the live assertion lives there.
    TEST_F( GraphsyncDAGSyncerTest, TimingInvariantsHold )
    {
        EXPECT_LT( cidFailureSuppression(), failedRootRetryBaseDelay() )
            << "CID-suppression must release before the failed-root retry ladder re-attempts "
               "(see the CID_FAILURE_SUPPRESSION comment)";
    }

    // OBS-02/SC#5: a root nobody advertised and a root whose providers all
    // proved dead are ADJACENT-BUT-DISTINCT terminals sharing the getNode
    // terminal site. ROUTE_NOT_FOUND means zero route entries existed (the
    // fetch never had a candidate to try); ALL_ROUTES_EXHAUSTED means routes
    // existed and every candidate was skipped (here: connection-blacklisted)
    // or failed. Both are counted in the job-level skip counters so failure
    // accounting can aggregate them independently - the counter deltas are
    // asserted independent, and the two error values must differ.
    TEST_F( GraphsyncDAGSyncerTest, NoRouteDistinctFromAllRoutesExhausted )
    {
        // ---- Part 1: ZERO route entries -> ROUTE_NOT_FOUND + no_route only ----
        const auto node_unrouted = makeLeafNode( "no-route-payload" );
        const auto cid_unrouted  = node_unrouted->getCID(); // never routed anywhere

        const auto before = dag_syncer_->GetSkipCounters();
        const auto no_route = dag_syncer_->getNode( cid_unrouted );
        ASSERT_TRUE( no_route.has_failure() );
        EXPECT_TRUE( no_route.error() == GraphsyncDAGSyncer::Error::ROUTE_NOT_FOUND );

        const auto after_no_route = dag_syncer_->GetSkipCounters();
        EXPECT_EQ( after_no_route.no_route, before.no_route + 1 );
        EXPECT_EQ( after_no_route.skipped_blacklist, before.skipped_blacklist );
        EXPECT_EQ( after_no_route.skipped_cid_suppression, before.skipped_cid_suppression );
        EXPECT_EQ( after_no_route.budget_exhausted, before.budget_exhausted );
        EXPECT_EQ( after_no_route.in_flight_blocked, before.in_flight_blocked );
        // No candidate existed to dial through: no request was ever issued.
        EXPECT_TRUE( fake_graphsync_->requestLog().empty() );

        // ---- Part 2: routes exist, every candidate connection-blacklisted
        //      -> ALL_ROUTES_EXHAUSTED + the skipped-blacklist counter ----
        const auto node_routed = makeLeafNode( "all-routes-exhausted-payload" );
        const auto cid_routed  = node_routed->getCID();
        const auto dead_peer_a = makePeerId( 0xF1 );
        const auto dead_peer_b = makePeerId( 0xF2 );
        dag_syncer_->AddRoute( cid_routed, dead_peer_a, makeAddresses( 4417 ) );
        dag_syncer_->AddRoute( cid_routed, dead_peer_b, makeAddresses( 4418 ) );
        // Production never-connected backoff (10 s base on the first
        // failure) holds both entries live for the whole test - no guard
        // or clock scripting needed for the skip gates.
        dag_syncer_->AddToBlackList( dead_peer_a );
        dag_syncer_->AddToBlackList( dead_peer_b );

        const auto exhausted = dag_syncer_->getNode( cid_routed );
        ASSERT_TRUE( exhausted.has_failure() );
        EXPECT_TRUE( exhausted.error() == GraphsyncDAGSyncer::Error::ALL_ROUTES_EXHAUSTED )
            << "routes existed but every candidate was skipped - must not report ROUTE_NOT_FOUND: "
            << exhausted.error().message();

        const auto after_exhausted = dag_syncer_->GetSkipCounters();
        // Only Part 2's own class advanced: both candidates were skipped by
        // the connection-blacklist gate.
        EXPECT_EQ( after_exhausted.skipped_blacklist, before.skipped_blacklist + 2 );
        EXPECT_EQ( after_exhausted.no_route, before.no_route + 1 )
            << "the exhausted terminal must not double-count the no-route class";
        EXPECT_EQ( after_exhausted.skipped_cid_suppression, before.skipped_cid_suppression );
        EXPECT_EQ( after_exhausted.budget_exhausted, before.budget_exhausted );
        EXPECT_EQ( after_exhausted.in_flight_blocked, before.in_flight_blocked );
        // Every candidate was skipped before any dial: no request was issued.
        EXPECT_TRUE( fake_graphsync_->requestLog().empty() );

        // The two terminal reasons are distinct error values with distinct
        // category strings (adjacent-but-distinct, OBS-02).
        EXPECT_FALSE( no_route.error() == exhausted.error() );
        EXPECT_NE( no_route.error().message(), exhausted.error().message() );
    }

    // D-03/OBS-02: the GetSkipCounters snapshot surfaces the in-flight-
    // blocked count alongside the other four counters - the job-level
    // aggregation surface the datastore's health snapshot consumes, so
    // zombie frequency is measurable without log forensics.
    TEST_F( GraphsyncDAGSyncerTest, InFlightBlockedSurfacesInJobAccounting )
    {
        const auto node = makeLeafNode( "inflight-accounting-payload" );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0xE9 );
        dag_syncer_->AddRoute( cid, peer, makeAddresses( 4419 ) );

        const auto before = dag_syncer_->GetSkipCounters();
        // Script an IN_PROGRESS zombie: the pre-check blocks before any
        // dial (the one-in-flight guard shape, plan 01).
        fake_graphsync_->setRequestState( cid, FakeGraphsync::RequestState::IN_PROGRESS );
        const auto blocked = dag_syncer_->getNode( cid );
        ASSERT_TRUE( blocked.has_failure() );
        EXPECT_TRUE( blocked.error() == GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED );

        // The snapshot carries the incremented counter next to untouched
        // sibling counters - one pure read of the whole accounting surface.
        const auto counters = dag_syncer_->GetSkipCounters();
        EXPECT_EQ( counters.in_flight_blocked, before.in_flight_blocked + 1 );
        EXPECT_EQ( counters.no_route, before.no_route );
        EXPECT_EQ( counters.skipped_blacklist, before.skipped_blacklist );
        EXPECT_EQ( counters.skipped_cid_suppression, before.skipped_cid_suppression );
        EXPECT_EQ( counters.budget_exhausted, before.budget_exhausted );

        // The blocked attempt never dialed and never blamed (D-01/D-03).
        EXPECT_TRUE( fake_graphsync_->requestLog().empty() );
        const auto snapshot = dag_syncer_->GetBlacklistSnapshot( peer );
        EXPECT_EQ( snapshot.failures, 0 );
        EXPECT_FALSE( snapshot.ever_connected );
    }

    // REL-02 (SC#4, the unfetchability guard): a CID whose SOLE route is a
    // peer that is BOTH connection-blacklisted and CID-suppressed must
    // still be fetched once the suppression (4 s
    // CID_FAILURE_SUPPRESSION expiry) and the backoff release both elapse
    // - with ordering, connection-blacklisting, and CID-suppression all
    // simultaneously active. The sort is advisory-only: it reorders the
    // local candidate copy and can never add a skip or veto a release.
    //
    // Layer construction: getNode #1 fails with a connection-class status
    // (the blacklist layer); once the flat 100 ms backoff releases, a
    // retry fails with a content-class status (the 4 s per-CID suppression
    // layer); the fetch loop then retries until the suppression expires
    // and the sole route is re-dialed. Since the 02-01 timestamp
    // migration, BOTH windows elapse on the injected clock (advance past
    // the flat override, then advance past the 4 s suppression) - zero
    // real-time cost; the deadline-bounded retry loops stay as the safety
    // net.
    TEST_F( GraphsyncDAGSyncerTest, SoleRouteBlacklistedPeerStillFetchable )
    {
        BlacklistBackoffGuard backoff_guard( 100 );

        const auto node = makeLeafNode( "sole-route-payload" );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0xE1 );

        // Layer 1 - the connection blacklist (never-connected ladder,
        // compressed by the guard to a flat 100 ms).
        const auto blacklisted = failConnectionFromPeer( node, peer, 4470 );
        ASSERT_TRUE( blacklisted.has_failure() );
        const auto blacklist_snapshot = dag_syncer_->GetBlacklistSnapshot( peer );
        EXPECT_GE( blacklist_snapshot.failures, 1 ) << "the sole-route peer was never blacklisted";
        EXPECT_FALSE( blacklist_snapshot.ever_connected );

        // The blacklist release (02-01): the flat override window is
        // carried past on the injected clock so the first retry's admission
        // gate finds the entry expired (previously wall time carried the
        // release).
        clock_.advance( std::chrono::milliseconds( 150 ) );

        // Layer 2 - the real CID suppression: retry until the released
        // blacklist lets a request through, then fail it content-class.
        // (The retry loop bounds itself by deadline, not by iteration
        // count; a skipped attempt returns in milliseconds.)
        bool suppression_created = false;
        {
            const auto phase_deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 5 );
            while ( !suppression_created )
            {
                ASSERT_LT( std::chrono::steady_clock::now(), phase_deadline )
                    << "the blacklist never released for the suppression-creating retry";
                const auto          baseline = countRequestsFor( cid );
                std::atomic<bool>   done{ false };
                boost::optional<NodeResult> result;
                {
                    ThreadJoinGuard guard(
                        std::thread( [&]() { result = dag_syncer_->getNode( cid ); done = true; } ) );
                    ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) > baseline || done.load(); },
                                            std::chrono::milliseconds( 1000 ) ) );
                    if ( countRequestsFor( cid ) > baseline )
                    {
                        // The blacklist released: the request re-issued. A
                        // content-class terminal records the per-CID
                        // suppression (4 s, real time).
                        fake_graphsync_->failRequest( cid, FakeGraphsync::ResponseStatusCode::RS_TIMEOUT );
                        suppression_created = true;
                    }
                }
            }
        }
        EXPECT_TRUE( dag_syncer_->ReliabilityScore( 0 ) < 0.5 )
            << "the sole-route peer must rank known-bad while suppressed (ordering is active)";

        // Layer 3 - the fetch: retry until the suppression expires (4 s,
        // carried on the injected clock) AND the backoff window admits the
        // dial, then deliver. The 5 s advance clears both: the suppression
        // recorded at the current clock and the renewed admission window
        // the Layer-2 retry wrote.
        clock_.advance( std::chrono::seconds( 5 ) );
        NodeResult fetch_result = outcome::failure( GraphsyncDAGSyncer::Error::ROUTE_NOT_FOUND );
        bool       fetched      = false;
        {
            const auto fetch_deadline = std::chrono::steady_clock::now() + std::chrono::seconds( 15 );
            while ( !fetched )
            {
                ASSERT_LT( std::chrono::steady_clock::now(), fetch_deadline )
                    << "the CID never became fetchable - ordering+blacklist+suppression "
                       "made it unfetchable";
                const auto          baseline = countRequestsFor( cid );
                std::atomic<bool>   done{ false };
                boost::optional<NodeResult> result;
                {
                    ThreadJoinGuard guard(
                        std::thread( [&]() { result = dag_syncer_->getNode( cid ); done = true; } ) );
                    ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) > baseline || done.load(); },
                                            std::chrono::milliseconds( 1000 ) ) );
                    if ( countRequestsFor( cid ) > baseline )
                    {
                        // Suppression expired and backoff released: the
                        // sole route was re-dialed - fetch it.
                        fake_graphsync_->deliverBlock( cid, node->serialize() );
                        fake_graphsync_->completeRequest( cid );
                        fetched = true;
                    }
                }
                fetch_result = result.value();
            }
        }
        ASSERT_TRUE( fetch_result.has_value() )
            << "the sole-route CID was not fetched after suppression expiry";
        EXPECT_EQ( fetch_result.value()->getCID().toString().value(), cid.toString().value() );

        // The sole-route peer accumulated exactly the one connection
        // failure through the whole scenario (the RS_TIMEOUT retries are
        // content-class - they never blacklist).
        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 1 );
        EXPECT_EQ( stats.at( 0 ).dial_failures, 1 );
    }

    // SC#3/D-16 (02-02): the unit-layer ground-truth scenario - every
    // expected counter value is DERIVED from the scripted fake-seam
    // mechanics, so a counter that drifted by even one scripted event
    // fails loudly. Three scripted parts over three distinct CIDs:
    // (F) one dead dial plus failover to one live dial and one serve,
    // (N) one no-route lookup, (I) one in-flight-blocked pre-check.
    // Asserted with == on every surface - per-peer stats, blacklist
    // snapshots, and all five skip counters - through the pure-read
    // accessors only (never IsOnBlackList, whose expiry branch mutates
    // the entry it observes; D-16/T-02-04). The ManualClock stays frozen
    // for the whole scenario: no window ever gates a later part (the
    // parts use distinct CIDs and distinct peers), so zero clock
    // advances and zero wall-time margins are needed.
    TEST_F( GraphsyncDAGSyncerTest, GroundTruthScenarioExactCounts )
    {
        // ---- Part 1 (CID F): failover - 1 dead dial, 1 live dial, 1 serve ----
        // The FailoverCreditLivePeerServed staging: routes ordered
        // [dead, live] (AddRoute order assigns registry keys 0 and 1),
        // the dead peer's request fails RS_CANNOT_CONNECT (FAILED state
        // + terminal notify so the blacklist path runs), then the live
        // peer's block is armed-and-delivered and its request completed.
        auto       failover_node = makeLeafNode( "ground-truth-failover-payload" );
        const auto cid_f          = failover_node->getCID();

        const auto dead_peer_id = makePeerId( 0xD4 );
        const auto live_peer_id = makePeerId( 0xD5 );
        dag_syncer_->AddRoute( cid_f, dead_peer_id, makeAddresses( 4481 ) );
        dag_syncer_->AddRoute( cid_f, live_peer_id, makeAddresses( 4482 ) );

        std::atomic<bool>      failover_done{ false };
        boost::optional<NodeResult> failover_result;
        {
            ThreadJoinGuard join_guard( std::thread( [&]()
                                                     {
                                                         failover_result = dag_syncer_->getNode( cid_f );
                                                         failover_done   = true;
                                                     } ) );

            // Dead peer attempted first: one request, then the
            // connection-class terminal.
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_f ) >= 1; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "ground truth: dead peer request never issued";
            ASSERT_EQ( requestPeersFor( cid_f ).front().toBase58(), dead_peer_id.toBase58() );
            fake_graphsync_->failRequest( cid_f, FakeGraphsync::ResponseStatusCode::RS_CANNOT_CONNECT );

            // Failover reaches the live peer: deliver and complete.
            ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid_f ) >= 2; },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "ground truth: live peer request never issued";
            ASSERT_EQ( requestPeersFor( cid_f ).back().toBase58(), live_peer_id.toBase58() );
            fake_graphsync_->deliverBlock( cid_f, failover_node->serialize() );
            fake_graphsync_->completeRequest( cid_f );

            ASSERT_TRUE( waitUntil( [&]() { return failover_done.load(); },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "ground truth: failover getNode never returned";
        }
        ASSERT_TRUE( failover_result.has_value() && failover_result.value().has_value() )
            << "ground truth: the failover fetch must return its block";

        // ---- Part 2 (CID N): no-route - zero route entries, no dial ----
        auto       no_route_node = makeLeafNode( "ground-truth-no-route-payload" );
        const auto cid_n          = no_route_node->getCID(); // never routed anywhere
        const auto no_route       = dag_syncer_->getNode( cid_n );
        ASSERT_TRUE( no_route.has_failure() );
        EXPECT_TRUE( no_route.error() == GraphsyncDAGSyncer::Error::ROUTE_NOT_FOUND );

        // ---- Part 3 (CID I): in-flight pre-check - blocked before any dial ----
        auto       inflight_node = makeLeafNode( "ground-truth-inflight-payload" );
        const auto cid_i          = inflight_node->getCID();
        const auto third_peer_id  = makePeerId( 0xD6 );
        dag_syncer_->AddRoute( cid_i, third_peer_id, makeAddresses( 4483 ) );
        // The vendored one-in-flight guard shape: an IN_PROGRESS request
        // for this CID blocks the fetch before any dial.
        fake_graphsync_->setRequestState( cid_i, FakeGraphsync::RequestState::IN_PROGRESS );
        const auto blocked = dag_syncer_->getNode( cid_i );
        ASSERT_TRUE( blocked.has_failure() );
        EXPECT_TRUE( blocked.error() == GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED );

        // ---- The assertion block: every counter surface, all == ----
        // requestLog (per-CID counting, never the global log size - the
        // plan 01-01 lesson):
        ASSERT_EQ( countRequestsFor( cid_f ), 2U )
            << "F: staging - one dead dial plus one failover dial";
        ASSERT_EQ( countRequestsFor( cid_n ), 0U ) << "N: staging - no candidate existed to dial";
        ASSERT_EQ( countRequestsFor( cid_i ), 0U ) << "I: staging - the pre-check blocked before any dial";
        const auto cid_f_peers = requestPeersFor( cid_f );
        ASSERT_EQ( cid_f_peers.size(), 2U );
        EXPECT_EQ( cid_f_peers.front().toBase58(), dead_peer_id.toBase58() )
            << "F: the dead route-first entry was attempted first";
        EXPECT_EQ( cid_f_peers.back().toBase58(), live_peer_id.toBase58() )
            << "F: the failover reached the live route entry";

        // Per-peer stats: the registry assigns keys in AddRoute order
        // (dead key 0, live key 1, third peer key 2), but the first stats
        // EVENT creates the entry - the never-dialed third peer owns no
        // entry even though its route registered the key.
        const auto stats = dag_syncer_->GetPeerStatsSnapshot();
        ASSERT_EQ( stats.size(), 2U ) << "only the two dialed peers own stats entries";
        const auto &dead_stats = stats.at( 0 );
        EXPECT_EQ( dead_stats.dial_attempts, 1U ) << "dead: one scripted dial (F's first request)";
        EXPECT_EQ( dead_stats.dial_failures, 1U ) << "dead: one scripted RS_CANNOT_CONNECT terminal";
        EXPECT_EQ( dead_stats.blocks_served, 0U ) << "dead: the failed request never delivered a block";
        const auto &live_stats = stats.at( 1 );
        EXPECT_EQ( live_stats.dial_attempts, 1U ) << "live: one scripted dial (F's failover request)";
        EXPECT_EQ( live_stats.dial_failures, 0U ) << "live: its request completed successfully";
        EXPECT_EQ( live_stats.blocks_served, 1U )
            << "live: one scripted deliverBlock on the armed request";
        EXPECT_EQ( stats.count( 2 ), 0U )
            << "third peer: the pre-check blocked before any stats event could create an entry";

        // Blacklist snapshots (pure copies - never IsOnBlackList, whose
        // expiry branch mutates the entry it observes):
        const auto dead_snapshot = dag_syncer_->GetBlacklistSnapshot( dead_peer_id );
        EXPECT_EQ( dead_snapshot.failures, 1U )
            << "dead: one BlackListPeer call from the single connection-class failure";
        EXPECT_FALSE( dead_snapshot.ever_connected ) << "dead: the dial never succeeded";
        EXPECT_EQ( dead_snapshot.backoff_attempts, 0U )
            << "backoff_attempts is 0 by derivation, not 1: AddToBlackList's emplace constructs "
               "the entry with failures = 1 while the BlacklistEntry constructor initializes "
               "backoff_attempts = 0, and the ONLY increment site is IsOnBlackList's "
               "timeout-expiry branch - never reached here (a single RS_CANNOT_CONNECT creates "
               "a fresh entry; the frozen clock leaves now - timestamp == 0, never past the 10 s "
               "never-connected window; no post-admission IsOnBlackList(dead) observation runs "
               "in this scenario; GetBlacklistSnapshot is a pure copy that cannot bump the "
               "counter even after later clock advances)";
        const auto live_snapshot = dag_syncer_->GetBlacklistSnapshot( live_peer_id );
        EXPECT_EQ( live_snapshot.failures, 0U ) << "live: the default snapshot - never blacklisted";
        EXPECT_FALSE( live_snapshot.ever_connected ) << "live: the default snapshot - never blamed";
        const auto third_snapshot = dag_syncer_->GetBlacklistSnapshot( third_peer_id );
        EXPECT_EQ( third_snapshot.failures, 0U )
            << "third peer: accounting, never blame (D-03) - the pre-check never dialed it";
        EXPECT_FALSE( third_snapshot.ever_connected ) << "third peer: the default snapshot";

        // All five skip counters - a drift in ANY class fails the test:
        const auto skip_counters = dag_syncer_->GetSkipCounters();
        EXPECT_EQ( skip_counters.no_route, 1U ) << "N: one zero-route getNode terminal";
        EXPECT_EQ( skip_counters.in_flight_blocked, 1U )
            << "I: one scripted IN_PROGRESS pre-check observation";
        EXPECT_EQ( skip_counters.skipped_blacklist, 0U )
            << "no candidate was skipped by the connection-blacklist gate (F dialed both)";
        EXPECT_EQ( skip_counters.skipped_cid_suppression, 0U )
            << "no content-class failure was recorded (F's terminal is connection-class)";
        EXPECT_EQ( skip_counters.budget_exhausted, 0U )
            << "no fetch reached the total fetch budget";
    }
} // namespace sgns::crdt
