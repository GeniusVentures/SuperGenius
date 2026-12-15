/**
 * @file       crdt_datastore_sync_health_test.cpp
 * @brief      Job-level observability unit suite for CrdtDatastore
 *             (dagsync-reliability plan 01-03, OBS-01/OBS-02).
 *
 * Fixture recipe: one GossipPubSub per fixture supplies the real libp2p
 * host GraphsyncDAGSyncer::StartSync requires; an in-memory
 * IpfsDatastore, the FakeGraphsync double, and the ManualClock injected
 * through the trailing SteadyClockFn constructor parameter complete the
 * dagsyncer seam (the plan 01-01 unit-half recipe). The datastore itself
 * rides a real rocksdb (the crdt_datastore_test.cpp shape) plus a
 * CRDTMirrorBroadcaster; external root-CID fetches are driven exactly
 * the way a remote peer's announcement arrives - a CRDTBroadcast
 * injected through a mirror-broadcaster pair so the public
 * Broadcast -> Next -> HandleCIDBroadcast -> EnqueueRootCID path runs
 * end to end.
 *
 * Determinism: the ManualClock owns the rollup cadence (the worker
 * loop's rollup gate reads the dagsyncer's GetSteadyClockNow) and, since
 * the 02-01 timestamp migration, the blacklist/CID-failure expiry windows
 * - RollupEmitsOnCadence and GetSyncHealthPureSnapshot advance the clock
 * rather than sleeping. The only real-time cost is the 500 ms worker
 * ticks (bounded by ASSERT_WAIT_FOR_CONDITION). No production constant is
 * shortened.
 */

#include <chrono>
#include <gtest/gtest.h>

// Boost.Asio must come before anything that pulls <windows.h>
// (testutil/wait_condition.hpp -> color_support.hpp), or WinSock.h (v1)
// precedes WinSock2.h and boost/asio/detail/socket_types.hpp errors out -
// the same ordering discipline graphsync_dagsyncer_test.cpp applies.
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

#include <storage/rocksdb/rocksdb.hpp>

#include "crdt/crdt_datastore.hpp"
#include "crdt/crdt_options.hpp"
#include "crdt/proto/bcast.pb.h"
#include "base/buffer.hpp"
#include "testutil/remove_all.hpp"

#include "crdt_mirror_broadcaster.hpp"
#include "../graphsync/blacklist_backoff_guard.hpp"
#include "../graphsync/fake_graphsync.hpp"
#include "../graphsync/manual_clock.hpp"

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
    /// hanging it (the graphsync suite's idiom).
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
    class CrdtDatastoreSyncHealthTest : public ::testing::Test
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
            auto loggerDataStore = sgns::base::createLogger( "CrdtDatastore", "" );
            loggerDataStore->set_level( spdlog::level::err );
            auto loggerDAGSyncer = sgns::base::createLogger( "GraphsyncDAGSyncer", "" );
            loggerDAGSyncer->set_level( spdlog::level::err );
        }

        static void TearDownTestSuite() {}

        void SetUp() override
        {
            test::removeAllWithRetry( databasePath_ );
            storage::rocksdb::Options options;
            options.create_if_missing = true; // intentionally
            auto result               = storage::rocksdb::create( databasePath_, options );
            if ( !result )
            {
                throw std::invalid_argument( result.error().message() );
            }
            db_ = std::move( result.value() );

            pubsub_ = std::make_shared<sgns::ipfs_pubsub::GossipPubSub>();
            auto start_future = pubsub_->Start( 0, {} );
            std::chrono::milliseconds startup_duration( 0 );
            ASSERT_WAIT_FOR_CONDITION(
                [&start_future]()
                {
                    return start_future.wait_for( std::chrono::milliseconds( 0 ) ) == std::future_status::ready;
                },
                std::chrono::milliseconds( 10000 ),
                "GossipPubSub host startup failed",
                &startup_duration );
            ASSERT_TRUE( !start_future.get() ) << "GossipPubSub Start returned an error";

            block_datastore_ = std::make_shared<ipfs_lite::ipfs::InMemoryDatastore>();
            fake_graphsync_  = std::make_shared<FakeGraphsync>();
            dag_syncer_      = std::make_shared<GraphsyncDAGSyncer>(
                block_datastore_, fake_graphsync_, pubsub_->GetHost(), clock_.toFn() );
            ASSERT_TRUE( dag_syncer_->StartSync() )
                << "StartSync must succeed with the fake graphsync and the real host";

            broadcaster_ = std::make_shared<CRDTMirrorBroadcaster>();
            // The sender half injects announcements into the datastore's
            // broadcaster queue exactly as a remote peer's mirror would.
            sender_ = std::make_shared<CRDTMirrorBroadcaster>();
            sender_->SetMirrorCounterPart( broadcaster_ );

            crdt_datastore_ = CrdtDatastore::New( db_,
                                                  HierarchicalKey( "/namespace" ),
                                                  dag_syncer_,
                                                  broadcaster_,
                                                  CrdtOptions::DefaultOptions() );
            ASSERT_NE( crdt_datastore_, nullptr ) << "CrdtDatastore::New returned null";
            // HandleCIDBroadcast + rebroadcast threads: the public Start()
            // path a production node runs.
            crdt_datastore_->Start();
        }

        void TearDown() override
        {
            if ( crdt_datastore_ )
            {
                // Close stops the DAG workers AND the dagsyncer itself
                // (CancelAndCloseNow -> Stop + StopSync after the drain).
                crdt_datastore_->Close();
                crdt_datastore_ = nullptr;
            }
            if ( dag_syncer_ )
            {
                dag_syncer_->Stop();
            }
            dag_syncer_.reset();
            fake_graphsync_.reset();
            sender_.reset();
            broadcaster_.reset();
            if ( pubsub_ )
            {
                pubsub_->Stop();
            }
            pubsub_.reset();
            db_ = nullptr;
        }

        /// @brief Leaf node helper - CID and raw bytes round-trip through the
        ///        dagsyncer's createFromString path.
        std::shared_ptr<ipfs_lite::ipld::IPLDNode> makeLeafNode( const std::string &content )
        {
            return ipfs_lite::ipld::IPLDNodeImpl::createFromString( content );
        }

        /// @brief Injects one external root-CID announcement: the public
        ///        Broadcast -> Next -> HandleCIDBroadcast -> EnqueueRootCID
        ///        chain a remote peer's broadcast drives.
        void announceRootCID( const CID &cid )
        {
            pb::CRDTBroadcast announcement;
            announcement.add_heads()->set_cid( cid.toString().value() );
            base::Buffer encoded;
            encoded.put( announcement.SerializeAsString() );
            ASSERT_TRUE( sender_->Broadcast( encoded, "sync-health" ).has_value() );
        }

        /// @brief Full successful fetch cycle on the DAGSYNCER (not the
        ///        datastore): route, getNode on a worker thread, delivered
        ///        block, terminal completion - the serve seeds a per-peer
        ///        stats entry with last_serve at the ManualClock's now.
        /// @return the getNode result.
        outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> serveBlockFromPeer(
            const std::shared_ptr<ipfs_lite::ipld::IPLDNode> &node,
            const GraphsyncDAGSyncer::PeerId                &peer,
            uint16_t                                         port )
        {
            const auto    cid = node->getCID();
            using NodeResult  = outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>;
            dag_syncer_->AddRoute( cid, peer, makeAddresses( port ) );
            std::atomic<bool>        done{ false };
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

        /// Requests issued for @p cid so far (per-CID counting, the plan
        /// 01-01 lesson).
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

        ManualClock clock_;

        const std::string                                        databasePath_ = "supergenius_crdt_sync_health_test";
        std::shared_ptr<sgns::ipfs_pubsub::GossipPubSub>         pubsub_;
        std::shared_ptr<ipfs_lite::ipfs::InMemoryDatastore>      block_datastore_;
        std::shared_ptr<FakeGraphsync>                           fake_graphsync_;
        std::shared_ptr<GraphsyncDAGSyncer>                      dag_syncer_;
        std::shared_ptr<CRDTMirrorBroadcaster>                   broadcaster_;
        std::shared_ptr<CRDTMirrorBroadcaster>                   sender_;
        std::shared_ptr<storage::rocksdb>                        db_;
        std::shared_ptr<CrdtDatastore>                           crdt_datastore_;
    };

    // OBS-02: the failure record retains the job-level reason - ALL_ROUTES_
    // EXHAUSTED (routes existed, every candidate skipped) on the first
    // failure, then ROUTE_NOT_FOUND (routes removed) on the second; the
    // repeated failure updates the record in place: attempts incremented,
    // reason updated, first_failure preserved.
    TEST_F( CrdtDatastoreSyncHealthTest, FailureRecordRetainsReasonAndAttempts )
    {
        const auto node      = makeLeafNode( "failure-record-payload" );
        const auto cid       = node->getCID();
        const auto dead_peer = makePeerId( 0xA1 );
        dag_syncer_->AddRoute( cid, dead_peer, makeAddresses( 4601 ) );
        // Production never-connected backoff (10 s base) keeps the entry
        // live through the whole test - no guard or clock scripting needed.
        dag_syncer_->AddToBlackList( dead_peer );

        announceRootCID( cid );
        std::chrono::milliseconds waited( 0 );
        ASSERT_WAIT_FOR_CONDITION(
            [&]()
            {
                const auto                health = crdt_datastore_->GetSyncHealth();
                const auto                it     = health.failure_records.find( cid );
                return it != health.failure_records.end() && it->second.attempts >= 1;
            },
            std::chrono::milliseconds( 10000 ),
            "first failure record never landed",
            &waited );

        std::chrono::steady_clock::time_point captured_first_failure{};
        {
            const auto health = crdt_datastore_->GetSyncHealth();
            const auto &record = health.failure_records.at( cid );
            EXPECT_TRUE( record.error ) << "the record must carry a concrete reason";
            EXPECT_EQ( record.error.message(),
                       std::string( "All routes to the CID were exhausted (every candidate was skipped or failed)" ) )
                << "the retained reason is the ALL_ROUTES_EXHAUSTED category string";
            EXPECT_EQ( record.attempts, 1 );
            EXPECT_NE( record.first_failure, std::chrono::steady_clock::time_point{} )
                << "first_failure must be a valid timestamp";
            captured_first_failure = record.first_failure;
        }

        // Routes removed: a local addNode is the production route-erasure
        // site (EraseRoute on success); removeNode then clears the stored
        // block so the re-delivered root must route again - and finds
        // nothing (ROUTE_NOT_FOUND, the no-entry terminal).
        ASSERT_TRUE( dag_syncer_->addNode( node ).has_value() );
        ASSERT_TRUE( dag_syncer_->removeNode( cid ).has_value() );
        announceRootCID( cid );
        ASSERT_WAIT_FOR_CONDITION(
            [&]()
            {
                const auto                health = crdt_datastore_->GetSyncHealth();
                const auto                it     = health.failure_records.find( cid );
                return it != health.failure_records.end() && it->second.attempts >= 2;
            },
            std::chrono::milliseconds( 10000 ),
            "second failure record never landed",
            &waited );

        {
            const auto  health = crdt_datastore_->GetSyncHealth();
            const auto &record = health.failure_records.at( cid );
            EXPECT_EQ( record.attempts, 2 );
            EXPECT_EQ( record.error.message(), std::string( "No route to find the CID" ) )
                << "the reason must be updated to the latest failure's";
            EXPECT_EQ( record.first_failure, captured_first_failure )
                << "first_failure must be preserved across repeated failures";
        }
    }

    // OBS-02: a root given up after MAX_FAILED_ROOT_RETRIES (8) lands in the
    // explicit GIVEN_UP terminal state - distinguishable from FAILED
    // (still-retrying) - with a monotonic give-up counter; a tenth failure
    // of a DIFFERENT CID leaves the first untouched.
    TEST_F( CrdtDatastoreSyncHealthTest, GiveUpSetsTerminalStateAndCounter )
    {
        const auto node = makeLeafNode( "give-up-payload" );
        const auto cid  = node->getCID(); // never routed, never stored

        // Nine ladder attempts: the 9th exceeds MAX_FAILED_ROOT_RETRIES.
        for ( int attempt = 0; attempt < 9; ++attempt )
        {
            CrdtDatastore::ScheduleFailedRootRetryForTest( *crdt_datastore_, cid );
        }

        auto status = crdt_datastore_->GetJobStatus( cid );
        ASSERT_TRUE( status.has_value() ) << "the given-up terminal must read as a job status";
        EXPECT_EQ( status.value(), CrdtDatastore::JobStatus::GIVEN_UP );
        EXPECT_NE( status.value(), CrdtDatastore::JobStatus::FAILED )
            << "given-up must be distinguishable from still-retrying FAILED";

        {
            const auto health = crdt_datastore_->GetSyncHealth();
            EXPECT_EQ( health.given_up, 1 );
            EXPECT_EQ( health.given_up_total, 1 );
        }

        // A tenth failure of a DIFFERENT CID: one ladder attempt (no
        // give-up) - the first CID's terminal state and the counter are
        // untouched.
        const auto other_node = makeLeafNode( "give-up-other-payload" );
        const auto other_cid  = other_node->getCID();
        CrdtDatastore::ScheduleFailedRootRetryForTest( *crdt_datastore_, other_cid );

        status = crdt_datastore_->GetJobStatus( cid );
        ASSERT_TRUE( status.has_value() );
        EXPECT_EQ( status.value(), CrdtDatastore::JobStatus::GIVEN_UP );
        const auto health = crdt_datastore_->GetSyncHealth();
        EXPECT_EQ( health.given_up, 1 );
        EXPECT_EQ( health.given_up_total, 1 );
    }

    // OBS-01/D-06: the WARN rollup fires exactly once per
    // kSyncHealthRollupInterval under the ManualClock (never per 500 ms
    // tick), and the rollup doubles as the stats-eviction cadence - a
    // stats entry idle past the horizon is swept by the rollup's
    // SweepStaleStats call.
    TEST_F( CrdtDatastoreSyncHealthTest, RollupEmitsOnCadence )
    {
        const auto serve_node = makeLeafNode( "rollup-serve-payload" );
        const auto serve_cid  = serve_node->getCID();
        const auto serve_peer = makePeerId( 0xA3 );

        // Beyond the 60 s rollup interval: exactly one rollup fires. The
        // gate seeds last_rollup_ to the construction-time clock, so the
        // first rollup lands at construction + interval - never on the
        // first worker tick (no zero-data startup line).
        clock_.advance( std::chrono::seconds( 61 ) );
        std::chrono::milliseconds waited( 0 );
        ASSERT_WAIT_FOR_CONDITION( [&]() { return crdt_datastore_->GetSyncHealth().rollup_count >= 1; },
                                   std::chrono::milliseconds( 10000 ),
                                   "first rollup never fired after the interval elapsed",
                                   &waited );
        EXPECT_EQ( crdt_datastore_->GetSyncHealth().rollup_count, 1 )
            << "one rollup per interval, never one per worker tick";

        // Seed a per-peer stats entry at the current (frozen) clock, then
        // advance past BOTH the rollup interval and the 45 min stats idle
        // horizon: the second rollup's sweep must evict it (D-06).
        ASSERT_TRUE( serveBlockFromPeer( serve_node, serve_peer, 4603 ).has_value() );
        ASSERT_EQ( dag_syncer_->GetPeerStatsSnapshot().size(), 1 );
        clock_.advance( std::chrono::minutes( 46 ) + std::chrono::seconds( 1 ) );
        ASSERT_WAIT_FOR_CONDITION( [&]() { return crdt_datastore_->GetSyncHealth().rollup_count >= 2; },
                                   std::chrono::milliseconds( 10000 ),
                                   "second rollup never fired",
                                   &waited );
        EXPECT_EQ( crdt_datastore_->GetSyncHealth().rollup_count, 2 );
        EXPECT_TRUE( dag_syncer_->GetPeerStatsSnapshot().empty() )
            << "the rollup's sweep must have dropped the idle-past-horizon stats entry";

        // Cadence honored: with the clock frozen again, several more worker
        // ticks (~1300 ms = 2-3 ticks) emit NO third rollup.
        std::this_thread::sleep_for( std::chrono::milliseconds( 1300 ) );
        EXPECT_EQ( crdt_datastore_->GetSyncHealth().rollup_count, 2 );
    }

    // P13/OBS-02: health reads are pure. A fresh datastore reads all-zero
    // counters and empty records (the empty-case shape - a valid read,
    // never an error, never entry-fabricating); after blacklisting a peer
    // through the dagsyncer's public surface (entry driven EXPIRED so a
    // mutating read would be observable), repeated GetSyncHealth calls
    // leave every blacklist field byte-identical.
    TEST_F( CrdtDatastoreSyncHealthTest, GetSyncHealthPureSnapshot )
    {
        {
            const auto health = crdt_datastore_->GetSyncHealth();
            EXPECT_EQ( health.pending, 0 );
            EXPECT_EQ( health.completed, 0 );
            EXPECT_EQ( health.failed, 0 );
            EXPECT_EQ( health.retrying, 0 );
            EXPECT_EQ( health.given_up, 0 );
            EXPECT_EQ( health.given_up_total, 0 );
            EXPECT_EQ( health.rollup_count, 0 );
            EXPECT_EQ( health.skip_counters.in_flight_blocked, 0 );
            EXPECT_EQ( health.skip_counters.no_route, 0 );
            EXPECT_EQ( health.skip_counters.skipped_blacklist, 0 );
            EXPECT_EQ( health.skip_counters.skipped_cid_suppression, 0 );
            EXPECT_EQ( health.skip_counters.budget_exhausted, 0 );
            EXPECT_TRUE( health.peer_stats.empty() );
            EXPECT_TRUE( health.failure_records.empty() );
        }

        const auto peer = makePeerId( 0xA4 );
        {
            // Flat 100 ms backoff (RAII-guarded, the roadmap constraint) so
            // the entry goes EXPIRED inside the test window: a health read
            // that wrongly routed through IsOnBlackList would bump the
            // entry's backoff_attempts/timestamp on every expired check -
            // exactly the observer effect this test pins absent.
            BlacklistBackoffGuard backoff_guard( 100 );
            dag_syncer_->AddToBlackList( peer );
            // Past the flat override window: the entry releases (the expiry
            // reads the injected clock since the 02-01 migration).
            clock_.advance( std::chrono::milliseconds( 150 ) );
            ASSERT_TRUE( waitUntil( [&]() { return !dag_syncer_->IsOnBlackList( peer ); },
                                    std::chrono::milliseconds( 5000 ) ) )
                << "blacklist entry never expired under the flat test backoff";
            // Past the expiry-bump the passing poll just wrote: the entry is
            // expired again for the read loop below, so a mutating read
            // would be observable.
            clock_.advance( std::chrono::milliseconds( 150 ) );
        }

        const auto before = dag_syncer_->GetBlacklistSnapshot( peer );
        ASSERT_GE( before.failures, 1 );
        for ( int read = 0; read < 3; ++read )
        {
            (void) crdt_datastore_->GetSyncHealth();
            const auto after = dag_syncer_->GetBlacklistSnapshot( peer );
            EXPECT_EQ( after.failures, before.failures ) << "health read " << read << " mutated blacklist state";
            EXPECT_EQ( after.backoff_attempts, before.backoff_attempts )
                << "health read " << read << " bumped backoff_attempts (the P13 observer effect)";
            EXPECT_EQ( after.backoff_timeout_ms, before.backoff_timeout_ms )
                << "health read " << read << " changed the backoff preview";
            EXPECT_EQ( after.ever_connected, before.ever_connected ) << "health read " << read
                                                                     << " flipped ever_connected";
        }
    }

    // D-03/OBS-02: an in-flight-blocked root fetch surfaces its own reason
    // in the datastore's job-level accounting (the record's error) and in
    // the health snapshot's in-flight-blocked counter - while the
    // never-tried target peer gains NO blacklist entry (the counter is
    // accounting, never blame).
    TEST_F( CrdtDatastoreSyncHealthTest, InFlightBlockedSurfacesInJobAccounting )
    {
        const auto node = makeLeafNode( "inflight-record-payload" );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0xA5 );
        dag_syncer_->AddRoute( cid, peer, makeAddresses( 4605 ) );

        // Script the vendored one-in-flight guard shape: an IN_PROGRESS
        // request for this CID blocks the fetch before any dial.
        fake_graphsync_->setRequestState( cid, FakeGraphsync::RequestState::IN_PROGRESS );

        announceRootCID( cid );
        std::chrono::milliseconds waited( 0 );
        ASSERT_WAIT_FOR_CONDITION(
            [&]()
            {
                const auto                health = crdt_datastore_->GetSyncHealth();
                const auto                it     = health.failure_records.find( cid );
                return it != health.failure_records.end() && it->second.attempts >= 1;
            },
            std::chrono::milliseconds( 10000 ),
            "in-flight-blocked failure record never landed",
            &waited );

        const auto health = crdt_datastore_->GetSyncHealth();
        ASSERT_EQ( health.failure_records.count( cid ), 1 );
        EXPECT_EQ( health.failure_records.at( cid ).error.message(),
                   std::string( "A request for this CID is already in flight (the peer was not tried)" ) )
            << "the reason capture records the in-flight-blocked failure";
        // The dagsyncer counter surfaces in the aggregate health snapshot.
        EXPECT_EQ( health.skip_counters.in_flight_blocked, 1 );

        // D-03: accounting, never blame - the never-dialed peer has NO
        // blacklist entry.
        const auto snapshot = dag_syncer_->GetBlacklistSnapshot( peer );
        EXPECT_EQ( snapshot.failures, 0 );
        EXPECT_FALSE( snapshot.ever_connected );
    }

    // CR-03/OBS-02: every terminal job status terminates its waiter. A
    // CID-keyed pending entry shared between the put path (AddDAGNode's
    // WaitForJob) and the external-root retry ladder is flipped to
    // GIVEN_UP under the waiter - the give-up transition's own
    // dagWorkerCv_ notify must wake the blocked waiter (never the 30 s
    // progress tick, never a mutex-held spin to the 20-minute deadline),
    // the handler returns the terminal failure without erasing the entry,
    // and GetSyncHealth - the mutex-taking snapshot read the livelock
    // starved - stays readable and still counts the given-up state.
    TEST_F( CrdtDatastoreSyncHealthTest, WaitForJobGivenUpFailsPromptly )
    {
        // The put-path node: Publish -> CreateDAGNode -> AddDAGNode is the
        // public route to WaitForJob (AddDAGNode itself is protected). On a
        // fresh store (no heads) with empty topics, CreateDAGNode builds the
        // node as raw content from the SAME serialized delta - with the
        // priority pre-set to the fresh-store height (1) CreateDAGNode
        // writes, the node CID equals this precomputed leaf's CID, so the
        // announced external root, the stalled fetch, and the put-path
        // waiter all share ONE CID-keyed pending entry.
        auto delta    = std::make_shared<CrdtDatastore::Delta>();
        auto element  = delta->add_elements();
        element->set_key( "waitforjob-givenup" );
        delta->set_priority( 1 );
        const auto node = makeLeafNode( delta->SerializeAsString() );
        const auto cid  = node->getCID();
        const auto peer = makePeerId( 0xA6 );
        dag_syncer_->AddRoute( cid, peer, makeAddresses( 4607 ) );

        // Stall the single DAG worker inside HandleRootCIDBlock's fetch:
        // the fetch issues its request, the fake holds it IN_PROGRESS (the
        // default un-scripted state), and the worker parks in getNode's
        // in-progress wait - the shared CID-keyed entry stays PENDING.
        announceRootCID( cid );
        ASSERT_TRUE( waitUntil( [&]() { return countRequestsFor( cid ) >= 1; },
                                std::chrono::milliseconds( 5000 ) ) )
            << "stalled fetch: the worker's request never issued";

        // The put path: MarkJobPending keeps the shared entry PENDING, the
        // self-created job queues behind the stalled worker (root jobs
        // process one at a time), and AddDAGNode's WaitForJob blocks on the
        // condition variable - the exact shared-entry coexistence the
        // review's reachability describes.
        std::atomic<bool>                       done{ false };
        boost::optional<outcome::result<CID>> add_result;
        {
            ThreadJoinGuard guard( std::thread( [&]()
                                                {
                                                    add_result = crdt_datastore_->Publish( delta, {} );
                                                    done       = true;
                                                } ) );

            // Drive the ladder to give-up (the GiveUpSetsTerminalStateAndCounter
            // nine-call seam idiom). If the waiter thread has not yet reached
            // its cv wait when the give-up fires, its MarkJobPending resets
            // the entry to PENDING and the notify is missed - so re-drive the
            // (fresh) ladder until the waiter observes the terminal.
            for ( int round = 0; round < 3 && !done.load(); ++round )
            {
                for ( int attempt = 0; attempt < 9; ++attempt )
                {
                    CrdtDatastore::ScheduleFailedRootRetryForTest( *crdt_datastore_, cid );
                }
                (void) waitUntil( [&]() { return done.load(); }, std::chrono::milliseconds( 500 ) );
            }

            // Promptness bound: a notify-driven wake lands in milliseconds, so
            // the 5 s margin only ever fails when the waiter did NOT wake on
            // the give-up transition itself (CR-03: pre-fix it sleeps to the
            // 30 s tick, then spins HOLDING dagWorkerMutex_ to the 20-minute
            // deadline, starving every worker and every snapshot read).
            EXPECT_TRUE( done.load() )
                << "WaitForJob must terminate promptly on GIVEN_UP - woken by the give-up transition's own notify";

            // Unfixed-code release only: Close() sets closeStarted_, which
            // the wait loop checks on every iteration, so the join below
            // stays bounded instead of waiting out the 20-minute deadline.
            if ( !done.load() )
            {
                crdt_datastore_->Close();
            }
        } // ThreadJoinGuard: join the waiter thread

        ASSERT_TRUE( add_result.has_value() ) << "the put path must have returned";
        EXPECT_TRUE( add_result.value().has_error() ) << "GIVEN_UP must fail the waiter";

        // Starvation probe: GetSyncHealth needs dagWorkerMutex_ - it returns
        // promptly after the join, and the given-up entry is still counted
        // (the handler does NOT erase it; the status stays queryable for
        // health observers until a rebroadcast restart or a later
        // MarkJobPending overwrites it).
        const auto health = crdt_datastore_->GetSyncHealth();
        EXPECT_GE( health.given_up, 1 ) << "the given-up entry must stay queryable";
        EXPECT_GE( health.given_up_total, 1 );
    }

    // CR-02/OBS-02: the give-up design's stated backstop works. A root given
    // up after MAX_FAILED_ROOT_RETRIES with a live LRU placeholder (the seed
    // path's InitCIDBlock ran before the fetch failed) completes through a
    // reachable provider on the next announcement - the rebroadcast restarts
    // the local retry budget exactly as it does for a still-retrying FAILED
    // root - with NO cache eviction (the test never touches the cache) and
    // the cumulative given_up_total counter preserved (monotonic, never
    // reset, never decremented).
    TEST_F( CrdtDatastoreSyncHealthTest, GivenUpRootRecoversViaRebroadcast )
    {
        // The recovered root's content must parse as a CRDT Delta
        // (ProcessNode's GetDeltaFromNode) - a raw string leaf fails
        // NODE_DESERIALIZATION and the recovery could never complete.
        auto delta   = std::make_shared<CrdtDatastore::Delta>();
        auto element = delta->add_elements();
        element->set_key( "give-up-recovery" );
        delta->set_priority( 1 );
        const auto node = makeLeafNode( delta->SerializeAsString() );
        const auto cid  = node->getCID();

        // Dead-provider staging (the FailureRecordRetainsReasonAndAttempts
        // idiom): the production never-connected backoff (10 s base) keeps
        // the dead peer skipped for the whole test, so the recovery fetch
        // can only go to the live provider.
        const auto dead_peer = makePeerId( 0xA7 );
        dag_syncer_->AddRoute( cid, dead_peer, makeAddresses( 4609 ) );
        dag_syncer_->AddToBlackList( dead_peer );

        // The worker seeds the root: CreateRootJob's InitCIDBlock places the
        // LRU placeholder, the fetch fails ALL_ROUTES_EXHAUSTED (the only
        // candidate is blacklisted, no request is issued), and MarkJobFailed
        // records the reason and places the ladder's first attempt.
        announceRootCID( cid );
        std::chrono::milliseconds waited( 0 );
        ASSERT_WAIT_FOR_CONDITION(
            [&]()
            {
                const auto health = crdt_datastore_->GetSyncHealth();
                const auto it     = health.failure_records.find( cid );
                return it != health.failure_records.end() && it->second.attempts >= 1;
            },
            std::chrono::milliseconds( 10000 ),
            "seeded failure record never landed",
            &waited );

        // Attempts 2 through 9 via the sanctioned seam: the 9th exceeds
        // MAX_FAILED_ROOT_RETRIES (8) - the give-up branch erases the retry
        // entry and flips the entry to GIVEN_UP while the placeholder from
        // the real seeded fetch is still live.
        for ( int attempt = 0; attempt < 8; ++attempt )
        {
            CrdtDatastore::ScheduleFailedRootRetryForTest( *crdt_datastore_, cid );
        }
        {
            auto status = crdt_datastore_->GetJobStatus( cid );
            ASSERT_TRUE( status.has_value() ) << "the given-up terminal must read as a job status";
            ASSERT_EQ( status.value(), CrdtDatastore::JobStatus::GIVEN_UP )
                << "staging gate: the root must be in the given-up terminal before the recovery";
        }

        // The recovery: a reachable provider plus the sender's periodic
        // rebroadcast. The server delivers when the datastore's own requeued
        // fetch appears (the serveBlockFromPeer delivery idiom, but driven
        // on the recovery fetch, never a test-issued request).
        const auto live_peer = makePeerId( 0xA8 );
        dag_syncer_->AddRoute( cid, live_peer, makeAddresses( 4610 ) );
        {
            ThreadJoinGuard server_guard( std::thread( [&]()
                                                        {
                                                            if ( waitUntil(
                                                                     [&]() { return countRequestsFor( cid ) >= 1; },
                                                                     std::chrono::milliseconds( 15000 ) ) )
                                                            {
                                                                fake_graphsync_->deliverBlock( cid,
                                                                                               node->serialize() );
                                                                fake_graphsync_->completeRequest( cid );
                                                            }
                                                        } ) );

            announceRootCID( cid ); // the sender's periodic rebroadcast

            ASSERT_WAIT_FOR_CONDITION(
                [&]()
                {
                    auto status = crdt_datastore_->GetJobStatus( cid );
                    return status.has_value() && status.value() == CrdtDatastore::JobStatus::COMPLETED;
                },
                std::chrono::milliseconds( 15000 ),
                "given-up root never recovered via rebroadcast (CR-02: the restart branch handles FAILED only, "
                "the GIVEN_UP announcement is skipped)",
                &waited );
        } // ThreadJoinGuard: join the server thread

        // The root is fetchable again - recovered WITHOUT any cache eviction
        // (the test never calls DeleteCIDBlock or manipulates the cache).
        ASSERT_TRUE( dag_syncer_->GetNodeWithoutRequest( cid ).has_value() )
            << "the recovered root must be retrievable without a new request";

        // The current-state count drops as the entry left the terminal; the
        // cumulative counter is preserved (never reset, never decremented).
        const auto health = crdt_datastore_->GetSyncHealth();
        EXPECT_EQ( health.given_up, 0 ) << "the entry left the given-up terminal";
        EXPECT_EQ( health.given_up_total, 1 ) << "the cumulative counter is preserved across the recovery";
    }
} // namespace sgns::crdt
