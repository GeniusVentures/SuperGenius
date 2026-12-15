#ifndef SUPERGENIUS_GRAPHSYNC_DAGSYNCER_HPP
#define SUPERGENIUS_GRAPHSYNC_DAGSYNCER_HPP

#include <memory>
#include <chrono>
#include <atomic>
#include <functional>

#include <libp2p/host/host.hpp>
#include <ipfs_lite/ipfs/merkledag/impl/merkledag_service_impl.hpp>
#include <ipfs_lite/ipfs/graphsync/graphsync.hpp>

#include <storage/buffer_map_types.hpp>

#include "crdt/dagsyncer.hpp"
#include "base/logger.hpp"

namespace sgns::crdt
{
    /**
   * @brief A DAGSyncer is an abstraction to an IPLD-based p2p storage layer.
   * A DAGSyncer is a DAGService with the ability to publish new ipld nodes
   * to the network, and retrieving others from it.
   */
    class GraphsyncDAGSyncer : public DAGSyncer, public std::enable_shared_from_this<GraphsyncDAGSyncer>
    {
    public:
        using IpfsDatastore      = ipfs_lite::ipfs::IpfsDatastore;
        using Graphsync          = ipfs_lite::ipfs::graphsync::Graphsync;
        using ResponseMetadata   = ipfs_lite::ipfs::graphsync::ResponseMetadata;
        using Extension          = ipfs_lite::ipfs::graphsync::Extension;
        using ResponseStatusCode = ipfs_lite::ipfs::graphsync::ResponseStatusCode;
        using Multiaddress       = libp2p::multi::Multiaddress;
        using Multihash          = libp2p::multi::Multihash;
        using PeerId             = libp2p::peer::PeerId;
        using Subscription       = libp2p::protocol::Subscription;
        using Logger             = base::Logger;
        using BlockCallback      = Graphsync::BlockCallback;

        /// @brief Injectable steady-clock source (D-06/D-07): all timing state
        ///        EXCEPT the getNode budget reads through it so logic-level
        ///        tests are hermetic - stats recency, decay/idle horizons,
        ///        and (02-01, SC#2) the blacklist and CID-failure expiry
        ///        timestamps. The getNode budget keeps its own wall-clock
        ///        source (kTotalFetchTimeout is a real wall-time bound on
        ///        fetch latency, deliberately not clock-scriptable).
        using SteadyClockFn = std::function<std::chrono::steady_clock::time_point()>;

        // New peer registry types
        using PeerKey      = size_t; // Unique identifier for a peer in our registry
        using PeerEntry    = std::pair<PeerId, std::vector<Multiaddress>>;
        using RouteMapType = std::map<CID, std::vector<PeerKey>>; // Maps CIDs to ordered peer registry keys

        enum class Error : uint8_t
        {
            CID_NOT_FOUND = 0,     ///< The requested CID wasn't found
            ROUTE_NOT_FOUND,       ///< Route for the CID wasn't found
            PEER_BLACKLISTED,      ///< The peer that has the CID is blacklisted
            TIMED_OUT,             ///< The request has timed out
            DAGSYNCER_NOT_STARTED, ///< Start wasn't called, or StopSync was called
            GRAPHSYNC_IS_NULL,     ///< Graphsync member is nullptr
            HOST_IS_NULL,          ///< Host member is nullptr
            IN_FLIGHT_BLOCKED,     ///< The vendored one-in-flight guard blocked this fetch attempt (the peer was not tried)
            ALL_ROUTES_EXHAUSTED,  ///< Route entries existed but every candidate was skipped or failed (distinct from ROUTE_NOT_FOUND: a route entry existed at all)
        };

        struct BlacklistEntry
        {
            uint64_t timestamp;        // When the peer was last updated (milliseconds since epoch, blacklist subsystem only)
            uint64_t failures;         // Number of consecutive failures
            bool     ever_connected;   // Flag indicating if we've ever successfully connected
            uint64_t backoff_attempts; // Count of backoff attempts (for exponential calculation)

            BlacklistEntry( uint64_t time, uint64_t count, bool connected = false ) :
                timestamp( time ), failures( count ), ever_connected( connected ), backoff_attempts( 0 )
            {
            }
        };

        /// @brief Per-CID serving-peer attribution record (VEND-01): armed by
        ///        getNode immediately before RequestNode so a delivered block
        ///        credits the peer whose accepted request it answered -
        ///        zombie late-deliveries included. Torn down only on
        ///        generation-matched terminal observation (VEND-02).
        /// @note Because the vendored layer admits exactly one in-flight
        ///       request per CID (its one-in-flight guard) and SuperGenius
        ///       issues only empty selectors (one block per response), the
        ///       CID-keyed carry is unambiguous for this deployment's request
        ///       pattern; selectors/batching would require re-validation.
        struct AttributionEntry
        {
            PeerKey  peer;           ///< registry key of the peer whose request armed this entry
            uint64_t generation = 0; ///< arm-time generation; stale-signal teardown guard
        };

        /// @brief Per-peer verification counters (REL-01/OBS-01, stats v0).
        /// @note The first event creates the entry (the P6 asymmetry fix:
        ///       credit on a never-failed peer must be observable); a
        ///       successful serve never resets dial_failures (SC#3).
        struct PeerReliabilityStats
        {
            uint64_t dial_attempts = 0; ///< RequestNode calls issued to this peer
            uint64_t dial_failures = 0; ///< connection-class failures (BlackListPeer path only)
            uint64_t blocks_served = 0; ///< attributed serve-credit events
            std::chrono::steady_clock::time_point last_dial_failure{}; ///< injected-clock recency
            std::chrono::steady_clock::time_point last_serve{};        ///< injected-clock recency
        };

        /// @brief By-value copy of the whole per-peer stats table.
        using PeerStatsSnapshot = std::map<PeerKey, PeerReliabilityStats>;

        /// @brief Pure, side-effect-free view of one peer's blacklist state.
        struct BlacklistSnapshot
        {
            uint64_t failures           = 0;  ///< consecutive failures
            uint64_t backoff_attempts   = 0;  ///< expiry-driven retries observed
            uint64_t backoff_timeout_ms = 0;  ///< getBackoffTimeout(failures-1, ever_connected) preview
            bool     ever_connected     = false; ///< connection credit flag
        };

        /// @brief Session-aggregate skip-reason counters (D-03/OBS-02): one
        ///        class per skip decision in the getNode loop, so zombie
        ///        frequency and no-route resets are measurable without log
        ///        forensics. The snapshot surface (GetSkipCounters) feeds
        ///        the CrdtDatastore health rollup.
        /// @note no_route (zero route entries) and skipped_blacklist /
        ///       skipped_cid_suppression (candidates existed but were
        ///       skipped) stay SEPARATE classes: the former is the
        ///       ROUTE_NOT_FOUND terminal, the latter two feed the
        ///       ALL_ROUTES_EXHAUSTED terminal (adjacent-but-distinct
        ///       reasons, OBS-02).
        struct SkipReasonCounters
        {
            uint64_t in_flight_blocked = 0;       ///< fetch attempts failed fast by the vendored one-in-flight guard
            uint64_t no_route = 0;                ///< fetch attempts that found no route entry at all
            uint64_t skipped_blacklist = 0;       ///< candidate peers skipped because connection-blacklisted
            uint64_t skipped_cid_suppression = 0; ///< candidate peers skipped by per-(peer, CID) failure suppression
            uint64_t budget_exhausted = 0;        ///< fetch attempts abandoned at the total time budget
        };

        GraphsyncDAGSyncer( std::shared_ptr<IpfsDatastore> block_datastore,
                            std::shared_ptr<Graphsync>     graphsync,
                            std::shared_ptr<libp2p::Host>  host,
                            SteadyClockFn                  steadyNow = nullptr );

        ~GraphsyncDAGSyncer() override
        {
            logger_->debug( "~GraphsyncDAGSyncer CALLED" );
            // Stop graphsync while our members are still alive so the
            // implicit ~GraphsyncImpl teardown is a no-op (started_ ==
            // false) instead of cancelling requests during member
            // destruction, when the mutexes those request paths guard
            // (request_status_mutex_ etc.) are already gone. Defense-in-
            // depth, not a fix for an observed re-entry: request callbacks
            // capture weak_from_this(), which fails to lock during
            // destruction, so they no-op anyway. (The 2026-09-19 macOS
            // app-quit SIGABRT in this area was traced to the embedding
            // app tearing its GlobalDB down while node threads were still
            // live, and is fixed there.)
            StopSync();
        }

        outcome::result<void> Listen( const Multiaddress &listen_to );

        /** Starts instance and subscribes to blocks */
        outcome::result<void> StartSync();

        void AddRoute( const CID &cid, const PeerId &peer, std::vector<Multiaddress> address );

        /// Copies every parent route to the child, preserving its existing peer order.
        void InheritRoutes( const CID &parent, const CID &child ) override;

        // DAGService interface implementation
        outcome::result<void> addNode( std::shared_ptr<const ipfs_lite::ipld::IPLDNode> node ) override;

        outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> getNode( const CID &cid ) const override;

        outcome::result<void> removeNode( const CID &cid ) override;

        /** Stages the removal of a block's raw storage key into the
        * caller-owned batch. The staged key is exactly CID::toBytes() -- the
        * block-bytes key of the vendored RocksdbDatastore (its encode() at
        * thirdparty/ipfs-lite-cpp/ipfs_lite/ipfs/impl/datastore_rocksdb.cpp:14-18);
        * this method is the ONE SuperGNUS-side home of that key format.
        *
        * The seal marker (the vendored seal(), datastore_rocksdb.cpp:48-56) is
        * a DIFFERENT key and is deliberately never constructed here: it is the
        * traversal terminator that prevents re-fetch storms on the single DAG
        * worker, so erasing a block must never erase its seal.
        *
        * The immediate node-removal override directly above stays dormant
        * (zero production callers) because its chain executes its own
        * standalone db->Delete and cannot join an external WriteBatch;
        * staging into the caller's batch is what makes the atomic one-commit
        * erase of PRUNE-02 possible. The caller (the GlobalDB compose) owns
        * the single commit.
        * @param cid CID whose block bytes are staged for removal
        * @param aBatch caller-owned batch to stage the remove into; never
        * committed by this function
        * @return outcome::success on success or outcome::failure otherwise
        */
        outcome::result<void> StageBlockRemoval( const CID &cid, const std::unique_ptr<storage::BufferBatch> &aBatch );

        /** Byte-level block presence: true iff raw block BYTES exist for
        * @p cid in the block store, with NO parse attempted. This is the
        * discriminator HasBlock cannot provide (HasBlock = parse success of
        * the node OR an LRU hit, so a PRESENT-but-corrupt block answers
        * false there); the erase-side block gate uses it to tell an ABSENT
        * block (erased -- erase-completing evidence) from a corrupt one
        * (fail closed). Consults the same CID::toBytes() keying as
        * StageBlockRemoval (the one block-key home) through the vendored
        * RocksdbDatastore::contains.
        * @param cid CID whose raw block bytes are probed
        * @return true when bytes exist; false when absent; failure only on
        *         a store read error (fail closed at the caller)
        */
        outcome::result<bool> HasRawBlockBytes( const CID &cid ) const;

        outcome::result<size_t> select(
            gsl::span<const uint8_t>                                                     root_cid,
            gsl::span<const uint8_t>                                                     selector,
            std::function<bool( std::shared_ptr<const ipfs_lite::ipld::IPLDNode> node )> handler ) const override;

        outcome::result<std::shared_ptr<ipfs_lite::ipfs::merkledag::Leaf>> fetchGraph( const CID &cid ) const override;

        outcome::result<std::shared_ptr<ipfs_lite::ipfs::merkledag::Leaf>> fetchGraphOnDepth(
            const CID &cid,
            uint64_t   depth ) const override;

        outcome::result<bool> HasBlock( const CID &cid ) const override;

        outcome::result<bool> HasStoredBlock( const CID &cid ) const override;

        outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GetNodeWithoutRequest(
            const CID &cid ) const override;

        outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GetStoredNode( const CID &cid ) const override;

        outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GetNodeFromMerkleDAG( const CID &cid ) const;

        std::pair<LinkInfoSet, LinkInfoSet> TraverseCIDsLinks( ipfs_lite::ipld::IPLDNode &node,
                                                               std::string                link_name = "",
                                                               LinkInfoSet                visited = {} ) const override;

        outcome::result<void> markResolved( const CID &cid ) override;
        outcome::result<bool> isResolved( const CID &cid ) const override;
        /* Returns peer ID */
        outcome::result<PeerId> GetId() const;

        outcome::result<libp2p::peer::PeerInfo> GetPeerInfo() const;

        void AddToBlackList( const PeerId &peer ) const;

        bool IsOnBlackList( const PeerId &peer ) const;

        /**
         * @brief Test-only configuration seam for the blacklist backoff timeout
         *        (developer directive 2026-09-03).
         * @param override_ms flat backoff timeout in MILLISECONDS; 0 restores
         *        production defaults (5000*2^failures capped at 30000 ms
         *        ever-connected, 10000*2^failures capped at 1800000 ms
         *        never-connected).
         * @note The value is milliseconds so tests may configure a sub-second
         *       backoff and observe blacklist expiry within a test window.
         *       No production caller may invoke this method.
         */
        static void SetBlacklistBackoffTimeoutForTest( uint64_t override_ms );

        /**
         * @brief By-value copy of the per-peer reliability stats table
         *        (dial_attempts / dial_failures / blocks_served, OBS-01).
         * @return snapshot map keyed by registry PeerKey; empty when no
         *         verified event has been recorded yet.
         * @note Observation seam for tests and (later) the health rollup;
         *       takes peer_stats_mutex_ alone - the one-map-one-mutex
         *       convention; never mutates.
         */
        PeerStatsSnapshot GetPeerStatsSnapshot() const;

        /**
         * @brief Pure snapshot of one peer's blacklist entry.
         * @param peer registry peer whose blacklist state is observed.
         * @return failures / backoff_attempts / ever_connected as stored,
         *         plus the backoff the entry currently yields via
         *         getBackoffTimeout(failures-1, ever_connected); a peer
         *         with no entry reports the all-zero default snapshot.
         * @note Unlike IsOnBlackList, reads NEVER mutate on expiry (the
         *       P13 observer-effect anti-pattern): backoff_attempts and
         *       timestamp are untouched, so repeated reads return
         *       byte-identical snapshots.
         */
        BlacklistSnapshot GetBlacklistSnapshot( const PeerId &peer ) const;

        /**
         * @brief Point-in-time copy of the session-aggregate skip-reason
         *        counters (D-03/OBS-01/OBS-02).
         * @return all five counters (in_flight_blocked, no_route,
         *         skipped_blacklist, skipped_cid_suppression,
         *         budget_exhausted) as a plain-value snapshot.
         * @note Pure read of the relaxed atomics (the failedRootRetryCount_
         *       atomic-mirror pattern: the single DAG worker thread is the
         *       sole writer, snapshot readers never block it). The
         *       CrdtDatastore health snapshot and the periodic WARN rollup
         *       consume this surface. In-flight-blocked failures never
         *       connection-blacklist any peer (D-01) - the counter counts,
         *       the blame never lands.
         */
        SkipReasonCounters GetSkipCounters() const;

        /**
         * @brief The single time authority for new timing state (D-06).
         * @return the injected steady clock's current time point;
         *         production returns steady_clock::now(), logic-level
         *         tests inject the ManualClock.
         * @note The CrdtDatastore's sync-health rollup cadence reads through
         *       this accessor so ONE clock governs the whole cadence chain
         *       (rollup gate, stats recency/decay, idle-horizon sweeps) -
         *       no second clock source, no dedicated timer.
         */
        std::chrono::steady_clock::time_point GetSteadyClockNow() const;

        /**
         * @brief Decayed reliability score for one registry peer (REL-01).
         * @param peer registry key of the peer to score.
         * @return S'/(S'+F') over lazily decayed counters, where each
         *         class's counter decays toward ~1% of its raw value
         *         across kStatsIdleHorizon since that class's last event;
         *         exactly 0.5 for a peer with no entry or all-zero
         *         counters (neutral-mid: above known-bad, below
         *         proven-good), 0.0 for a failures-only peer, 1.0 for a
         *         serves-only peer.
         * @note Reads are pure - no entry is created by a score read and
         *       no counter or timestamp is mutated. Decay is computed
         *       from raw counters plus timestamps at read time through
         *       the injected clock (D-06: NO background decay timer), so
         *       scores are fully deterministic under a scripted clock.
         *       The mutex is held only to copy the entry; all arithmetic
         *       runs outside the lock.
         */
        double ReliabilityScore( PeerKey peer ) const;

        /**
         * @brief Drop stats entries idle beyond kStatsIdleHorizon (D-04).
         * @note Stats-only idle retention bounding the stats table:
         *       routing_ and peer_registry_ are untouched (the registry
         *       stays stable/append-only). Lazy eviction riding read-time
         *       cleanup or a periodic rollup cadence - NEVER a dedicated
         *       background timer (D-06). An entry's most recent verified
         *       event of either class (last_serve / last_dial_failure)
         *       defines its idle age.
         */
        void SweepStaleStats();

        void                  InitCIDBlock( const CID &cid ) override;
        bool                  IsCIDInCache( const CID &cid ) const override;
        outcome::result<void> DeleteCIDBlock( const CID &cid ) override;

        void Stop() override;

    private:
        /// Logic-level unit suite (test/src/graphsync) reads the stats
        /// timing constants and seeds the all-zero-entry neutral-mid case
        /// (no public surface creates one); everything else drives through
        /// the public seam.
        friend class GraphsyncDAGSyncerTest;

        // Per-(peer, CID) re-request suppression. Must stay below CrdtDatastore's
        // failed-root retry cadence (5s base doubling to a 60s cap), or local
        // retries against a sole route no-op: at 30s the first two retries (t+5s,
        // t+15s) deterministically skip the only route and burn their budget.
        static constexpr std::chrono::seconds CID_FAILURE_SUPPRESSION{ 4 };

        // Stats-only idle retention horizon (D-04/D-05): a stats entry with
        // no verified event for this long is dropped by SweepStaleStats so
        // the table stays bounded (no second unbounded structure - routing_
        // and peer_registry_ are never swept). 45 min is the midpoint of the
        // ladder-aligned 30-60 min window and sits ABOVE the never-connected
        // 30-min blacklist cap, so a peer silent for 30 min still holds
        // evidence; a peer silent past the horizon re-enters as neutral-mid
        // (semantically consistent with the ladder cap).
        static constexpr std::chrono::minutes kStatsIdleHorizon{ 45 };

        // Lazy decay floor (D-05/D-06): a counter's effective weight decays
        // to ~1% of its raw value across one idle horizon (the gossipsub
        // DecayToZero analog) - recent evidence dominates and stale evidence
        // fades, all computed on read (no background timer).
        static constexpr double kStatsDecayFloor = 0.01;

        outcome::result<ipfs_lite::ipfs::graphsync::Subscription> RequestNode(
            const PeerId                              &peer,
            boost::optional<std::vector<Multiaddress>> address,
            const CID                                 &root_cid,
            uint64_t                                   attribution_generation ) const;

        void RequestProgressCallback( ResponseStatusCode code, const std::vector<Extension> &extensions ) const;
        void BlockReceivedCallback( const CID &cid, common::Buffer buffer );

        /** Stops instance */
        void StopSync() override;

        // Helper methods for the peer registry
        PeerKey                    RegisterPeer( const PeerId &peer, std::vector<Multiaddress> address );
        outcome::result<PeerEntry> GetPeerById( PeerKey id ) const;

        bool AddCIDBlock( const CID &cid, const std::shared_ptr<ipfs_lite::ipld::IPLDNode> &block );
        outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GrabCIDBlock( const CID &cid ) const;

        outcome::result<void> BlackListPeer( const PeerId &peer ) const;

        outcome::result<std::vector<PeerKey>> GetRouteKeys( const CID &cid ) const;
        outcome::result<PeerEntry>            GetRoute( const CID &cid ) const;
        void                                  MoveRoutePeerToFront( const CID &cid, PeerKey peerKey ) const;
        void                                  EraseRoute( const CID &cid );

        static bool                         IsConnectionFailureStatus( ResponseStatusCode code );
        void                                SetRequestStatus( const CID &cid, ResponseStatusCode code ) const;
        boost::optional<ResponseStatusCode> GetRequestStatus( const CID &cid ) const;
        void                                ClearRequestStatus( const CID &cid ) const;

        /// Using exponential backoff for both cases but with different base values;
        /// returns MILLISECONDS; a nonzero test override short-circuits the formula.
        static uint64_t getBackoffTimeout( uint64_t attempts, bool ever_connected );

        /// Test-only flat override (milliseconds) for getBackoffTimeout; 0 == production formula.
        static std::atomic<uint64_t> blacklist_backoff_override_ms_for_test_;

        /// record successful connections
        void RecordSuccessfulConnection( const PeerId &peer ) const;

        /// CID-specific failure tracking methods
        void RecordCIDFailure( const PeerId &peer, const CID &cid ) const;
        bool HasRecentCIDFailure( const PeerId &peer, const CID &cid ) const;
        void ClearCIDFailure( const PeerId &peer, const CID &cid ) const;

        /// @name Attribution-carry leaf helpers (VEND-01/VEND-02)
        /// Each locks attribution_mutex_ alone - never another map's lock,
        /// never a callback or logging-heavy work under the lock.
        ///@{
        uint64_t                    ArmAttribution( const CID &cid, PeerKey peer ) const;
        boost::optional<AttributionEntry> LookupAttribution( const CID &cid ) const;
        void                        TeardownAttributionIfGeneration( const CID &cid, uint64_t generation ) const;
        ///@}

        /// @name Per-peer stats leaf helpers (REL-01/OBS-01 stats v0)
        /// Each locks peer_stats_mutex_ alone; the first event creates the
        /// entry; one debug-level log line per event class (P12/OBS-01).
        ///@{
        void RecordPeerDialAttempt( PeerKey peer ) const;
        void RecordPeerServed( PeerKey peer ) const;
        void RecordPeerDialFailure( PeerKey peer ) const;
        ///@}

        /// @name D-03/OBS-02 skip-reason counter leaves (one per class)
        /// Each bumps its relaxed atomic and logs one debug line - the
        /// getNode fetch loop is the sole writer (no lock, no mutex).
        ///@{
        void RecordInFlightBlocked() const;
        void RecordNoRoute() const;
        void RecordSkippedBlacklist() const;
        void RecordSkippedCidSuppression() const;
        void RecordBudgetExhausted() const;
        ///@}

        /// Registry reverse lookup (PeerId -> PeerKey) so BlackListPeer can
        /// record stats without changing its PeerId-facing signature.
        boost::optional<PeerKey> FindPeerKey( const PeerId &peer ) const;

        bool             started_ = false;
        std::vector<CID> unexpected_blocks;

        mutable std::mutex                                                dagMutex_;
        /// The block-bytes store the DAG service was built on (kept for the
        /// raw byte-presence probe HasRawBlockBytes; same instance as the
        /// service's).
        std::shared_ptr<IpfsDatastore>                                    block_datastore_;
        std::shared_ptr<ipfs_lite::ipfs::merkledag::MerkleDagServiceImpl> dagService_;
        // ipfs_lite::ipfs::merkledag::MerkleDagServiceImpl dagService_;
        std::shared_ptr<Graphsync> graphsync_;

        std::shared_ptr<libp2p::Host> host_;

        Logger logger_ = base::createLogger( "GraphsyncDAGSyncer" );

        // keeping subscriptions alive, otherwise they cancel themselves
        // class Subscription have non-copyable constructor and operator, so it can not be used in std::vector
        // std::vector<Subscription> requests_;
        std::map<CID,
                 std::tuple<std::shared_ptr<Subscription>,
                            std::shared_ptr<std::promise<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>>>>
            requests_;

        // New peer registry - stores unique peers and their addresses
        std::vector<PeerEntry>    peer_registry_;
        std::map<PeerId, PeerKey> peer_index_; // Maps PeerIds to registry indices
        mutable std::mutex        registry_mutex_;

        // Routing table that references peers in the registry
        mutable RouteMapType routing_;
        mutable std::mutex   routing_mutex_;

        mutable std::map<Multihash, BlacklistEntry> blacklist_;
        mutable std::mutex                          blacklist_mutex_;

        // Track CID-specific failures per peer to avoid re-requesting CIDs that peers don't have
        mutable std::map<std::pair<Multihash, CID>, uint64_t> cid_failures_; // peer+cid -> timestamp of failure
        mutable std::mutex                                    cid_failures_mutex_;

        // Track last graphsync response code per CID to distinguish connectivity from content failures
        mutable std::map<CID, ResponseStatusCode> request_status_;
        mutable std::mutex                        request_status_mutex_;

        // Per-CID serving-peer attribution (VEND-01): armed by getNode right
        // before RequestNode so BlockReceivedCallback credits the peer whose
        // accepted request the block answers; generation-guarded teardown on
        // terminal observation only (VEND-02 - budget expiry and fail-fast
        // abort keep the entry so a late zombie delivery still credits).
        mutable std::map<CID, AttributionEntry> request_attribution_;
        mutable std::mutex                      attribution_mutex_;
        mutable uint64_t                        attribution_generation_ = 0; // guarded by attribution_mutex_

        // Per-peer verification counters (REL-01/OBS-01 stats v0); a sixth
        // independent map - never locked jointly with any other.
        mutable PeerStatsSnapshot peer_stats_;
        mutable std::mutex        peer_stats_mutex_;

        // Session-aggregate skip-reason counters (D-03/OBS-02): relaxed
        // atomics, no mutex - the single DAG worker thread is the sole
        // writer, snapshot readers (GetSkipCounters, the health rollup)
        // never block it and never tear (the failedRootRetryCount_
        // atomic-mirror pattern, one notch simpler: the atomics ARE the
        // storage - there is no guarded map to mirror).
        mutable std::atomic<uint64_t> skip_in_flight_blocked_{ 0 };
        mutable std::atomic<uint64_t> skip_no_route_{ 0 };
        mutable std::atomic<uint64_t> skip_skipped_blacklist_{ 0 };
        mutable std::atomic<uint64_t> skip_skipped_cid_suppression_{ 0 };
        mutable std::atomic<uint64_t> skip_budget_exhausted_{ 0 };

        /// Injected steady clock (D-06); the ctor binds nullptr to
        /// steady_clock::now() so production behavior is unchanged.
        SteadyClockFn steady_now_;

        std::map<CID, std::shared_ptr<ipfs_lite::ipld::IPLDNode>> received_blocks_;

        class LRUCIDCache
        {
        public:
            // Maximum number of blocks to store in the cache
            static constexpr size_t MAX_CACHE_SIZE = 250;

            void init( const CID &cid );
            bool add( const CID &cid, std::shared_ptr<ipfs_lite::ipld::IPLDNode> node );
            std::shared_ptr<ipfs_lite::ipld::IPLDNode> get( const CID &cid );
            bool                                       remove( const CID &cid );
            bool                                       contains( const CID &cid ) const;

            bool hasContent( const CID &cid ) const;

            size_t size() const
            {
                return cache_map_.size();
            }

            // Main storage: CID -> (Node, list iterator)
            std::map<CID, std::pair<std::shared_ptr<ipfs_lite::ipld::IPLDNode>, std::list<CID>::iterator>> cache_map_;

            // LRU list: most recently used at front, least recently used at back
            std::list<CID> lru_list_;

            mutable std::mutex mutex_;
        };

        mutable LRUCIDCache lru_cid_cache_;

        std::atomic<bool> is_stopped_{ false };
    };

}

/**
 * @brief       Macro for declaring error handling in the IBasicProof class.
 */
OUTCOME_HPP_DECLARE_ERROR_2( sgns::crdt, GraphsyncDAGSyncer::Error );

#endif
