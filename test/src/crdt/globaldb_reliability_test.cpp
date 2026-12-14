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
    const auto stats   = joinerSyncer->GetPeerStatsSnapshot();
    const auto liveKey = sgns::crdt::GraphsyncDAGSyncerTest::KeyOfPeer( *joinerSyncer, livePeer );
    const auto deadKey = sgns::crdt::GraphsyncDAGSyncerTest::KeyOfPeer( *joinerSyncer, deadPeer );
    ASSERT_TRUE( liveKey.has_value() );
    ASSERT_TRUE( deadKey.has_value() );

    // The live publisher served the block (ATTR-01 credit lands on the peer
    // whose request was answered, never on the route-list first entry).
    const auto liveStats = stats.find( *liveKey );
    ASSERT_TRUE( liveStats != stats.end() );
    EXPECT_GE( liveStats->second.blocks_served, 1U );

    // The fabricated peer was genuinely tried first (the bounded-dials
    // baseline for the fleet: one dial, then failover) - and it accumulated
    // no serve credit.
    const auto deadStats = stats.find( *deadKey );
    ASSERT_TRUE( deadStats != stats.end() );
    EXPECT_GE( deadStats->second.dial_attempts, 1U );
    EXPECT_EQ( deadStats->second.blocks_served, 0U );

    // ...and no connection credit anywhere: the blacklist snapshot shows the
    // fabricated peer never connected (ATTR-02), only failed.
    const auto deadBlacklist = joinerSyncer->GetBlacklistSnapshot( deadPeer );
    EXPECT_FALSE( deadBlacklist.ever_connected );
    EXPECT_GE( deadBlacklist.failures, 1U );
}
