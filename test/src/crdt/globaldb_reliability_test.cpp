/**
 * @file       globaldb_reliability_test.cpp
 * @brief      Real in-process swarm fleet for dagsync reliability (plan 01-04).
 *
 * Multi-node scenarios on the erase-suite node topology (the
 * globaldb_erase_test.cpp recipe copied verbatim - D-09 "just do what other
 * tests do"): a real GossipPubSub swarm, a real graphsync responder, and the
 * real pubsub announcement path, asserted through the attribution-era
 * snapshot accessors (plans 01-01..01-03) reached via GlobalDB::GetDagSyncer
 * - never through log forensics.
 *
 * Undialability is FABRICATED (D-08): the dead peer exists only as an
 * AddRoute argument - a deterministic PeerId plus a multiaddress nobody
 * answers - never as a process, never as real infrastructure. Embraced side
 * effect (D-09): announcement PeerInfo carries both the loopback and the LAN
 * address, so fast loopback-dial rejections exercising failover are expected
 * behavior, not a bug.
 */

#include <gtest/gtest.h>
#include <boost/filesystem.hpp>
#include <boost/dll.hpp>
#include <boost/asio/io_context.hpp>
#include <atomic>
#include <chrono>
#include <iterator>
#include <libp2p/basic/scheduler.hpp>
#include <libp2p/basic/scheduler/scheduler_impl.hpp>
#include <thread>

#include "crdt/globaldb/globaldb.hpp"
#include "crdt/crdt_options.hpp"
#include "crdt/crdt_datastore.hpp"
#include "crdt/graphsync_dagsyncer.hpp"
#include "crdt/hierarchical_key.hpp"
#include "crdt/globaldb/keypair_file_storage.hpp"
#include "base/buffer.hpp"
#include "base/logger.hpp"
#include "testutil/outcome.hpp"
#include "testutil/wait_condition.hpp"
#include "testutil/remove_all.hpp"
#include "testutil/globaldb_node_shutdown.hpp"

#include <ipfs_pubsub/gossip_pubsub.hpp>
#include <libp2p/host/host.hpp>
#include <libp2p/log/configurator.hpp>
#include <libp2p/log/logger.hpp>
#include <ipfs_lite/ipfs/graphsync/impl/network/network.hpp>
#include <ipfs_lite/ipfs/graphsync/impl/local_requests.hpp>
#include <libp2p/basic/scheduler/asio_scheduler_backend.hpp>
#include <libp2p/multi/multihash.hpp>

#include "base/sgns_version.hpp"

#include "../graphsync/blacklist_backoff_guard.hpp"

#include <boost/optional.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
    std::string GetLoggingSystem( const std::string & )
    {
        return R"(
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
     # ----------------
       )";
    }

#define WAIT_TIMEOUT ( std::chrono::milliseconds( 25000 ) )

    /// Fabricated PeerId (D-08): deterministic, never dialable, zero
    /// infrastructure. Same construction as the logic-level suite
    /// (test/src/graphsync/graphsync_dagsyncer_test.cpp makePeerId).
    sgns::crdt::GraphsyncDAGSyncer::PeerId makePeerId( uint8_t seed )
    {
        std::vector<uint8_t> digest( 32, 0 );
        digest[0] = seed;
        auto hash = libp2p::multi::Multihash::create( libp2p::multi::HashType::sha256, digest );
        return libp2p::peer::PeerId::fromHash( hash.value() ).value();
    }

    /// Fabricated Multiaddress (D-08): a well-formed multiaddress that can
    /// never reach a GNUS node - 127.0.0.2 is a loopback alias no listener
    /// binds, and port 9 (discard) is never a production band nor a listening
    /// port on this host, so the TCP dial is refused immediately. That fast
    /// deterministic rejection (rather than an OS-level connect timeout on a
    /// black-holed address) is exactly the D-09 loopback-dial-rejection shape
    /// this suite embraces for exercising failover.
    sgns::crdt::GraphsyncDAGSyncer::Multiaddress makeUnroutableAddress()
    {
        return libp2p::multi::Multiaddress::create( "/ip4/127.0.0.2/tcp/9" ).value();
    }
} // namespace

namespace sgns::crdt
{
    /// Read-only observation bridge reusing the production header's existing
    /// `friend class GraphsyncDAGSyncerTest;` declaration (the plan-01 unit
    /// suite's befriend-by-name). The fleet needs the route-key ORDER (which
    /// peer leads a CID's route list) and the PeerId->registry-key lookup;
    /// both are private surfaces with no public getter, and the plan forbids
    /// any production change beyond GlobalDB::GetDagSyncer - so this class is
    /// named exactly as the friend declaration requires and exposes only
    /// pure read helpers. It never mutates syncer state.
    class GraphsyncDAGSyncerTest
    {
    public:
        /// Arrival-order route list of @p cid as peer IDs (the routing_
        /// table order - NOT the advisory-sorted copy getNode dials in).
        static std::vector<GraphsyncDAGSyncer::PeerId> RouteOrderFor( const GraphsyncDAGSyncer &syncer,
                                                                      const CID               &cid )
        {
            std::vector<GraphsyncDAGSyncer::PeerId> order;
            auto keys = syncer.GetRouteKeys( cid );
            if ( keys.has_error() )
            {
                return order;
            }
            for ( const auto key : keys.value() )
            {
                auto entry = syncer.GetPeerById( key );
                if ( entry.has_value() )
                {
                    order.push_back( entry.value().first );
                }
            }
            return order;
        }

        /// Registry key of @p peer on @p syncer (the PeerStatsSnapshot key),
        /// or none when the peer was never registered.
        static boost::optional<GraphsyncDAGSyncer::PeerKey> KeyOfPeer( const GraphsyncDAGSyncer        &syncer,
                                                                       const GraphsyncDAGSyncer::PeerId &peer )
        {
            return syncer.FindPeerKey( peer );
        }
    };
} // namespace sgns::crdt

class GlobaldbReliabilityTest : public ::testing::Test
{
public:
    /// Multi-node collection (the globaldb_erase_test.cpp recipe verbatim:
    /// node holder, per-test base paths under the binary directory, the
    /// makeNode wiring, one-direction connects, and the
    /// stopGlobalDBNode teardown order - D-09).
    class NodeCollection
    {
    public:
        struct Node
        {
            std::string                                      basePath;
            std::shared_ptr<sgns::ipfs_pubsub::GossipPubSub> pubsub;
            std::shared_ptr<sgns::crdt::GlobalDB>            db;

            Node()                                 = default;
            Node( const Node & )                   = delete;
            Node &operator=( const Node & )        = delete;
            Node( Node && ) noexcept               = default;
            Node &operator=( Node && ) noexcept    = default;
        };

        void addNode( const std::string &dbName )
        {
            const std::string testName   = ::testing::UnitTest::GetInstance()->current_test_info()->name();
            const std::string binaryPath = boost::dll::program_location().parent_path().string();
            const std::string basePath   = binaryPath + "/" + dbName + "_" + testName;
            sgns::test::removeAllWithRetry( basePath );
            boost::filesystem::create_directories( basePath );

            Node node = makeNode( basePath, /*start=*/true );
            if ( node.db )
            {
                nodes_.push_back( std::move( node ) );
            }
        }

        /// Dials @p to_idx from @p from_idx (ONE direction only: two dials
        /// inside the same gossip heartbeat collide on the shared source
        /// tuple, the multi_node_finality_fault_test ConnectAndWaitForPeers
        /// lesson) and waits for a connected host pair.
        void connectNodes( size_t fromIdx, size_t toIdx )
        {
            ASSERT_LT( fromIdx, nodes_.size() );
            ASSERT_LT( toIdx, nodes_.size() );
            auto &from = nodes_[fromIdx];
            auto &to   = nodes_[toIdx];
            ASSERT_TRUE( from.pubsub && to.pubsub );
            from.pubsub->AddPeers( { to.pubsub->GetInterfaceAddress() } );
            auto from_host = from.pubsub->GetHost();
            auto to_info   = to.pubsub->GetHost()->getPeerInfo();
            ASSERT_WAIT_FOR_CONDITION(
                [&] { return from_host->connectedness( to_info ) == libp2p::Host::Connectedness::CONNECTED; },
                std::chrono::seconds( 10 ),
                "reliability fleet nodes form one connected libp2p pair",
                nullptr );
        }

        /// Creates one GlobalDB node (key file + pubsub + graphsync + db) on
        /// the given base path. The pubsub advertises the loopback address:
        /// the broadcast message carries the sender's PeerInfo and a
        /// wildcard-only listener yields no addresses, so every Broadcast
        /// would silently drop ("No addresses found",
        /// pubsub_broadcaster_ext.cpp) and receivers could never fetch.
        /// Returns a node with a null db on creation failure.
        Node makeNode( const std::string &basePath, bool start )
        {
            Node node;
            node.basePath = basePath;

            sgns::crdt::KeyPairFileStorage keyStore( basePath + "/key" );
            auto                           keyPair = keyStore.GetKeyPair().value();
            node.pubsub                            = std::make_shared<sgns::ipfs_pubsub::GossipPubSub>( keyPair );
            const std::string listenIp             = "0.0.0.0";
            const auto        startError           = node.pubsub->Start( 0, {}, listenIp, { "127.0.0.1" } ).get();
            EXPECT_FALSE( startError ) << "Could not start GlobalDB test node: " << startError.message();
            if ( startError )
            {
                return node;
            }

            // GraphSync writes to libp2p streams from its scheduler thread, and libp2p
            // is single-threaded per host, so the scheduler has to run on the host's
            // io_context. A private one here races yamux's WriteQueue.
            auto io        = node.pubsub->GetAsioContext();
            auto scheduler = std::make_shared<libp2p::basic::SchedulerImpl>(
                std::make_shared<libp2p::basic::AsioSchedulerBackend>( node.pubsub->GetAsioContext() ),
                libp2p::basic::Scheduler::Config{ std::chrono::milliseconds( 100 ) } );
            auto graphsyncnetwork = std::make_shared<sgns::ipfs_lite::ipfs::graphsync::Network>( node.pubsub->GetHost(),
                                                                                                 scheduler );
            auto generator        = std::make_shared<sgns::ipfs_lite::ipfs::graphsync::RequestIdGenerator>();

            auto globaldb_ret = sgns::crdt::GlobalDB::New( io,
                                                           basePath + "/CommonKey",
                                                           node.pubsub,
                                                           sgns::crdt::CrdtOptions::DefaultOptions(),
                                                           graphsyncnetwork,
                                                           scheduler,
                                                           generator );
            if ( globaldb_ret.has_error() )
            {
                return node;
            }
            node.db = std::move( globaldb_ret.value() );

            if ( start )
            {
                node.db->Start();
            }
            return node;
        }

        ~NodeCollection()
        {
            for ( auto &node : nodes_ )
            {
                sgns::test::stopGlobalDBNode( node.db, node.pubsub );
            }

            nodes_.clear();
        }

        std::vector<Node> &getNodes()
        {
            return nodes_;
        }

    private:
        std::vector<Node> nodes_;
    };

    static void SetUpTestSuite()
    {
        const std::string binaryPath         = boost::dll::program_location().parent_path().string();
        const std::string loggingYAML        = GetLoggingSystem( binaryPath + "/globaldbtest" );
        auto              loggerConfigurator = std::make_shared<libp2p::log::Configurator>();
        auto       configFromYAML = std::make_shared<soralog::ConfiguratorFromYAML>( loggerConfigurator, loggingYAML );
        auto       loggingSystem  = std::make_shared<soralog::LoggingSystem>( configFromYAML );
        const auto confResult     = loggingSystem->configure();
        if ( confResult.has_error )
        {
            throw std::runtime_error( "Could not configure logger" );
        }
        libp2p::log::setLoggingSystem( loggingSystem );
        auto nodeLogger = sgns::base::createLogger( "SuperGeniusDemo", binaryPath + "/sgnslog2.log" );
        nodeLogger->set_level( spdlog::level::err );
        const auto loggerGlobalDB    = sgns::base::createLogger( "GlobalDB" );
        const auto loggerBroadcaster = sgns::base::createLogger( "PubSubBroadcasterExt" );
        const auto loggerDataStore   = sgns::base::createLogger( "CrdtDatastore" );
        loggerGlobalDB->set_level( spdlog::level::err );
        loggerBroadcaster->set_level( spdlog::level::err );
        loggerDataStore->set_level( spdlog::level::off );
    }

    /// One seeded entry: the delta CID of the put (head at its moment) and
    /// the CRDT element key.
    struct SeededEntry
    {
        sgns::CID   cid;
        std::string tx_path;
        std::string value;
    };

    /// Puts one value through the public CRDT path on the explicit topic and
    /// returns the delta CID. Put returns only after the self-created root
    /// job completed (heads updated, seal written by UpdateCRDTHeads).
    static SeededEntry SeedEntryOn( sgns::crdt::GlobalDB                  &db,
                                    const std::string                     &tx_path,
                                    const std::string                     &value,
                                    const std::unordered_set<std::string> &topics )
    {
        sgns::base::Buffer value_buffer;
        value_buffer.put( value );
        auto put_result = db.Put( sgns::crdt::HierarchicalKey( tx_path ), value_buffer, topics );
        EXPECT_TRUE( put_result.has_value() );
        return { put_result.value(), tx_path, value };
    }

    /// Present-and-applied predicate for one seeded entry on a node: the
    /// CRDT value landed through the public read path.
    static bool entryApplied( sgns::crdt::GlobalDB &db, const SeededEntry &entry )
    {
        auto value = db.Get( sgns::crdt::HierarchicalKey( entry.tx_path ) );
        return value.has_value() && value.value().toString() == entry.value;
    }

    static bool headListContains( sgns::crdt::GlobalDB &db, const sgns::CID &cid )
    {
        auto heads = db.GetCRDTHeadList();
        if ( heads.has_error() )
        {
            return false;
        }
        for ( const auto &[topic, topic_heads] : heads.value().first )
        {
            if ( topic_heads.count( cid ) > 0 )
            {
                return true;
            }
        }
        return false;
    }

    /// Raw seal-key presence through the raw facade (the erase-suite helper:
    /// the seal marker key is cid.toString() plus the four-char suffix built
    /// by its ONE production home, the vendored RocksdbDatastore::seal()).
    static bool rawSealKeyPresent( sgns::crdt::GlobalDB &db, const sgns::CID &cid )
    {
        auto key = db.GetRaw( sgns::base::Buffer{}.put( cid.toString().value() + "sealed" ) );
        return key.has_value();
    }

    /// Raw block-bytes key (vendored contract: Buffer(cid.toBytes()) is the
    /// one home of the block-key format, datastore_rocksdb.cpp encode()).
    static sgns::base::Buffer blockKeyOf( const sgns::CID &cid )
    {
        return sgns::base::Buffer( cid.toBytes().value() );
    }

    /// The gossip-level topic name: the broadcaster appends the net/version
    /// appendix internally, and getPeerCount speaks the full name.
    static std::string fullTopicName( const std::string &topic )
    {
        return topic + sgns::version::GetNetAndVersionAppendix();
    }

    /// dial_attempts of @p peer on @p syncer through the pure stats snapshot
    /// (0 when the peer was never dialed).
    static uint64_t dialAttemptsOf( const sgns::crdt::GraphsyncDAGSyncer        &syncer,
                                    const sgns::crdt::GraphsyncDAGSyncer::PeerId &peer )
    {
        const auto key = sgns::crdt::GraphsyncDAGSyncerTest::KeyOfPeer( syncer, peer );
        if ( !key.has_value() )
        {
            return 0;
        }
        const auto stats = syncer.GetPeerStatsSnapshot();
        const auto it    = stats.find( *key );
        return it == stats.end() ? 0 : it->second.dial_attempts;
    }

    /// blocks_served of @p peer on @p syncer through the pure stats snapshot.
    static uint64_t blocksServedOf( const sgns::crdt::GraphsyncDAGSyncer        &syncer,
                                    const sgns::crdt::GraphsyncDAGSyncer::PeerId &peer )
    {
        const auto key = sgns::crdt::GraphsyncDAGSyncerTest::KeyOfPeer( syncer, peer );
        if ( !key.has_value() )
        {
            return 0;
        }
        const auto stats = syncer.GetPeerStatsSnapshot();
        const auto it    = stats.find( *key );
        return it == stats.end() ? 0 : it->second.blocks_served;
    }

    static constexpr char kTopic[] = "reliability_e2e_topic";
};

/// SC#2/ATTR-01/ATTR-02 real-swarm proof: with the fabricated dead peer's
/// route entry FIRST in the joiner's route list, a block served by the live
/// publisher credits the live peer - the fabricated peer accumulates no
/// ever_connected and no blocks_served, and its dial_attempts stays at the
/// single genuine first try.
/// (TEST_F, not TEST: the suite-level soralog SetUpTestSuite only runs when
/// the fixture is the generated test's base class - TEST() derives straight
/// from ::testing::Test. The registered suite/test names - and therefore the
/// GlobaldbReliabilityTest.* filter - are identical either way.)
TEST_F( GlobaldbReliabilityTest, FailoverCreditRealSwarm )
{
    auto nodes = std::make_unique<GlobaldbReliabilityTest::NodeCollection>();
    nodes->addNode( "globaldb_reliability_failover_publisher" );
    nodes->addNode( "globaldb_reliability_failover_joiner" );
    ASSERT_EQ( nodes->getNodes().size(), 2U );
    auto &publisher = *nodes->getNodes()[0].db;
    auto &joiner    = *nodes->getNodes()[1].db;
    ASSERT_FALSE( publisher.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    ASSERT_FALSE( joiner.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    joiner.AddListenTopic( GlobaldbReliabilityTest::kTopic );

    // The publisher seeds the shared value while the joiner is still offline:
    // the put's own announcement finds no subscribers, so the ONLY live route
    // the joiner will ever see arrives with the explicit head broadcast
    // below - strictly AFTER the fabricated dead route is in place.
    const auto entry = GlobaldbReliabilityTest::SeedEntryOn(
        publisher, "/reliability/failover", "FAILOVER_VALUE", { GlobaldbReliabilityTest::kTopic } );
    ASSERT_TRUE( GlobaldbReliabilityTest::headListContains( publisher, entry.cid ) );

    auto       joinerSyncer = joiner.GetDagSyncer();
    const auto deadPeer     = makePeerId( 0xA7 );
    ASSERT_TRUE( joinerSyncer != nullptr );

    // D-08: the fabricated dead route goes in FIRST, while the joiner is
    // still offline - the live announcement below can only append AFTER it,
    // so the route list is ordered [fabricated-dead, live].
    joinerSyncer->AddRoute( entry.cid, deadPeer, { makeUnroutableAddress() } );

    // Precondition: the fabricated entry is the joiner's only route so far.
    const auto orderBefore = sgns::crdt::GraphsyncDAGSyncerTest::RouteOrderFor( *joinerSyncer, entry.cid );
    ASSERT_EQ( orderBefore.size(), 1U );
    ASSERT_EQ( orderBefore.front(), deadPeer );

    // One-direction dial (publisher dials joiner), then wait for the pubsub
    // mesh so the topic subscription is mutual before anything broadcasts.
    nodes->connectNodes( 0, 1 );
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        { return nodes->getNodes()[0].pubsub->getPeerCount(
                   GlobaldbReliabilityTest::fullTopicName( GlobaldbReliabilityTest::kTopic ) ) >= 1; },
        WAIT_TIMEOUT,
        "publisher learned the joiner's topic subscription",
        nullptr );

    // Explicit head broadcast (the erase suite's Rebroadcast trigger): the
    // announcement carries the publisher's PeerInfo, so the LIVE route is
    // appended after the fabricated one and the fetch job is enqueued.
    EXPECT_OUTCOME_TRUE_1( publisher.GetCRDTDataStore()->BroadcastHeadsForTopics( { GlobaldbReliabilityTest::kTopic } ) );

    const auto livePeer = nodes->getNodes()[0].pubsub->GetHost()->getId();
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            const auto order =
                sgns::crdt::GraphsyncDAGSyncerTest::RouteOrderFor( *joinerSyncer, entry.cid );
            return order.size() == 2 && order[0] == deadPeer && order[1] == livePeer;
        },
        WAIT_TIMEOUT,
        "announcement appended the live route after the fabricated dead one",
        nullptr );

    // Convergence through the live peer (the erase-suite wait pattern: value
    // applied, seal written, head recorded).
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            return GlobaldbReliabilityTest::entryApplied( joiner, entry ) &&
                   GlobaldbReliabilityTest::rawSealKeyPresent( joiner, entry.cid ) &&
                   GlobaldbReliabilityTest::headListContains( joiner, entry.cid );
        },
        WAIT_TIMEOUT,
        "joiner converged on the seeded head through the live peer",
        nullptr );

    // The failover credit assertions, read through the pure snapshots.
    // Exact-count ground truth (02-02, D-16): the three variability levers
    // are controlled by construction - (i) gossip mesh-join announcement
    // redelivery is inert post-convergence (the convergence wait above
    // observed value + seal + head, so any re-enqueue is gated by the
    // pending_jobs_ state and the IsCIDInCache restart branch - the block
    // is already in hand), (ii) the rebroadcast backstop is a 60 s-class
    // cadence that cannot fire inside this scenario's 25 s WAIT_TIMEOUT
    // bounds, and (iii) the failed-root retry ladder never arms - the live
    // route arrives with the announcement that triggers the first enqueue,
    // so the first getNode pass contains both routes and completes (no
    // MarkJobFailed, no failedRootRetries_ entry). The one scripted pass
    // therefore dials the dead peer once (fast loopback refusal,
    // connection-class failure), fails over to the live peer, and serves
    // the block exactly once.
    const auto stats   = joinerSyncer->GetPeerStatsSnapshot();
    const auto liveKey = sgns::crdt::GraphsyncDAGSyncerTest::KeyOfPeer( *joinerSyncer, livePeer );
    const auto deadKey = sgns::crdt::GraphsyncDAGSyncerTest::KeyOfPeer( *joinerSyncer, deadPeer );
    ASSERT_TRUE( liveKey.has_value() );
    ASSERT_TRUE( deadKey.has_value() );

    // The live publisher served the block (ATTR-01 credit lands on the peer
    // whose request was answered, never on the route-list first entry).
    const auto liveStats = stats.find( *liveKey );
    ASSERT_TRUE( liveStats != stats.end() );
    EXPECT_EQ( liveStats->second.dial_attempts, 1U )
        << "live: the single failover pass dialed it once";
    EXPECT_EQ( liveStats->second.blocks_served, 1U )
        << "live: one announced root, one delivered block, exactly-once credit";

    // The fabricated peer was genuinely tried first (the bounded-dials
    // baseline for the fleet: one dial, then failover) - and it accumulated
    // no serve credit.
    const auto deadStats = stats.find( *deadKey );
    ASSERT_TRUE( deadStats != stats.end() );
    EXPECT_EQ( deadStats->second.dial_attempts, 1U )
        << "dead: one dial in the single pass, then the fast loopback refusal";
    EXPECT_EQ( deadStats->second.dial_failures, 1U )
        << "dead: one connection-class failure blacklisted it";
    EXPECT_EQ( deadStats->second.blocks_served, 0U );

    // ...and no connection credit anywhere: the blacklist snapshot shows the
    // fabricated peer never connected (ATTR-02), only failed.
    const auto deadBlacklist = joinerSyncer->GetBlacklistSnapshot( deadPeer );
    EXPECT_FALSE( deadBlacklist.ever_connected );
    EXPECT_EQ( deadBlacklist.failures, 1U )
        << "dead: one BlackListPeer call - the single scripted failure";
}

/// SC#2/ATTR-03 real-swarm proof: after a served parent block, the joiner's
/// route entries for the CHILD CIDs lead with the actual serving peer, and
/// the subtree fetch completes without ever dialing the fabricated peer -
/// subtree fetchability no longer depends on any dead peer's dialability.
///
/// Data shape: a three-deep put chain on one topic (the erase suite's
/// chained-head shape) - every delta links the current head, so the head
/// delta_c carries delta_b as its child link, delta_b carries delta_a, and
/// the joiner's root job walks the chain.
///
/// Real-swarm behavior this scenario documents honestly (found while
/// building it): the announcements of the intermediate deltas are cached on
/// the publisher and redelivered to the joiner on mesh join, so the child
/// fetches run BEFORE the head's own fetch. Two consequences, both by
/// design: (1) the live peer accumulates serve credit first, so the head's
/// getNode resolves to the live peer through the ADVISORY reliability
/// ordering (plan 01-02 - a proven-good peer outranks an unknown route
/// entry) and the fabricated route-first entry is never dialed in this
/// scenario - the genuine route-first failover dial is FailoverCreditReal-
/// Swarm's proof, where both peers are still unknown; (2) the child CIDs'
/// route entries come from the announcements of the SERVING peer and/or the
/// ATTR-03 credit path - both name the same serving peer, so "leads with
/// the serving peer" holds for either source, and the fabricated peer
/// never enters any child list. The one fabricated route entry (the head,
/// first in its list) plus the zero dead dials plus the whole-chain
/// convergence through the live peer are the observable contract.
TEST_F( GlobaldbReliabilityTest, ChildRoutesRealSwarm )
{
    auto nodes = std::make_unique<GlobaldbReliabilityTest::NodeCollection>();
    nodes->addNode( "globaldb_reliability_childroutes_publisher" );
    nodes->addNode( "globaldb_reliability_childroutes_joiner" );
    ASSERT_EQ( nodes->getNodes().size(), 2U );
    auto &publisher = *nodes->getNodes()[0].db;
    auto &joiner    = *nodes->getNodes()[1].db;
    ASSERT_FALSE( publisher.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    ASSERT_FALSE( joiner.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    joiner.AddListenTopic( GlobaldbReliabilityTest::kTopic );

    // The put chain: every delta links the current head, so the final head
    // delta_c carries delta_b as its child link, delta_b carries delta_a.
    const auto entry_a = GlobaldbReliabilityTest::SeedEntryOn(
        publisher, "/reliability/child/a", "CHILD_VALUE_A", { GlobaldbReliabilityTest::kTopic } );
    const auto entry_b = GlobaldbReliabilityTest::SeedEntryOn(
        publisher, "/reliability/child/b", "CHILD_VALUE_B", { GlobaldbReliabilityTest::kTopic } );
    const auto entry_c = GlobaldbReliabilityTest::SeedEntryOn(
        publisher, "/reliability/child/c", "CHILD_VALUE_C", { GlobaldbReliabilityTest::kTopic } );
    ASSERT_TRUE( GlobaldbReliabilityTest::headListContains( publisher, entry_c.cid ) );
    ASSERT_FALSE( GlobaldbReliabilityTest::headListContains( publisher, entry_b.cid ) );

    auto       joinerSyncer = joiner.GetDagSyncer();
    const auto deadPeer     = makePeerId( 0xB1 );
    const auto livePeer     = nodes->getNodes()[0].pubsub->GetHost()->getId();
    ASSERT_TRUE( joinerSyncer != nullptr );

    // D-08: the fabricated dead route goes FIRST for the ROOT (the head
    // entry_c) only - the child CIDs never receive a fabricated entry.
    joinerSyncer->AddRoute( entry_c.cid, deadPeer, { makeUnroutableAddress() } );

    // Precondition: the fabricated entry is the joiner's only route so far.
    const auto orderBefore = sgns::crdt::GraphsyncDAGSyncerTest::RouteOrderFor( *joinerSyncer, entry_c.cid );
    ASSERT_EQ( orderBefore.size(), 1U );
    ASSERT_EQ( orderBefore.front(), deadPeer );

    // One-direction dial, then watch the fetch phase from the very first
    // moment: the cached announcements redeliver on mesh join and the child
    // fetches start immediately.
    nodes->connectNodes( 0, 1 );

    // Child-route order while the fetches are in flight. A child's route
    // entries exist from its announcement (the serving peer's own
    // publication) or its parent's ATTR-03 credit (BlockReceivedCallback
    // adds the serving peer for each served parent's links) until the
    // child's own persistence erases them (addNode) - a window that spans
    // the child's whole getNode wait cycle (the 100 ms wait-poll cadence),
    // observed here by polling from the connect itself.
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            for ( const auto *child : { &entry_b, &entry_a } )
            {
                const auto order = sgns::crdt::GraphsyncDAGSyncerTest::RouteOrderFor( *joinerSyncer, child->cid );
                if ( !order.empty() && order.front() == livePeer )
                {
                    return true;
                }
            }
            return false;
        },
        WAIT_TIMEOUT,
        "a child CID's route entries lead with the live serving peer",
        nullptr );

    // Head-route order: the announcement appended the live route AFTER the
    // fabricated one - [fabricated-dead, live] (the failover setup).
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            const auto order = sgns::crdt::GraphsyncDAGSyncerTest::RouteOrderFor( *joinerSyncer, entry_c.cid );
            return order.size() == 2 && order[0] == deadPeer && order[1] == livePeer;
        },
        WAIT_TIMEOUT,
        "announcement appended the live route after the fabricated dead one",
        nullptr );

    // Backstop broadcast (the erase suite's Rebroadcast trigger) in case
    // the mesh-join cache delivery missed any head.
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        { return nodes->getNodes()[0].pubsub->getPeerCount(
                   GlobaldbReliabilityTest::fullTopicName( GlobaldbReliabilityTest::kTopic ) ) >= 1; },
        WAIT_TIMEOUT,
        "publisher learned the joiner's topic subscription",
        nullptr );
    EXPECT_OUTCOME_TRUE_1( publisher.GetCRDTDataStore()->BroadcastHeadsForTopics( { GlobaldbReliabilityTest::kTopic } ) );

    // The subtree completes through the serving peer: every chain value
    // applied, every chain block persisted, the head sealed and recorded.
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            return GlobaldbReliabilityTest::entryApplied( joiner, entry_a ) &&
                   GlobaldbReliabilityTest::entryApplied( joiner, entry_b ) &&
                   GlobaldbReliabilityTest::entryApplied( joiner, entry_c ) &&
                   joiner.GetRaw( GlobaldbReliabilityTest::blockKeyOf( entry_b.cid ) ).has_value() &&
                   joiner.GetRaw( GlobaldbReliabilityTest::blockKeyOf( entry_a.cid ) ).has_value() &&
                   GlobaldbReliabilityTest::rawSealKeyPresent( joiner, entry_c.cid ) &&
                   GlobaldbReliabilityTest::headListContains( joiner, entry_c.cid );
        },
        WAIT_TIMEOUT,
        "joiner completed the subtree walk and converged on the chained head",
        nullptr );

    // The whole chain was served by the live peer (exactly-once per
    // block). Exact-count ground truth (02-02, D-16): the same three
    // variability levers are controlled by construction as in
    // FailoverCreditRealSwarm above - mesh-join announcement redelivery
    // is this scenario's own driver and is cache-gated post-convergence,
    // the rebroadcast backstop is a 60 s-class cadence outside the 25 s
    // WAIT_TIMEOUT bounds, and no job failed so the retry ladder never
    // armed. The single DAG worker serializes the root jobs and every
    // getNode checks the cache first, so each of the three chain blocks
    // (a, b, c) is dialed and served exactly once regardless of which
    // job's walk reaches it first.
    EXPECT_EQ( GlobaldbReliabilityTest::dialAttemptsOf( *joinerSyncer, livePeer ), 3U )
        << "live: one dial per chain block";
    EXPECT_EQ( GlobaldbReliabilityTest::blocksServedOf( *joinerSyncer, livePeer ), 3U )
        << "live: one serve credit per chain block (exactly-once)";

    // The fabricated peer was never dialed anywhere in this scenario: the
    // child fetches never had it in their route lists, and the head's own
    // fetch resolved to the live peer through the advisory ordering (the
    // live peer's accumulated serve credit outranks the unknown fabricated
    // route-first entry - the designed REL-02 demotion). Subtree
    // fetchability independent of any dead peer's dialability (ATTR-03).
    EXPECT_EQ( GlobaldbReliabilityTest::dialAttemptsOf( *joinerSyncer, deadPeer ), 0U );
    const auto deadBlacklist = joinerSyncer->GetBlacklistSnapshot( deadPeer );
    EXPECT_EQ( deadBlacklist.failures, 0U )
        << "dead: zero dials leave zero blacklist entries - never blamed";
    EXPECT_FALSE( deadBlacklist.ever_connected );
}

/// SC#1..SC#5 integration proof: a fresh joiner converges end-to-end through
/// the reachable peers with the fabricated dead route ahead of them, with
/// bounded, escalating (never flat-treadmill) dials to the dead peer -
/// observed through the stats and blacklist snapshots, never log forensics.
///
/// Topology: publisher + joiner + a second live peer. The joiner starts with
/// ONLY the fabricated dead route (injected through the broadcaster's public
/// AddSingleCIDInfo - the D-08 fabricated PeerId/address pair, plus the
/// fetch trigger, with no live route yet), so the first fetches exhaust the
/// dead route and the failed-root retry ladder re-dials it at ladder
/// cadence; once both live peers' announcements arrive, convergence routes
/// through a live option.
TEST_F( GlobaldbReliabilityTest, EndToEndConvergenceBoundedDials )
{
    // The flat 100 ms backoff compression (the finality-fault suite's RAII
    // guard) for the whole scenario: ladder releases become observable
    // inside the test window. Restored on every exit path.
    const sgns::crdt::BlacklistBackoffGuard backoffGuard( 100 );

    auto nodes = std::make_unique<GlobaldbReliabilityTest::NodeCollection>();
    nodes->addNode( "globaldb_reliability_e2e_publisher" );
    nodes->addNode( "globaldb_reliability_e2e_joiner" );
    nodes->addNode( "globaldb_reliability_e2e_second_live" );
    ASSERT_EQ( nodes->getNodes().size(), 3U );
    auto &publisher = *nodes->getNodes()[0].db;
    auto &joiner    = *nodes->getNodes()[1].db;
    auto &second    = *nodes->getNodes()[2].db;
    ASSERT_FALSE( publisher.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    ASSERT_FALSE( joiner.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    joiner.AddListenTopic( GlobaldbReliabilityTest::kTopic );
    ASSERT_FALSE( second.AddBroadcastTopic( GlobaldbReliabilityTest::kTopic ).has_error() );
    second.AddListenTopic( GlobaldbReliabilityTest::kTopic );

    // The publisher seeds the shared value while everyone is offline.
    const auto entry = GlobaldbReliabilityTest::SeedEntryOn(
        publisher, "/reliability/e2e", "E2E_VALUE", { GlobaldbReliabilityTest::kTopic } );
    ASSERT_TRUE( GlobaldbReliabilityTest::headListContains( publisher, entry.cid ) );

    // The second live peer converges FIRST (its own copy of the head - the
    // second live route the joiner will see).
    nodes->connectNodes( 0, 2 );
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        { return nodes->getNodes()[0].pubsub->getPeerCount(
                   GlobaldbReliabilityTest::fullTopicName( GlobaldbReliabilityTest::kTopic ) ) >= 1; },
        WAIT_TIMEOUT,
        "publisher learned the second live peer's topic subscription",
        nullptr );
    EXPECT_OUTCOME_TRUE_1( publisher.GetCRDTDataStore()->BroadcastHeadsForTopics( { GlobaldbReliabilityTest::kTopic } ) );
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            return GlobaldbReliabilityTest::entryApplied( second, entry ) &&
                   GlobaldbReliabilityTest::rawSealKeyPresent( second, entry.cid ) &&
                   GlobaldbReliabilityTest::headListContains( second, entry.cid );
        },
        WAIT_TIMEOUT,
        "second live peer converged on the seeded head",
        nullptr );

    auto       joinerSyncer = joiner.GetDagSyncer();
    const auto deadPeer     = makePeerId( 0xC3 );
    ASSERT_TRUE( joinerSyncer != nullptr );

    // The joiner starts with ONLY the fabricated dead route and the fetch
    // trigger it implies - no live route, no live announcement yet (the
    // joiner is still offline from both live peers).
    {
        const auto deadBytes = deadPeer.toVector();
        const std::string deadIdBytes( reinterpret_cast<const char *>( deadBytes.data() ), deadBytes.size() );
        ASSERT_TRUE( joiner.GetBroadcaster()->AddSingleCIDInfo( entry.cid.toString().value(),
                                                                deadIdBytes,
                                                                "/ip4/127.0.0.2/tcp/9" ) );
    }

    // First fetch: the fabricated-only route is dialed once, fails, and the
    // root job exhausts - the retry ladder owns the re-attempts.
    ASSERT_WAIT_FOR_CONDITION( [&] { return GlobaldbReliabilityTest::dialAttemptsOf( *joinerSyncer, deadPeer ) >= 1; },
                               WAIT_TIMEOUT,
                               "initial dial on the fabricated peer was observed",
                               nullptr );
    const auto backoffAtFirstDial = joinerSyncer->GetBlacklistSnapshot( deadPeer ).backoff_attempts;

    // The first ladder retry (FAILED_ROOT_RETRY_BASE_DELAY, 5 s) re-dials
    // the fabricated peer after the 100 ms backoff release - the release
    // observation is what grows backoff_attempts (escalating, never
    // resetting).
    ASSERT_WAIT_FOR_CONDITION( [&] { return GlobaldbReliabilityTest::dialAttemptsOf( *joinerSyncer, deadPeer ) >= 2; },
                               WAIT_TIMEOUT,
                               "first ladder retry re-dialed the fabricated peer after the backoff release",
                               nullptr );
    const auto backoffAtFirstRetry = joinerSyncer->GetBlacklistSnapshot( deadPeer ).backoff_attempts;
    EXPECT_GE( backoffAtFirstRetry, 1U );

    // Inject the live routes: connect the joiner to BOTH live peers
    // (one-direction dials, each awaited), then both live peers broadcast
    // their heads - the announcements append live routes AFTER the
    // fabricated one and flip the failed root job back to PENDING.
    nodes->connectNodes( 0, 1 );
    nodes->connectNodes( 2, 1 );
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            return nodes->getNodes()[0].pubsub->getPeerCount(
                       GlobaldbReliabilityTest::fullTopicName( GlobaldbReliabilityTest::kTopic ) ) >= 1 &&
                   nodes->getNodes()[2].pubsub->getPeerCount(
                       GlobaldbReliabilityTest::fullTopicName( GlobaldbReliabilityTest::kTopic ) ) >= 1;
        },
        WAIT_TIMEOUT,
        "both live peers learned the joiner's topic subscription",
        nullptr );
    EXPECT_OUTCOME_TRUE_1( publisher.GetCRDTDataStore()->BroadcastHeadsForTopics( { GlobaldbReliabilityTest::kTopic } ) );
    EXPECT_OUTCOME_TRUE_1( second.GetCRDTDataStore()->BroadcastHeadsForTopics( { GlobaldbReliabilityTest::kTopic } ) );

    // Convergence through a reachable peer, and head equality with the
    // publisher (the head map: which CIDs head which topics).
    ASSERT_WAIT_FOR_CONDITION(
        [&]
        {
            return GlobaldbReliabilityTest::entryApplied( joiner, entry ) &&
                   GlobaldbReliabilityTest::rawSealKeyPresent( joiner, entry.cid ) &&
                   GlobaldbReliabilityTest::headListContains( joiner, entry.cid );
        },
        WAIT_TIMEOUT,
        "joiner converged end-to-end through a reachable live peer",
        nullptr );
    const auto joinerHeads   = joiner.GetCRDTHeadList();
    const auto publisherHeads = publisher.GetCRDTHeadList();
    ASSERT_FALSE( joinerHeads.has_error() );
    ASSERT_FALSE( publisherHeads.has_error() );
    EXPECT_EQ( joinerHeads.value().first, publisherHeads.value().first );

    // The documented bounded-dials bound (research Open Question 3,
    // resolved per plan 01-04 Task 2): the ladder-expected count is the
    // number of ladder releases inside the convergence window under the
    // RAII-guarded flat 100 ms backoff override. This scenario's window:
    // the initial fabricated-only dial (t0), the first failed-root retry
    // at t0+5 s (FAILED_ROOT_RETRY_BASE_DELAY), and - because the live
    // routes are injected after that first retry - at most one further
    // release-then-redial in the convergence pass. The second ladder step
    // (t0+15 s) never fires: the successful fetch clears the retry entry.
    // The observed steady count is 2: the advisory reliability ordering
    // (plan 01-02) demotes the fabricated peer - failures-only scores 0.0
    // against the unknown live peers' 0.5 - so the convergence pass dials
    // a live peer first and never reaches the dead one. The bound asserts
    // 4 = initial + 2 ladder steps + 1 convergence-pass redial.
    const auto deadDialsFinal = GlobaldbReliabilityTest::dialAttemptsOf( *joinerSyncer, deadPeer );
    EXPECT_GE( deadDialsFinal, 2U );
    EXPECT_LE( deadDialsFinal, 4U );

    // Escalating, never resetting (the SC#2 real-swarm echo): backoff
    // attempts grew across the window from the first-dial baseline and
    // never dropped below the mid-window observation.
    const auto deadBlacklistFinal = joinerSyncer->GetBlacklistSnapshot( deadPeer );
    EXPECT_GT( deadBlacklistFinal.backoff_attempts, backoffAtFirstDial );
    EXPECT_GE( deadBlacklistFinal.backoff_attempts, backoffAtFirstRetry );
    EXPECT_GE( deadBlacklistFinal.failures, 2U );
    EXPECT_FALSE( deadBlacklistFinal.ever_connected );

    // The convergence was served by a live peer, never the fabricated one.
    const auto livePeer = nodes->getNodes()[0].pubsub->GetHost()->getId();
    const auto secondPeer = nodes->getNodes()[2].pubsub->GetHost()->getId();
    const uint64_t liveServes = GlobaldbReliabilityTest::blocksServedOf( *joinerSyncer, livePeer ) +
                                 GlobaldbReliabilityTest::blocksServedOf( *joinerSyncer, secondPeer );
    EXPECT_GE( liveServes, 1U );
    EXPECT_EQ( GlobaldbReliabilityTest::blocksServedOf( *joinerSyncer, deadPeer ), 0U );
}
