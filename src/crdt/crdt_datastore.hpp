/**
 * @file       crdt_datastore.hpp
 * @brief      CRDT datastore class source file
 * @date       2025-04-04
 * @author     devcareer0
 * @author     Henrique A. Klein (hklein@gnus.ai)
 */

#ifndef SUPERGENIUS_CRDT_DATASTORE_HPP
#define SUPERGENIUS_CRDT_DATASTORE_HPP

#include <shared_mutex>
#include <future>
#include <atomic>
#include <chrono>
#include <queue>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <map>
#include <condition_variable>
#include <optional>
#include <thread>
#include <functional>

#include <boost/asio/steady_timer.hpp>
#include <ipfs_lite/ipld/ipld_node.hpp>
#include <primitives/cid/cid.hpp>

#include "base/logger.hpp"
#include "crdt/crdt_set.hpp"
#include "crdt/crdt_heads.hpp"
#include "crdt/broadcaster.hpp"
#include "crdt/dagsyncer.hpp"
#include "crdt/graphsync_dagsyncer.hpp"
#include "crdt/crdt_options.hpp"
#include "crdt/crdt_data_filter.hpp"
#include "crdt/crdt_callback_manager.hpp"
#include "crdt/globaldb/crdt_work_journal.hpp"
#include "storage/rocksdb/rocksdb.hpp"

namespace sgns
{
    class Blockchain;
    class ValidatorRegistry;
}

namespace sgns::crdt
{
    class CrdtSet; ///< Forward declaration of CRDT Set class

    /**
     * @brief       CRDT datastore class based on https://github.com/ipfs/go-ds-crdt
     */
    class CrdtDatastore : public std::enable_shared_from_this<CrdtDatastore>
    {
    public:
        using Buffer      = base::Buffer;
        using Logger      = base::Logger;
        using RocksDB     = storage::rocksdb;
        using QueryResult = RocksDB::QueryResult;
        using Delta       = pb::Delta;
        using Element     = pb::Element;
        using IPLDNode    = ipfs_lite::ipld::IPLDNode;

        using CRDTElementFilterCallback  = CRDTDataFilter::ElementFilterCallback;
        using CRDTNewElementCallback     = CRDTCallbackManager::NewDataCallback;
        using CRDTDeletedElementCallback = CRDTCallbackManager::DeletedDataCallback;

        using RecoveryElementGuard = std::function<outcome::result<bool>( const Element & )>;

        enum class ForcedWalkState
        {
            Idle,
            Queued,
            Running,
            Completed,
            Incomplete,
            Cancelled
        };

        struct ForcedWalkStatus
        {
            ForcedWalkState state            = ForcedWalkState::Idle;
            size_t          visited          = 0;
            size_t          fetched          = 0;
            size_t          restored         = 0;
            size_t          skipped_pruned   = 0;
            size_t          skipped_existing = 0;
            size_t          deferred         = 0;
            size_t          errors           = 0;
            bool            limit_reached    = false;
        };

        enum class JobStatus
        {
            PENDING,
            COMPLETED,
            FAILED,
            GIVEN_UP ///< Terminal: the failed-root retry ladder exhausted MAX_FAILED_ROOT_RETRIES - distinguishable from FAILED (still-retrying)
        };

        /// @brief Job-level failure accounting record (OBS-02): the RETAINED
        ///        reason per root CID. A repeated failure of the same CID
        ///        overwrites the record in place - attempts incremented,
        ///        last_failure updated, first_failure preserved, error
        ///        overwritten with the latest reason.
        struct FailureRecord
        {
            std::error_code                       error;          ///< latest failure reason (empty until one is captured)
            std::chrono::steady_clock::time_point first_failure{}; ///< when this CID first failed
            std::chrono::steady_clock::time_point last_failure{};  ///< when this CID last failed
            uint32_t                              attempts = 0;   ///< total recorded failures for this CID
        };

        /// @brief Aggregate sync-health snapshot (OBS-01/OBS-02, SC#5): the
        ///        job-state counts, the five dagsyncer skip-reason counters,
        ///        the per-peer stats table, the retained failure records, the
        ///        monotonic give-up counter, and the rollup emission count.
        /// @note Plain value type - a by-value copy of datastore + dagsyncer
        ///       state, no references into live state. The skip-counter and
        ///       per-peer-stats members are typed as exactly the by-value
        ///       return types of GraphsyncDAGSyncer::GetSkipCounters and
        ///       GraphsyncDAGSyncer::GetPeerStatsSnapshot (one owning module,
        ///       no mirrored duplicate structs).
        struct SyncHealth
        {
            size_t                                 pending = 0;       ///< pending_jobs_ in JobStatus::PENDING
            size_t                                 completed = 0;     ///< pending_jobs_ in JobStatus::COMPLETED
            size_t                                 failed = 0;        ///< pending_jobs_ in JobStatus::FAILED
            size_t                                 retrying = 0;      ///< failedRootRetries_ entries still retrying
            size_t                                 given_up = 0;      ///< pending_jobs_ in JobStatus::GIVEN_UP
            GraphsyncDAGSyncer::SkipReasonCounters skip_counters{};  ///< the five dagsyncer skip-reason counters
            GraphsyncDAGSyncer::PeerStatsSnapshot   peer_stats{};     ///< per-peer verification counters
            std::map<CID, FailureRecord>           failure_records{}; ///< retained job-level failure reasons
            uint64_t                               given_up_total = 0; ///< monotonic give-up counter
            uint64_t                               rollup_count = 0;   ///< WARN rollup emissions so far
        };

        enum class Error
        {
            INVALID_PARAM = 0,
            FETCH_ROOT_NODE,
            NODE_DESERIALIZATION,
            FETCHING_GRAPH,
            NODE_CREATION,
            GET_NODE,
            INVALID_JOB,
        };

        /**
         * @brief       Factory method to create a shared_ptr to a CrdtDatastore
         * @param[in]   aDatastore The underlying database where CRDT is stored
         * @param[in]   aKey The namespace key on the database where CRDT's variables will be stored
         * @param[in]   aDagSyncer The MerkleDAG syncer to request content of CIDs
         * @param[in]   aBroadcaster The broadcaster to publish CIDs
         * @param[in]   aOptions Options to construct the object
         * @return      A new instance of @ref CrdtDatastore
         */
        static std::shared_ptr<CrdtDatastore> New( std::shared_ptr<RocksDB>     aDatastore,
                                                   const HierarchicalKey       &aKey,
                                                   std::shared_ptr<DAGSyncer>   aDagSyncer,
                                                   std::shared_ptr<Broadcaster> aBroadcaster,
                                                   std::shared_ptr<CrdtOptions> aOptions );

        /**
         * @brief       Starts the datastore threads
         */
        void Start();
        void StartCIDProcessing();
        void StartRebroadcastHeads();
        /**
         * @brief      Destructor of the CRDT datastore
         */
        virtual ~CrdtDatastore();

        /** Static function to merge delta elements and tombstones, use highest priority for the result delta
        * @param aDelta1 Delta to merge
        * @param aDelta2 Delta to merge
        * @return pointer to merged delta
        */
        static std::shared_ptr<Delta> DeltaMerge( const std::shared_ptr<Delta> &aDelta1,
                                                  const std::shared_ptr<Delta> &aDelta2 );

        /** Get the value of an element not tombstoned from the CRDT set by key
        * @param aKey Hierarchical key to get
        * @return value as a Buffer
        */
        outcome::result<Buffer> GetKey( const HierarchicalKey &aKey ) const;

        /** Query CRDT set key-value pairs by prefix, if prefix empty return all elements are not tombstoned
        * @param aPrefix prefix to search, if empty string, return all
        * @return list of key-value pairs matches prefix
        */
        outcome::result<QueryResult> QueryKeyValues( std::string_view aPrefix ) const;

        /**
         * @brief       Queries with a middle part that can be a wildcard, negated string or normal string
         * @param[in]   prefix_base: The base prefix to query
         * @param[in]   middle_part: Either a string (normal query), '*' or !string
         * @param[in]   remainder_prefix: The remainder part of the query prefix
         * @return      A list of key value pairs
         */
        outcome::result<QueryResult> QueryKeyValues( const std::string &prefix_base,
                                                     const std::string &middle_part,
                                                     const std::string &remainder_prefix ) const;

        /** Get key prefix used in set, e.g. /namespace/s/k/
        * @return key prefix
        */
        std::string GetKeysPrefix() const;

        /** Get value suffix used in set, e.g. /v
        * @return value suffix
        */
        static std::string GetValueSuffix();

        /**
         * @brief Stores the given value in the CRDT store
         * @param aKey Hierarchical key to put
         * @param aValue Value to be stored
         * @param topics Topics to publish to
         * @return outcome::success if stored and broadcasted successfully, or outcome::failure otherwise.
         */
        outcome::result<CID> PutKey( const HierarchicalKey                 &aKey,
                                     const Buffer                          &aValue,
                                     const std::unordered_set<std::string> &topics );

        /**
         * @brief Stores the given value directly into the local CRDT set's own storage, bypassing
         *        DAG-node creation, broadcast, and the AddDAGNode/WaitForJob job-queue wait entirely.
         *        Intended only for per-node-derived side effects that every node independently and
         *        deterministically recomputes from data that was already broadcast and validated
         *        elsewhere (mirrors the architectural rationale already documented in
         *        05-02-PLAN.md's threat model for ParseRevokeTransaction's reg/ mutation). The
         *        caller must ensure the mutation is safe to apply without CRDT-level fork
         *        resolution across peers — i.e. each node is expected to reach the same value
         *        independently, since this write is never broadcast to other peers.
         * @param aKey Hierarchical key to put
         * @param aValue Value to be stored
         * @param aID Provenance/tie-break identifier for the underlying delta application (not a
         *        resolvable CID), e.g. the triggering transaction's own hash
         * @return outcome::success if stored locally, or outcome::failure otherwise.
         */
        outcome::result<void> PutKeyLocal( const HierarchicalKey &aKey, const Buffer &aValue, const std::string &aID );

        /** Stores bytes through the replicated content-hash-convergent immutable path. */
        outcome::result<CID> PutConvergentImmutableKey( const HierarchicalKey                 &aKey,
                                                        const Buffer                          &aValue,
                                                        const std::unordered_set<std::string> &topics );

        /** HasKey returns whether the `key` is mapped to a `value` in set
        * @param aKey HierarchicalKey to look for in set
        * @return true if key found or false if not found or outcome::failure on error
        */
        outcome::result<bool> HasKey( const HierarchicalKey &aKey ) const;

        /** Delete removes the value for given `key`.
        * @param aKey HierarchicalKey to delete from set
        * @param topics Topics to publish to
        * @return outcome::failure on error or success otherwise
        */
        outcome::result<CID> DeleteKey( const HierarchicalKey &aKey, const std::unordered_set<std::string> &topics );

        /**
         * @brief Publishes a Delta.
         * Creates a DAG node from the given Delta, merges it into the CRDT, and broadcasts the node.
         * @param aDelta Delta to publish
         * @param topics Topics to publish to
         * @return returns outcome::success on success or outcome::failure otherwise
         */
        outcome::result<CID> Publish( const std::shared_ptr<Delta>          &aDelta,
                                      const std::unordered_set<std::string> &topics );

        /** PrintDAG pretty prints the current Merkle-DAG using the given printFunc
        * @return returns outcome::success on success or outcome::failure otherwise
        */
        outcome::result<void> PrintDAG();

        /** DecodeBroadcast decodes CRDT broadcast data
        * @param buff Buffer data to decode
        * @return vector of CIDs or outcome::failure on error
        */
        static outcome::result<std::vector<CID>> DecodeBroadcast( const Buffer &buff );

        /** Returns a new delta-set adding the given key/value.
        * @param key - delta key to add to datastore
        * @param value - delta value to add to datastore
        * @return pointer to new delta or outcome::failure on error
        */
        static outcome::result<std::shared_ptr<Delta>> CreateDeltaToAdd( const std::string &key,
                                                                         const std::string &value );

        /** Returns a new delta-set removing the given keys with prefix /namespace/s/key
        * @param key - delta key to remove from datastore
        * @return pointer to delta or outcome::failure on error
        */
        outcome::result<std::shared_ptr<Delta>> CreateDeltaToRemove( const std::string &key ) const;

        void PrintDataStore();

        /** Close shuts down the CRDT datastore and worker threads. It should not be used afterwards.
        */
        void Close();

        /**
         * @brief Immediately cancels CRDT work and closes all worker threads.
         * Safe to call multiple times.
         */
        void CancelAndCloseNow();

        bool RegisterElementFilter( const std::string &pattern, CRDTElementFilterCallback filter );
        bool RegisterNewElementCallback( const std::string &pattern, CRDTNewElementCallback callback );
        bool RegisterDeletedElementCallback( const std::string &pattern, CRDTDeletedElementCallback callback );
        void UnregisterElementFilter( const std::string &pattern );
        void UnregisterNewElementCallback( const std::string &pattern );
        void UnregisterDeletedElementCallback( const std::string &pattern );
        std::shared_ptr<CRDTWorkJournal> GetWorkJournal() const;

        /**
         * @brief Configure which topic this datastore should filter on.
         *
         * When processing or rebroadcasting Merkle-DAG links, only those whose
         * name exactly matches the topic set via this call will be considered.
         *
         * @param[in] topic
         *   The topic name to use when filtering links. Only links whose
         *   `IPLDLinkImpl::getName()` equals this string will be processed.
         */
        void AddTopicName( std::string topic );

        outcome::result<CrdtHeads::CRDTListResult> GetHeadList();

        /** Read the per-key CRDT priority from the owning CrdtSet (read-only).
        * Contract mirrors CrdtSet::GetPriority (crdt_set.hpp): returns the
        * stored priority minus 1. A key with NO priority record reads as
        * success with value 0 -- the NOT_FOUND case is tolerated
        * (impl/crdt_set.cpp GetPriority) -- so 0 never implies existence;
        * callers must establish key existence separately. Fails only on
        * datastore errors other than NOT_FOUND or a malformed record.
        * @param aKey key string
        * @return priority of the key or outcome::failure on error
        */
        outcome::result<uint64_t>                  GetPriority( const std::string &aKey ) const;
        outcome::result<void>                      RemoveHead( const CID &aCid, const std::string &topic );
        outcome::result<uint64_t>                  GetHeadHeight( const CID &aCid, const std::string &topic );
        outcome::result<void>      AddHead( const CID &aCid, const std::string &topic, uint64_t priority );
        outcome::result<JobStatus> GetJobStatus( const CID &cid );

        /**
         * @brief       Aggregate sync-health snapshot (OBS-01/OBS-02, SC#5).
         * @return      A by-value SyncHealth: job-state counts (pending /
         *              completed / failed / retrying / given_up), the five
         *              skip-reason counters, the per-peer stats table, the
         *              retained failure records, the monotonic give-up
         *              counter, and the rollup emission count.
         * @note        Pure snapshot read - never mutates blacklist, backoff,
         *              or stats state. Blacklist state is read only through
         *              the dagsyncer's pure snapshot accessor
         *              (GetBlacklistSnapshot), never the expiry-checking
         *              IsOnBlackList helper (whose observer effect would let
         *              health polling itself change dial behavior, P13).
         *              A datastore built over a non-Graphsync DAGSyncer
         *              reports the dagsyncer-sourced fields at their
         *              zeroed/empty defaults - a valid pure read, never an
         *              error.
         */
        SyncHealth GetSyncHealth();

        /**
         * @brief       Broadcast heads for the specified topics
         * @param[in]   topics Vector of topic names to broadcast heads for
         * @return      outcome::success on success, or outcome::failure on error
         */
        outcome::result<void> BroadcastHeadsForTopics( const std::set<std::string> &topics );

        /**
         * @brief Query whether outgoing head broadcasts are enabled.
         * @return true when broadcasts are enabled.
         */
        bool IsBroadcastEnabled() const;

        std::unordered_set<std::string> GetTopicNames() const;

        /**
         * @brief Revisit retained topic heads and their ancestry despite completion seals.
         * @param topics Nonempty subset of enrolled topics to follow.
         * @param guard Required domain guard; false preserves intentionally pruned elements.
         * Returning resource_unavailable_try_again defers that element until a later guarded walk.
         * @param max_blocks Maximum distinct CIDs retained in this request's frontier/visited set.
         * @param require_registered_filters Defer elements without a matching registered validator.
         * @return Success when queued, or an error for invalid input, shutdown, or an active walk.
         * @note Does not remove seals, rewrite heads, or re-filter already present elements.
         */
        outcome::result<void> RequestForcedWalk( const std::set<std::string> &topics,
                                                 RecoveryElementGuard         guard,
                                                 size_t                       max_blocks,
                                                 bool                         require_registered_filters = false );

        /** @return A synchronized snapshot of the most recent forced walk. */
        ForcedWalkStatus GetForcedWalkStatus() const;

        outcome::result<std::vector<std::pair<std::string, base::Buffer>>> GetLocalDeltaKeyValues(
            const std::string &cid_string );

        /** Enumerate the keys a delta block carries -- elements AND
        * tombstones -- keys-only, values discarded. Parses the block itself
        * at call time (the block is the source of truth; no persistent
        * reverse index) and NEVER fetches from the network:
        * GetNodeWithoutRequest is strictly local, so an unknown CID fails.
        * Both repeated-Element lists are covered because a block-gate
        * consumer must reject a block carrying a tombstone for a live key.
        * Sibling of the elements-only GetLocalDeltaKeyValues, which is left
        * untouched so existing callers' result sets cannot change.
        * @param cid_string CID string of the delta block
        * @return carried keys (element keys then tombstone keys) or outcome::failure
        */
        outcome::result<std::vector<std::string>> GetLocalDeltaKeys( const std::string &cid_string );

        /** Pure query: true while the CID is queued as a root job or being processed
        * by a DAG worker -- used by erase guards.
        * @param cid CID to check
        * @return true if pending or active, false otherwise
        */
        bool IsRootCIDPendingOrActive( const CID &cid );

        /** Forwards the CRDT-entry staging half of the atomic two-level erase to the
        * owning CrdtSet (D-01). See CrdtSet::StageEraseElement for the no-hook,
        * caller-owns-the-commit contract.
        * @param aDataStore caller-owned batch to stage the removes into
        * @param aKey key whose CRDT entries are staged for erasure
        * @return outcome::success on success or outcome::failure otherwise
        */
        outcome::result<void> StageEraseElement( const std::unique_ptr<storage::BufferBatch> &aDataStore,
                                                 const std::string                           &aKey );

        /** Vends the compose critical section from the owning CrdtSet (D-01):
        * an owning std::unique_lock on the CrdtSet's private recursive mutex.
        * See CrdtSet::MakeComposeLock for the acquire-before-the-first-guard,
        * commit-inside-the-hold discipline; StageEraseElement is reentrant
        * under the hold.
        * @return an owning unique_lock, or a NON-owning guard when the
        *         underlying CrdtSet is absent -- callers must fail closed on
        *         !owns_lock()
        */
        std::unique_lock<std::recursive_mutex> MakeComposeLock();

        /**
         * @brief       Test-only observable: how many root-CID fetch attempts
         *              EnqueueRootCID actually queued (SC-3's zero-fetch proof).
         * @return      The number of EnqueueRootCID calls that pushed a CID onto
         *              the pending root queue (the return-true branch).
         * @note        No production reader; production behavior never consults
         *              this counter.
         */
        static uint64_t GetRootFetchAttemptsForTest();

        /**
         * @brief       Test-only: resets the fetch-attempt counter to zero.
         * @note        No production caller; tests bracket delivery windows
         *              with reset + delta reads.
         */
        static void ResetRootFetchAttemptsForTest();

        /**
         * @brief       Test-only: places @p cid on the failed-root retry
         *              ladder exactly as one failed external root fetch
         *              would (ScheduleFailedRootRetryLocked under the
         *              worker lock).
         * @note        No production caller may invoke this; tests use it to
         *              reach the mid-flight ladder state deterministically.
         * @param[in]   datastore datastore whose retry ladder is seeded
         * @param[in]   cid root CID to schedule for retry
         */
        static void ScheduleFailedRootRetryForTest( CrdtDatastore &datastore, const CID &cid );

        /**
         * @brief       Test-only: places @p cid on the stalled-delta retry
         *              ladder exactly as one dependency-stalled delta would.
         * @note        No production caller may invoke this.
         * @param[in]   datastore datastore whose retry ladder is seeded
         * @param[in]   cid delta-block CID to schedule for retry
         */
        static void ScheduleStalledDeltaRetryForTest( CrdtDatastore &datastore, const CID &cid );

        /**
         * @brief       Test-only: current failed-root retry-ladder size.
         * @note        No production caller may invoke this.
         * @return      Number of CIDs currently scheduled for failed-root retry.
         */
        size_t GetFailedRootRetryCountForTest() const;

        /**
         * @brief       Test-only: current stalled-delta retry-ladder size.
         * @note        No production caller may invoke this.
         * @return      Number of CIDs currently scheduled for stalled-delta retry.
         */
        size_t GetStalledDeltaRetryCountForTest() const;

    protected:
        /// Test-only fetch-attempt counter (SC-3): increments once per
        /// EnqueueRootCID call that actually pushes onto pendingRootQueue_
        /// (the return-true branch). Zero production readers; defined at file
        /// scope in crdt_datastore.cpp. Static-member seam shape mirrors
        /// GlobalDB::erase_interrupt_hook_for_test_.
        static std::atomic<uint64_t> root_fetch_attempts_for_test_;

        friend class PubSubBroadcasterExt;
        friend class ::sgns::Blockchain;
        friend class ::sgns::ValidatorRegistry;
        /// Logic-level dagsync unit suite (test/src/graphsync) reads the
        /// private FAILED_ROOT_RETRY_BASE_DELAY for the cross-layer timing
        /// invariant (CID-suppression strictly below the retry base);
        /// everything else drives through the public seam.
        friend class GraphsyncDAGSyncerTest;
        friend class CrdtRootQueueTest;

        struct RootCIDJob
        {
            std::shared_ptr<IPLDNode> node_;            ///< Current node to process
            std::shared_ptr<IPLDNode> root_node_;       ///< Root node of the Job
            bool                      created_by_self_; ///< True if the root node was created by self
        };

        /** DAG worker structure to keep track of worker threads
        */
        struct DagWorker
        {
            std::future<void> dagWorkerFuture_;                /*> Future for DAG worker thread */
            std::atomic<bool> dagWorkerThreadRunning_ = false; /*> Flag used for keep track of thread cycle */
            std::thread::id   threadId_;                       /*> Worker thread ID */
        };

        /**
         * @brief      Handles when a CID broadcast gets received
         *             If the CID is not known triggers @ref HandleRootCIDBlock
         */
        void HandleCIDBroadcast();
        /**
         * @brief       Handles a root CID block by creating a job to fetch and process its content
         * @param[in]   aCid The root CID to be handled
         * @return      Success if the Root Job was created, or failure otherwise
         */
        outcome::result<void> HandleRootCIDBlock( const CID &aCid );
        /**
         * @brief       Creates a RootCIDJob for the given root CID
         * @param[in]   aRootCID The root CID to create the job for
         * @return      Success if Root Job created, or failure otherwise
         */
        outcome::result<RootCIDJob> CreateRootJob( const CID &aRootCID );
        /**
         * @brief       Gets the links to fetch for a given node in a job
         * @param[in]   job The root job of the current links to fetch
         * @return      List of CIDs to fetch, or failure otherwise
         */
        outcome::result<std::set<CID>> GetLinksToFetch( const RootCIDJob &job );
        /**
         * @brief       Fetches the nodes for the given links and root job
         * @param[in]   aRootJob The root job of the current links to fetch
         * @param[in]   aLinks The links to fetch
         * @return      Success if the nodes were fetched, or failure otherwise
         */
        outcome::result<void> FetchNodes( const RootCIDJob &aRootJob, const std::set<CID> &aLinks );
        /** @brief A node's delta after filtering, with whether an element stalled on a missing dependency. */
        struct FilteredDelta
        {
            Delta delta;
            bool  dependency_stalled = false;
        };
        /**
         * @brief       Gets the Delta from a given IPLD node, filtering it if it wasn't created by self
         * @param[in]   aNode The IPLD node to get the Delta from
         * @param[in]   created_by_self True if the node was created by self, false otherwise
         * @return      The filtered Delta contained in the node, or failure otherwise
         */
        outcome::result<FilteredDelta> GetDeltaFromNode( const IPLDNode &aNode, bool created_by_self );
        /**
         * @brief       Merges the data from a given Delta into the CRDT set
         * @param[in]   node_cid The CID of the node from which the Delta was obtained
         * @param[in]   aDelta The Delta to be merged
         * @return      Success if the Delta was merged, or failure otherwise
         */
        outcome::result<void> MergeDataFromDelta( const CID &node_cid, const Delta &aDelta );
        /**
         * @brief       Processes A Root CID job
         * @param[in]   job_to_process The job received by either @ref HandleCIDBroadcast or by @ref AddDAGNode
         * @return      Success if the job was processed, or failure otherwise
         */
        outcome::result<void> ProcessJobIteration( const RootCIDJob &job_to_process );

        /** Sync ensures that all the data under the given prefix is flushed to disk in
        * the underlying datastore
        * @return returns outcome::success on success or outcome::failure otherwise
        */
        outcome::result<void> Sync( const HierarchicalKey &aKey );

        /** Helper funtion to print Merkle-DAG records
        * @param aCID CID of DAG record
        * @param aDepth depth used for indenting printed records
        * @param aSet set of CIDs to print
        * @return returns outcome::success on success or outcome::failure otherwise
        */
        outcome::result<void> PrintDAGRec( const CID &aCID, uint64_t aDepth, std::vector<CID> &aSet );

        /** Regularly send out a list of heads that we have not recently seen
        */
        void RebroadcastHeads();

        /**
         * @brief Broadcasts a set of CIDs.
         * Encodes and broadcasts the provided list of CIDs
         * @param[in] cids The list of CIDs to broadcast.
         * @param[in] topic The topic to broadcast to.
         * @param[in] peerInfo Optional peer info to avoid repeated GetPeerInfo calls.
         * @param[in] force_broadcast Bypass the change gate (joiner pulls only:
         *            BroadcastHeadsForTopics <- RequestHeadBroadcast). Rate-limited
         *            per topic inside - at most one forced publish per window.
         * @return outcome::success on success, or outcome::failure if an error occurs.
         */
        outcome::result<void> Broadcast( const std::unordered_set<CID>          &cids,
                                         const std::string                      &topic,
                                         boost::optional<libp2p::peer::PeerInfo> peerInfo = boost::none,
                                         bool                                    force_broadcast = false );

        /// Test seam for the forced-broadcast rate limiter: a zero interval
        /// disables the suppression window (every forced call publishes).
        void SetForcedBroadcastMinIntervalForTest( std::chrono::steady_clock::duration interval );

        /** EncodeBroadcast encodes list of CIDs to CRDT broadcast data
        * @param heads list of CIDs
        * @return data encoded into Buffer data or outcome::failure on error
        */
        outcome::result<Buffer> EncodeBroadcast( const std::unordered_set<CID> &heads );

        /** EncodeBroadcastStatic encodes list of CIDs to CRDT broadcast data
        * @param heads list of CIDs
        * @return data encoded into Buffer data or outcome::failure on error
        */
        static outcome::result<Buffer> EncodeBroadcastStatic( const std::set<CID> &heads );

        /** CreateIPLDNode add block node to DAGSyncer
        * @param aHeads list of CIDs to add to node as IPLD links
        * @param aDelta Delta to serialize into IPLD node
        * @param topics Topics to add as links
        * @return IPLD node or outcome::failure on error
        */
        outcome::result<std::shared_ptr<IPLDNode>> CreateIPLDNode(
            const std::vector<std::pair<CID, std::string>> &aHeads,
            const std::shared_ptr<Delta>                   &aDelta,
            const std::unordered_set<std::string>          &topics ) const;

        outcome::result<std::shared_ptr<IPLDNode>> CreateDAGNode( const std::shared_ptr<Delta>          &aDelta,
                                                                  const std::unordered_set<std::string> &topics );
        /** AddDAGNode adds node to DAGSyncer and processes new blocks.
         *  @param node   Node to add and process
         *  @return         CID or outcome::failure on error
         */
        outcome::result<CID> AddDAGNode( const std::shared_ptr<CrdtDatastore::IPLDNode> &node );

        /** SyncDatastore sync heads and set datastore
        * @param aKeyList all heads and the set entries related to the given prefix
        * @return returns outcome::success on success or outcome::failure otherwise
        */
        outcome::result<void> SyncDatastore( const std::vector<HierarchicalKey> &aKeyList );

        void PutElementsCallback( const std::string &key, const Buffer &value, const std::string &cid );
        void DeleteElementsCallback( const std::string &key, const std::string &cid );

        void UpdateCRDTHeads( const CID &rootCID, uint64_t rootPriority, bool add_topics_to_broadcast );
        bool EnqueueRootCID( const CID &cid );

        outcome::result<CID> WaitForJob( const CID &cid );

    private:
        CrdtDatastore() = delete;

        CrdtDatastore( std::shared_ptr<RocksDB>     aDatastore,
                       const HierarchicalKey       &aKey,
                       std::shared_ptr<DAGSyncer>   aDagSyncer,
                       std::shared_ptr<Broadcaster> aBroadcaster,
                       std::shared_ptr<CrdtOptions> aOptions );

        bool ShouldContinueWorkerThread( DagWorker &dagWorker );
        bool ProcessJobs( std::queue<RootCIDJob> &jobs );
        bool SeedNextExternalRoot();
        bool                  HasPendingForcedWalk() const;
        void                  ProcessForcedWalkStep();
        outcome::result<void> ProcessForcedWalkCID( const CID                   &cid,
                                                    const std::set<std::string> &topics,
                                                    const RecoveryElementGuard  &guard,
                                                    bool                         require_registered_filters,
                                                    ForcedWalkStatus            &progress );
        void                  QueueForcedWalkLinks( const IPLDNode &node, const std::set<std::string> &topics );
        outcome::result<void> RecoverMissingElements( const CID                  &cid,
                                                      const Delta                &delta,
                                                      bool                        sealed,
                                                      const RecoveryElementGuard &guard,
                                                      bool                        require_registered_filters,
                                                      ForcedWalkStatus           &progress );
        void                  FinishForcedWalkLocked();
        void                  CancelForcedWalkLocked();
        void StopWorkerLoops();
        bool IsCurrentThreadInternalWorker() const;
        void WaitForWorkersToExit();

        /// Drains CRDT workers, then stops the DAG syncer's graphsync server.
        /// Workers parked in DAGSyncer::getNode() unwind on the stop flag first;
        /// graphsync_->stop() must run only after they exit or it races their
        /// polling of graphsync request state.
        void StopSyncerAfterWorkerDrain();
        bool IsRootCIDPendingOrActiveLocked( const CID &cid ) const;
        void HandleJobProcessingFailure( const RootCIDJob &job );
        void HandleJobProcessingSuccess( const RootCIDJob &job );
        void CleanupFailedJob( const RootCIDJob &job );
        void MarkJobFailedLocked( const CID &cid, bool schedule_retry, std::error_code reason = {} );
        void ScheduleFailedRootRetryLocked( const CID &cid );
        void ClearFailedRootRetryLocked( const CID &cid );
        void RetryDueFailedRoots();
        void ScheduleStalledDeltaRetryLocked( const CID &cid );
        /// Re-filters and re-merges deltas that had an element stripped for a missing dependency.
        void RetryStalledDeltas();

        std::shared_ptr<RocksDB>     dataStore_ = nullptr;
        std::shared_ptr<CrdtOptions> options_   = nullptr;

        HierarchicalKey namespaceKey_;

        std::shared_ptr<CrdtSet>   set_   = nullptr;
        std::shared_ptr<CrdtHeads> heads_ = nullptr;

        std::shared_ptr<Broadcaster> broadcaster_ = nullptr;
        std::shared_ptr<DAGSyncer>   dagSyncer_   = nullptr;
        Logger                       logger_      = base::createLogger( "CrdtDatastore" );

        static constexpr std::chrono::milliseconds threadSleepTimeInMilliseconds_ = std::chrono::milliseconds( 500 );
        static constexpr std::string_view          headsNamespace_                = "h";
        static constexpr std::string_view          setsNamespace_                 = "s";
        int                                        numberOfDagWorkers             = 1;

        std::future<void> handleNextFuture_;
        std::atomic<bool> handleNextThreadRunning_ = false;

        std::future<void> rebroadcastFuture_;
        std::atomic<bool> rebroadcastThreadRunning_ = false;

        std::vector<std::unique_ptr<DagWorker>> dagWorkers_;
        mutable std::mutex                      workerThreadIdsMutex_;
        std::thread::id                         handleNextThreadId_;
        std::thread::id                         rebroadcastThreadId_;

        /// Change-gated head broadcasts (2026-12-17 memory eval): key is the topic,
        /// value the FNV-1a hash of the last SUCCESSFULLY broadcast head CID set.
        /// CrdtDatastore::Broadcast skips re-publishing an identical set: the
        /// rebroadcast timer (60 s default) and every CRDT write event both
        /// re-broadcast the FULL unchanged head set, and those semantically
        /// duplicate payloads accumulate in gossip caches/queues.
        mutable std::mutex                        lastBroadcastHeadMutex_;
        std::unordered_map<std::string, uint64_t> lastBroadcastHeadHash_;

        /// Joiner-pull rate limiter (the force_broadcast escape hatch above):
        /// per-topic timestamp of the last forced publish. At most one forced
        /// publish per window regardless of requester count; the default 60 s
        /// window is shorter than gossip's message_cache_lifetime (2 min), so a
        /// suppressed requester still receives the recent copy via mcache
        /// replay, and the aggregate stays at the pre-gate heartbeat baseline
        /// (M servers x 1 publish per window, only while clients pull).
        std::unordered_map<std::string, std::chrono::steady_clock::time_point> lastForcedBroadcastTime_;
        std::chrono::steady_clock::duration forcedBroadcastMinInterval_{ std::chrono::seconds( 60 ) };

        std::atomic<bool>       closeStarted_                  = false;
        std::atomic<bool>       dagWorkerJobListThreadRunning_ = false;
        std::mutex              dagWorkerMutex_;
        std::condition_variable dagWorkerCv_;

        std::queue<RootCIDJob>                               rootCIDJobList_;     // External jobs
        std::queue<RootCIDJob>                               selfCreatedJobList_; // Self-created jobs (high priority)
        std::map<CID, std::set<std::pair<CID, std::string>>> pendingHeadsByRootCID_;
        std::mutex                                           pendingHeadsMutex_;
        std::queue<CID>                                      pendingRootQueue_;
        std::set<CID>                                        pendingRootCIDs_;
        std::optional<CID>                                   activeRootCID_;

        // Recovery owns its own bounded frontier and never borrows root-job state.
        static constexpr size_t FORCED_WALK_PROGRESS_INTERVAL = 100;
        mutable std::mutex      forcedWalkMutex_;
        ForcedWalkStatus        forcedWalkStatus_;
        std::queue<CID>         forcedWalkFrontier_;
        std::set<CID>           forcedWalkScheduled_;
        std::set<std::string>   forcedWalkTopics_;
        RecoveryElementGuard    forcedWalkGuard_;
        size_t                  forcedWalkMaxBlocks_                = 0;
        bool                    forcedWalkStepActive_               = false;
        bool                    forcedWalkRequireRegisteredFilters_ = false;

        std::shared_ptr<CRDTWorkJournal> work_journal_;
        CRDTDataFilter                   crdt_filter_;
        bool                             started_               = false;
        bool                             broadcast_enabled_     = false;
        bool                             root_cid_sync_enabled_ = false;

        std::mutex                      rebroadcastMutex_;
        std::mutex                      dagWorkerCvMutex_;
        std::condition_variable         rebroadcastCv_;
        std::unordered_set<std::string> topicNames_;
        mutable std::mutex              topicNamesMutex_;
        std::unordered_set<std::string> pendingBroadcastTopics_;

        CRDTCallbackManager crdt_cb_manager_;

        std::map<CID, JobStatus> pending_jobs_;
        // Job-level failure accounting (OBS-02): the retained reason per root
        // CID, key-ordered (std::map) so the rollup's record summary iterates
        // deterministically. Guarded by dagWorkerMutex_ beside pending_jobs_.
        std::map<CID, FailureRecord> failure_records_;

        // Local retry of failed external root fetches. Waiting for the sender's next
        // rebroadcast (60s default) to retry made one transient dial failure stall CRDT
        // sync longer than most consumer timeouts.
        struct FailedRootRetry
        {
            std::chrono::steady_clock::time_point next_attempt;
            uint32_t                              attempts = 0;
        };

        // Exponential backoff (5s, 10s, 20s, 40s, capped at 60s): quick recovery from
        // startup races without sustained request pressure on a struggling network.
        static constexpr std::chrono::seconds FAILED_ROOT_RETRY_BASE_DELAY{ 5 };
        static constexpr std::chrono::seconds FAILED_ROOT_RETRY_MAX_DELAY{ 60 };
        static constexpr uint32_t             MAX_FAILED_ROOT_RETRIES = 8;
        std::map<CID, FailedRootRetry>        failedRootRetries_; // guarded by dagWorkerMutex_
        // Nodes whose delta had an element stripped unapplied because its dependency
        // had not synced yet, with the same backoff as failed roots. Guarded by
        // dagWorkerMutex_.
        std::map<CID, FailedRootRetry> stalledDeltas_;
        std::atomic<size_t>            stalledDeltaRetryCount_{ 0 };
        // Mirrors failedRootRetries_.size() so the worker loop can skip the mutex
        // when there is nothing to retry (the common steady state).
        std::atomic<size_t> failedRootRetryCount_{ 0 };

        // Sync-health rollup (OBS-01/SC#5, D-06): a session-visible cadence
        // without log spam - per-event lines stay debug-level, ONE WARN-level
        // aggregate line per interval riding the worker tick. 60 s also
        // doubles as the stats-only idle-retention eviction cadence
        // (SweepStaleStats), so NO dedicated timer exists anywhere (the
        // worker loop's 500 ms tick is the only driver).
        static constexpr std::chrono::seconds kSyncHealthRollupInterval{ 60 };
        // Rollup gate timestamp, guarded by dagWorkerMutex_ (written only by
        // the single DAG worker inside the gate). Initialized in the
        // constructor from the dagsyncer's injected clock (through the typed
        // cast) so the first rollup fires at construction + interval, never
        // on the first worker tick - no zero-data startup rollup line.
        std::chrono::steady_clock::time_point last_rollup_{};
        // Monotonic rollup / give-up counters (the failedRootRetryCount_
        // atomic-mirror pattern: relaxed - the single worker is the sole
        // writer, snapshot readers never block it).
        std::atomic<uint64_t> rollup_count_{ 0 };
        std::atomic<uint64_t> given_up_count_{ 0 };
        bool                has_full_node_topic_;
        std::atomic_bool    shutdown_started_{ false };

        void MarkJobPending( const CID &cid );
        void MarkJobFailed( const CID &cid, std::error_code reason );

        // Cache for CID string representations to avoid repeated base58 encoding
        mutable std::map<CID, std::string> cid_string_cache_;
        mutable std::mutex                 cid_string_cache_mutex_;
    };

}

/**
 * @brief       Macro for declaring error handling in the CrdtDatastore class.
 */
OUTCOME_HPP_DECLARE_ERROR_2( sgns::crdt, CrdtDatastore::Error );

#endif //SUPERGENIUS_CRDT_DATASTORE_HPP
