#include <fmt/std.h>
#include "crdt/crdt_datastore.hpp"
#include "crdt/graphsync_dagsyncer.hpp"
#include <storage/rocksdb/rocksdb.hpp>
#include <iostream>
#include "crdt/proto/bcast.pb.h"
#include "storage/database_error.hpp"
#include <google/protobuf/unknown_field_set.h>
#include <ipfs_lite/ipld/impl/ipld_node_impl.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>
#include <boost/format.hpp>

OUTCOME_CPP_DEFINE_CATEGORY_3( sgns::crdt, CrdtDatastore::Error, e )
{
    using CrdtDatastoreErr = sgns::crdt::CrdtDatastore::Error;
    switch ( e )
    {
        case CrdtDatastoreErr::INVALID_PARAM:
            return "Invalid parameter";
        case CrdtDatastoreErr::FETCH_ROOT_NODE:
            return "Can't fetch the root node";
        case CrdtDatastoreErr::NODE_DESERIALIZATION:
            return "Can't deserialize node buffer into node";
        case CrdtDatastoreErr::FETCHING_GRAPH:
            return "Can't fetch graph";
        case CrdtDatastoreErr::NODE_CREATION:
            return "Can't create a node";
        case CrdtDatastoreErr::GET_NODE:
            return "Can't fetch the node";
        case CrdtDatastoreErr::INVALID_JOB:
            return "The job is invalid";
    }
    return "Unknown error";
}

namespace sgns::crdt
{

    using CRDTBroadcast = pb::CRDTBroadcast;

    /// @brief  Order-independent hash of a topic + head CID set (change-gate key).
    ///         Sorting the CID strings makes the hash independent of the
    ///         unordered_set iteration order, so the same head set always gates.
    static uint64_t HashHeadSet( const std::string &topic, const std::unordered_set<CID> &cids )
    {
        std::vector<std::string> cid_strings;
        cid_strings.reserve( cids.size() );
        for ( const auto &cid : cids )
        {
            auto str = cid.toString();
            cid_strings.push_back( str.has_value() ? str.value() : std::string( "<invalid>" ) );
        }
        std::sort( cid_strings.begin(), cid_strings.end() );
        uint64_t hash = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
        auto    fold  = [&hash]( const std::string &s )
        {
            for ( const char c : s )
            {
                hash ^= static_cast<uint8_t>( c );
                hash *= 1099511628211ULL; // FNV-1a 64-bit prime
            }
            hash ^= 0x1f; // element separator
            hash *= 1099511628211ULL;
        };
        fold( topic );
        for ( const auto &s : cid_strings )
        {
            fold( s );
        }
        return hash;
    }

    std::shared_ptr<CrdtDatastore> CrdtDatastore::New( std::shared_ptr<RocksDB>     aDatastore,
                                                       const HierarchicalKey       &aKey,
                                                       std::shared_ptr<DAGSyncer>   aDagSyncer,
                                                       std::shared_ptr<Broadcaster> aBroadcaster,
                                                       std::shared_ptr<CrdtOptions> aOptions )
    {
        if ( ( aDatastore == nullptr ) || ( aDagSyncer == nullptr ) || ( aBroadcaster == nullptr ) )
        {
            return nullptr;
        }
        if ( ( aDatastore == nullptr ) || aOptions->Verify().has_failure() ||
             ( aOptions->Verify().value() != CrdtOptions::VerifyErrorCode::Success ) )
        {
            return nullptr;
        }
        auto crdtInstance = std::shared_ptr<CrdtDatastore>( new CrdtDatastore( std::move( aDatastore ),
                                                                               aKey,
                                                                               std::move( aDagSyncer ),
                                                                               std::move( aBroadcaster ),
                                                                               std::move( aOptions ) ) );

        crdtInstance->set_ = std::make_shared<CrdtSet>(
            crdtInstance->dataStore_,
            aKey.ChildString( std::string( setsNamespace_ ) ),
            [weakptr( std::weak_ptr<CrdtDatastore>(
                crdtInstance ) )]( const std::string &key, const base::Buffer &value, const std::string &cid )
            {
                if ( auto strong = weakptr.lock() )
                {
                    strong->PutElementsCallback( key, value, cid );
                }
            },
            [weakptr( std::weak_ptr<CrdtDatastore>( crdtInstance ) )]( const std::string &key, const std::string &cid )
            {
                if ( auto strong = weakptr.lock() )
                {
                    strong->DeleteElementsCallback( key, cid );
                }
            } );
        crdtInstance->dagWorkerJobListThreadRunning_ = true;
        crdtInstance->dagWorkers_.reserve( crdtInstance->numberOfDagWorkers );
        for ( int i = 0; i < crdtInstance->numberOfDagWorkers; ++i )
        {
            auto  dagWorker  = std::make_unique<DagWorker>();
            auto *worker_ptr = dagWorker.get();

            dagWorker->dagWorkerThreadRunning_ = true;
            dagWorker->dagWorkerFuture_        = std::async(
                std::launch::async,
                [weakptr( std::weak_ptr<CrdtDatastore>( crdtInstance ) ), worker_ptr]
                {
                    if ( auto self = weakptr.lock() )
                    {
                        std::lock_guard lock( self->workerThreadIdsMutex_ );
                        worker_ptr->threadId_ = std::this_thread::get_id();
                    }
                    auto dagThreadRunning = true;
                    while ( dagThreadRunning )
                    {
                        if ( auto self = weakptr.lock() )
                        {
                            if ( !self->ShouldContinueWorkerThread( *worker_ptr ) )
                            {
                                dagThreadRunning = false;
                                continue;
                            }

                            // Sync-health rollup gate (OBS-01/SC#5, D-06): rides
                            // the existing 500 ms worker tick - NO dedicated
                            // timer. The gate reads the dagsyncer's injected
                            // clock (the single time authority through
                            // GetSteadyClockNow), so the cadence is deterministic
                            // under a scripted clock. The per-tick
                            // dynamic_pointer_cast is a cheap RTTI check plus a
                            // refcount bump on an already-held pointer; a null
                            // cast (CustomDagSyncer-backed datastore) skips the
                            // gate entirely with zero observable effect.
                            if ( auto graphsync_syncer =
                                     std::dynamic_pointer_cast<GraphsyncDAGSyncer>( self->dagSyncer_ ) )
                            {
                                const auto now     = graphsync_syncer->GetSteadyClockNow();
                                bool rollup_due = false;
                                {
                                    std::lock_guard<std::mutex> rollup_lock( self->dagWorkerMutex_ );
                                    rollup_due = ( now - self->last_rollup_ ) >= kSyncHealthRollupInterval;
                                }
                                if ( rollup_due )
                                {
                                    // The rollup doubles as the stats-eviction cadence
                                    // (D-06): sweep first, then summarize what survived.
                                    graphsync_syncer->SweepStaleStats();
                                    const auto health = self->GetSyncHealth();
                                    self->logger_->warn(
                                        "CRDT sync health rollup #{}: jobs pending={} completed={} failed={} "
                                        "retrying={} given_up={} (given_up_total={}) | skip counters: no_route={} "
                                        "skipped_blacklist={} skipped_cid_suppression={} budget_exhausted={} "
                                        "in_flight_blocked={} | failure_records={} | peer stats entries={}",
                                        health.rollup_count + 1,
                                        health.pending,
                                        health.completed,
                                        health.failed,
                                        health.retrying,
                                        health.given_up,
                                        health.given_up_total,
                                        health.skip_counters.no_route,
                                        health.skip_counters.skipped_blacklist,
                                        health.skip_counters.skipped_cid_suppression,
                                        health.skip_counters.budget_exhausted,
                                        health.skip_counters.in_flight_blocked,
                                        health.failure_records.size(),
                                        health.peer_stats.size() );
                                    {
                                        std::lock_guard<std::mutex> rollup_lock( self->dagWorkerMutex_ );
                                        self->last_rollup_ = now;
                                    }
                                    self->rollup_count_.fetch_add( 1, std::memory_order_relaxed );
                                }
                            }

                            // One recovery block per iteration leaves regular jobs able to progress.
                            self->ProcessForcedWalkStep();

                            // Process jobs in priority order
                            if ( self->ProcessJobs( self->selfCreatedJobList_ ) )
                            {
                                continue;
                            }
                            if ( self->ProcessJobs( self->rootCIDJobList_ ) )
                            {
                                continue;
                            }
                            self->RetryDueFailedRoots();
                            self->RetryStalledDeltas();
                            if ( self->SeedNextExternalRoot() )
                            {
                                continue;
                            }
                        }
                        else
                        {
                            dagThreadRunning = false;
                        }
                    }
                    if ( auto self = weakptr.lock() )
                    {
                        self->logger_->debug( "DAG worker thread finished at {}", std::this_thread::get_id() );
                    }
                } );
            crdtInstance->dagWorkers_.emplace_back( std::move( dagWorker ) );
        }
        return crdtInstance;
    }

    bool CrdtDatastore::ShouldContinueWorkerThread( DagWorker &dagWorker )
    {
        std::unique_lock lk( dagWorkerMutex_ );
        dagWorkerCv_.wait_for( lk,
                               threadSleepTimeInMilliseconds_,
                               [&]
                               {
                                   return closeStarted_ || !dagWorkerJobListThreadRunning_ ||
                                          !dagWorker.dagWorkerThreadRunning_ || !selfCreatedJobList_.empty() ||
                                          !rootCIDJobList_.empty() || HasPendingForcedWalk() ||
                                          ( !activeRootCID_.has_value() && !pendingRootQueue_.empty() );
                               } );

        return !closeStarted_ && dagWorkerJobListThreadRunning_ && dagWorker.dagWorkerThreadRunning_;
    }

    bool CrdtDatastore::ProcessJobs( std::queue<RootCIDJob> &jobs )
    {
        std::unique_lock lk( dagWorkerMutex_ );
        if ( jobs.empty() )
        {
            return false;
        }

        RootCIDJob job_to_process = jobs.front();
        jobs.pop();
        lk.unlock();

        logger_->debug( "Processing job for CID {}", job_to_process.root_node_->getCID().toString().value() );

        auto process_res = ProcessJobIteration( job_to_process );
        if ( process_res.has_failure() )
        {
            HandleJobProcessingFailure( job_to_process );
        }
        else
        {
            HandleJobProcessingSuccess( job_to_process );
        }

        return true; // Processed a job
    }

    bool CrdtDatastore::SeedNextExternalRoot()
    {
        std::unique_lock lk( dagWorkerMutex_ );
        if ( activeRootCID_.has_value() || pendingRootQueue_.empty() )
        {
            return false;
        }

        CID next = pendingRootQueue_.front();
        pendingRootQueue_.pop();
        activeRootCID_ = next;
        lk.unlock();

        logger_->debug( "Seeding new external root CID {}", next.toString().value() );
        auto res = HandleRootCIDBlock( next );
        if ( res.has_failure() )
        {
            std::unique_lock lk2( dagWorkerMutex_ );
            activeRootCID_.reset();
            dagWorkerCv_.notify_all();
        }

        return true; // Seeded a root
    }

    outcome::result<void> CrdtDatastore::RequestForcedWalk( const std::set<std::string> &topics,
                                                            RecoveryElementGuard         guard,
                                                            size_t                       max_blocks,
                                                            bool                         require_registered_filters )
    {
        if ( !guard || topics.empty() || max_blocks == 0 )
        {
            return outcome::failure( std::errc::invalid_argument );
        }
        if ( shutdown_started_ || closeStarted_ )
        {
            return outcome::failure( std::errc::operation_canceled );
        }
        const auto enrolled_topics = GetTopicNames();
        for ( const auto &topic : topics )
        {
            if ( enrolled_topics.count( topic ) == 0 )
            {
                return outcome::failure( std::errc::invalid_argument );
            }
        }
        BOOST_OUTCOME_TRY( auto heads, heads_->GetList( { topics.begin(), topics.end() } ) );

        {
            std::lock_guard lock( forcedWalkMutex_ );
            if ( shutdown_started_ || closeStarted_ )
            {
                return outcome::failure( std::errc::operation_canceled );
            }
            if ( forcedWalkStatus_.state == ForcedWalkState::Queued ||
                 forcedWalkStatus_.state == ForcedWalkState::Running )
            {
                return outcome::failure( std::errc::operation_in_progress );
            }
            forcedWalkStatus_                   = {};
            forcedWalkStatus_.state             = ForcedWalkState::Queued;
            forcedWalkTopics_                   = topics;
            forcedWalkGuard_                    = std::move( guard );
            forcedWalkMaxBlocks_                = max_blocks;
            forcedWalkStepActive_               = false;
            forcedWalkRequireRegisteredFilters_ = require_registered_filters;
            forcedWalkScheduled_.clear();
            forcedWalkFrontier_ = {};
            for ( const auto &[topic, cids] : heads.first )
            {
                for ( const auto &cid : cids )
                {
                    if ( forcedWalkScheduled_.count( cid ) != 0 )
                    {
                        continue;
                    }
                    if ( forcedWalkScheduled_.size() == max_blocks )
                    {
                        forcedWalkStatus_.limit_reached = true;
                        continue;
                    }
                    forcedWalkScheduled_.insert( cid );
                    forcedWalkFrontier_.push( cid );
                }
            }
            if ( forcedWalkStatus_.limit_reached )
            {
                ++forcedWalkStatus_.errors;
                logger_->warn( "Forced walk cannot queue all retained heads: block limit {}", max_blocks );
            }
            logger_->info( "Forced walk queued: topics={}, retained_heads={}, max_blocks={}",
                           topics.size(),
                           forcedWalkFrontier_.size(),
                           max_blocks );
        }
        dagWorkerCv_.notify_all();
        return outcome::success();
    }

    CrdtDatastore::ForcedWalkStatus CrdtDatastore::GetForcedWalkStatus() const
    {
        std::lock_guard lock( forcedWalkMutex_ );
        return forcedWalkStatus_;
    }

    bool CrdtDatastore::HasPendingForcedWalk() const
    {
        std::lock_guard lock( forcedWalkMutex_ );
        return !forcedWalkStepActive_ && ( forcedWalkStatus_.state == ForcedWalkState::Queued ||
                                           forcedWalkStatus_.state == ForcedWalkState::Running );
    }

    void CrdtDatastore::FinishForcedWalkLocked()
    {
        forcedWalkStatus_.state = forcedWalkStatus_.errors != 0 || forcedWalkStatus_.deferred != 0
                                      ? ForcedWalkState::Incomplete
                                      : ForcedWalkState::Completed;
        logger_->info( "Forced walk {}: visited={}, fetched={}, restored={}, skipped_pruned={}, "
                       "skipped_existing={}, deferred={}, errors={}, limit_reached={}",
                       forcedWalkStatus_.state == ForcedWalkState::Completed ? "completed" : "incomplete",
                       forcedWalkStatus_.visited,
                       forcedWalkStatus_.fetched,
                       forcedWalkStatus_.restored,
                       forcedWalkStatus_.skipped_pruned,
                       forcedWalkStatus_.skipped_existing,
                       forcedWalkStatus_.deferred,
                       forcedWalkStatus_.errors,
                       forcedWalkStatus_.limit_reached );
        forcedWalkGuard_ = {};
        forcedWalkTopics_.clear();
        forcedWalkScheduled_.clear();
    }

    void CrdtDatastore::CancelForcedWalkLocked()
    {
        if ( forcedWalkStatus_.state != ForcedWalkState::Queued && forcedWalkStatus_.state != ForcedWalkState::Running )
        {
            return;
        }
        forcedWalkStatus_.state = ForcedWalkState::Cancelled;
        forcedWalkFrontier_     = {};
        forcedWalkScheduled_.clear();
        forcedWalkTopics_.clear();
        forcedWalkGuard_ = {};
        logger_->info( "Forced walk cancelled: visited={}, fetched={}, restored={}, deferred={}, errors={}",
                       forcedWalkStatus_.visited,
                       forcedWalkStatus_.fetched,
                       forcedWalkStatus_.restored,
                       forcedWalkStatus_.deferred,
                       forcedWalkStatus_.errors );
    }

    void CrdtDatastore::ProcessForcedWalkStep()
    {
        std::unique_lock state_lock( forcedWalkMutex_ );
        if ( shutdown_started_ || forcedWalkStepActive_ ||
             ( forcedWalkStatus_.state != ForcedWalkState::Queued &&
               forcedWalkStatus_.state != ForcedWalkState::Running ) )
        {
            return;
        }
        if ( forcedWalkFrontier_.empty() )
        {
            FinishForcedWalkLocked();
            return;
        }
        forcedWalkStepActive_   = true;
        forcedWalkStatus_.state = ForcedWalkState::Running;
        ++forcedWalkStatus_.visited;
        const auto cid = forcedWalkFrontier_.front();
        forcedWalkFrontier_.pop();
        const auto topics                     = forcedWalkTopics_;
        const auto guard                      = forcedWalkGuard_;
        const bool require_registered_filters = forcedWalkRequireRegisteredFilters_;
        state_lock.unlock();

        ForcedWalkStatus progress;
        auto             result = ProcessForcedWalkCID( cid, topics, guard, require_registered_filters, progress );
        if ( result.has_failure() && !shutdown_started_ )
        {
            ++progress.errors;
            logger_->warn( "Forced walk failed for CID {}: {}", cid.toString().value(), result.error().message() );
        }
        {
            std::lock_guard lock( forcedWalkMutex_ );
            forcedWalkStepActive_               = false;
            forcedWalkStatus_.fetched          += progress.fetched;
            forcedWalkStatus_.restored         += progress.restored;
            forcedWalkStatus_.skipped_pruned   += progress.skipped_pruned;
            forcedWalkStatus_.skipped_existing += progress.skipped_existing;
            forcedWalkStatus_.deferred         += progress.deferred;
            forcedWalkStatus_.errors           += progress.errors;
            if ( shutdown_started_ )
            {
                CancelForcedWalkLocked();
            }
            if ( forcedWalkStatus_.state != ForcedWalkState::Cancelled )
            {
                if ( forcedWalkFrontier_.empty() )
                {
                    FinishForcedWalkLocked();
                }
                else if ( forcedWalkStatus_.visited % FORCED_WALK_PROGRESS_INTERVAL == 0 )
                {
                    logger_->info( "Forced walk progress: visited={}, queued={}, fetched={}, restored={}",
                                   forcedWalkStatus_.visited,
                                   forcedWalkFrontier_.size(),
                                   forcedWalkStatus_.fetched,
                                   forcedWalkStatus_.restored );
                }
            }
        }
        dagWorkerCv_.notify_all();
    }

    void CrdtDatastore::QueueForcedWalkLinks( const IPLDNode &node, const std::set<std::string> &topics )
    {
        for ( const auto &link : node.getLinks() )
        {
            const auto &child = link.get().getCID();
            if ( topics.count( link.get().getName() ) == 0 )
            {
                continue;
            }
            std::lock_guard lock( forcedWalkMutex_ );
            if ( shutdown_started_ || forcedWalkStatus_.state == ForcedWalkState::Cancelled )
            {
                return;
            }
            if ( forcedWalkScheduled_.count( child ) != 0 )
            {
                dagSyncer_->InheritRoutes( node.getCID(), child );
                continue;
            }
            if ( forcedWalkScheduled_.size() == forcedWalkMaxBlocks_ )
            {
                if ( !forcedWalkStatus_.limit_reached )
                {
                    forcedWalkStatus_.limit_reached = true;
                    ++forcedWalkStatus_.errors;
                    logger_->warn( "Forced walk stopped expanding at CID {}: block limit {}",
                                   node.getCID().toString().value(),
                                   forcedWalkMaxBlocks_ );
                }
                continue;
            }
            // addNode erases the parent's routes; pass them on before persisting it.
            dagSyncer_->InheritRoutes( node.getCID(), child );
            forcedWalkScheduled_.insert( child );
            forcedWalkFrontier_.push( child );
        }
    }

    outcome::result<void> CrdtDatastore::ProcessForcedWalkCID( const CID                   &cid,
                                                               const std::set<std::string> &topics,
                                                               const RecoveryElementGuard  &guard,
                                                               bool                         require_registered_filters,
                                                               ForcedWalkStatus            &progress )
    {
        BOOST_OUTCOME_TRY( auto cid_string, cid.toString() );
        BOOST_OUTCOME_TRY( auto retained, dagSyncer_->HasStoredBlock( cid ) );
        BOOST_OUTCOME_TRY( auto sealed, dagSyncer_->isResolved( cid ) );
        if ( !retained && sealed )
        {
            ++progress.skipped_pruned;
            logger_->debug( "Forced walk CID {}: missing sealed block, preserving prune boundary", cid_string );
            return outcome::success();
        }
        if ( shutdown_started_ )
        {
            return outcome::failure( std::errc::operation_canceled );
        }
        logger_->debug( "Forced walk CID {}: {}", cid_string, retained ? "revisiting retained block" : "fetching" );
        if ( !retained )
        {
            dagSyncer_->InitCIDBlock( cid );
        }
        auto node_result = retained ? dagSyncer_->GetStoredNode( cid ) : dagSyncer_->getNode( cid );
        if ( node_result.has_failure() )
        {
            if ( !retained )
            {
                (void) dagSyncer_->DeleteCIDBlock( cid );
            }
            return node_result.as_failure();
        }
        const auto &node = node_result.value();
        if ( !node || node->getCID() != cid )
        {
            if ( !retained )
            {
                (void) dagSyncer_->DeleteCIDBlock( cid );
            }
            return CrdtDatastore::Error::NODE_DESERIALIZATION;
        }
        Delta      delta;
        const auto bytes = node->content();
        if ( !delta.ParseFromArray( bytes.data(), static_cast<int>( bytes.size() ) ) )
        {
            if ( !retained )
            {
                (void) dagSyncer_->DeleteCIDBlock( cid );
            }
            return CrdtDatastore::Error::NODE_DESERIALIZATION;
        }

        QueueForcedWalkLinks( *node, topics );
        if ( !retained )
        {
            ++progress.fetched;
            auto persisted = dagSyncer_->addNode( node );
            (void) dagSyncer_->DeleteCIDBlock( cid );
            BOOST_OUTCOME_TRY( persisted );
        }
        return RecoverMissingElements( cid, delta, sealed, guard, require_registered_filters, progress );
    }

    outcome::result<void> CrdtDatastore::RecoverMissingElements( const CID                  &cid,
                                                                 const Delta                &delta,
                                                                 bool                        sealed,
                                                                 const RecoveryElementGuard &guard,
                                                                 bool                        require_registered_filters,
                                                                 ForcedWalkStatus           &progress )
    {
        // Serialize presence/prune checks, validation side effects, and merge against pruning and puts.
        auto compose_lock = MakeComposeLock();
        if ( !compose_lock.owns_lock() )
        {
            return outcome::failure( std::errc::operation_not_permitted );
        }
        if ( shutdown_started_ )
        {
            return outcome::failure( std::errc::operation_canceled );
        }
        BOOST_OUTCOME_TRY( auto cid_string, cid.toString() );
        Delta missing;
        missing.set_priority( delta.priority() );
        for ( const auto &element : delta.elements() )
        {
            auto existing = GetKey( HierarchicalKey( element.key() ) );
            if ( existing.has_value() )
            {
                ++progress.skipped_existing;
                logger_->debug( "Forced walk CID {}: key {} already present", cid_string, element.key() );
                continue;
            }
            if ( existing.error() && existing.error() != storage::DatabaseError::NOT_FOUND )
            {
                return existing.as_failure();
            }
            BOOST_OUTCOME_TRY( auto tombstoned,
                               set_->InTombsKeyID( element.key(), element.id().empty() ? cid_string : element.id() ) );
            if ( tombstoned || !existing.error() )
            {
                ++progress.skipped_pruned;
                logger_->debug( "Forced walk CID {}: key {} has deletion evidence", cid_string, element.key() );
                continue;
            }
            auto allowed = guard( element );
            if ( allowed.has_failure() )
            {
                if ( allowed.error() == std::errc::resource_unavailable_try_again )
                {
                    ++progress.deferred;
                    logger_->info( "Forced walk CID {}: validation not ready for key {}, deferring",
                                   cid_string,
                                   element.key() );
                    continue;
                }
                return allowed.as_failure();
            }
            if ( !allowed.value() )
            {
                ++progress.skipped_pruned;
                logger_->debug( "Forced walk CID {}: recovery guard preserved key {}", cid_string, element.key() );
                continue;
            }
            missing.add_elements()->CopyFrom( element );
        }
        if ( !sealed )
        {
            for ( const auto &tombstone : delta.tombstones() )
            {
                BOOST_OUTCOME_TRY(
                    auto existing,
                    set_->InTombsKeyID( tombstone.key(), tombstone.id().empty() ? cid_string : tombstone.id() ) );
                if ( !existing )
                {
                    missing.add_tombstones()->CopyFrom( tombstone );
                }
            }
        }
        if ( missing.elements_size() == 0 && missing.tombstones_size() == 0 )
        {
            return outcome::success();
        }
        if ( crdt_filter_.FilterElementsOnDelta( missing, require_registered_filters ) )
        {
            ++progress.deferred;
            logger_->info( "Forced walk CID {}: missing dependency, another guarded walk is required", cid_string );
        }
        BOOST_OUTCOME_TRY( MergeDataFromDelta( cid, missing ) );
        progress.restored += static_cast<size_t>( missing.elements_size() );
        return outcome::success();
    }

    void CrdtDatastore::HandleJobProcessingFailure( const RootCIDJob &job )
    {
        // An external fetch failure (e.g. peer connection refused) must not
        // poison the shared per-CID status while a local AddDAGNode put for the
        // same CID is still queued: the self-created job can complete on the
        // local node alone, and WaitForJob for the put would otherwise fail
        // spuriously. Likewise keep the block — it belongs to the pending put.
        bool self_created_job_pending = false;
        {
            std::unique_lock lock_jobs( dagWorkerMutex_ );
            if ( !job.created_by_self_ )
            {
                for ( std::queue<RootCIDJob> scan = selfCreatedJobList_; !scan.empty(); scan.pop() )
                {
                    if ( scan.front().root_node_->getCID() == job.root_node_->getCID() )
                    {
                        self_created_job_pending = true;
                        break;
                    }
                }
            }
            if ( !self_created_job_pending )
            {
                MarkJobFailedLocked( job.root_node_->getCID(), !job.created_by_self_ );
            }
        }

        const std::string_view jobType = job.created_by_self_ ? "SELF-CREATED" : "EXTERNAL";
        logger_->error( "{} JOB PROCESSING ERROR: Failed to process CID {}",
                        jobType,
                        job.root_node_->getCID().toString().value() );

        CleanupFailedJob( job );

        // Delete blocks
        if ( !self_created_job_pending )
        {
            (void) dagSyncer_->DeleteCIDBlock( job.root_node_->getCID() );
            if ( job.node_ && job.node_->getCID() != job.root_node_->getCID() )
            {
                (void) dagSyncer_->DeleteCIDBlock( job.node_->getCID() );
            }
        }

        if ( !job.created_by_self_ )
        {
            std::lock_guard<std::mutex> g( pendingHeadsMutex_ );
            pendingHeadsByRootCID_.erase( job.root_node_->getCID() );
        }

        dagWorkerCv_.notify_all();
    }

    void CrdtDatastore::HandleJobProcessingSuccess( const RootCIDJob &job )
    {
        {
            // Mark self-created job as completed
            std::lock_guard lock_jobs( dagWorkerMutex_ );
            pending_jobs_[job.root_node_->getCID()] = JobStatus::COMPLETED;
            ClearFailedRootRetryLocked( job.root_node_->getCID() );
        }
        dagWorkerCv_.notify_all();
        if ( job.created_by_self_ )
        {
            logger_->debug( "Successfully completed self-created job for CID {}",
                            job.root_node_->getCID().toString().value() );
        }
        // External jobs are handled in ProcessJobIteration when they complete
    }

    void CrdtDatastore::CleanupFailedJob( const RootCIDJob &job )
    {
        std::unique_lock lock( dagWorkerMutex_ );

        if ( job.created_by_self_ )
        {
            // Clean up self-created job queue
            std::queue<RootCIDJob> tmp;
            while ( !selfCreatedJobList_.empty() )
            {
                auto j = selfCreatedJobList_.front();
                selfCreatedJobList_.pop();
                if ( j.root_node_->getCID() != job.root_node_->getCID() )
                {
                    tmp.push( j );
                }
            }
            std::swap( selfCreatedJobList_, tmp );
        }
        else
        {
            // Clean up external job queue
            std::queue<RootCIDJob> tmp;
            while ( !rootCIDJobList_.empty() )
            {
                auto j = rootCIDJobList_.front();
                rootCIDJobList_.pop();
                if ( j.root_node_->getCID() != job.root_node_->getCID() )
                {
                    tmp.push( j );
                }
            }
            std::swap( rootCIDJobList_, tmp );

            // Reset activeRootCID for external jobs
            activeRootCID_.reset();
        }
    }

    void CrdtDatastore::Start()
    {
        StartCIDProcessing();
        StartRebroadcastHeads();
        started_ = true;
    }

    void CrdtDatastore::StartCIDProcessing()
    {
        if ( handleNextThreadRunning_ )
        {
            return;
        }
        if ( root_cid_sync_enabled_ )
        {
            return;
        }

        handleNextThreadRunning_ = true;
        // Starting HandleNext worker thread
        handleNextFuture_ = std::async(
            [weakptr{ weak_from_this() }]
            {
                auto                         threadRunning = true;
                bool                         thread_id_set = false;
                std::shared_ptr<Broadcaster> broadcaster;
                while ( threadRunning )
                {
                    if ( auto self = weakptr.lock() )
                    {
                        if ( !thread_id_set )
                        {
                            std::lock_guard lock( self->workerThreadIdsMutex_ );
                            self->handleNextThreadId_ = std::this_thread::get_id();
                            thread_id_set             = true;
                        }

                        self->HandleCIDBroadcast();
                        if ( !self->handleNextThreadRunning_ )
                        {
                            self->logger_->debug( "HandleNext thread finished" );
                            threadRunning = false;
                        }
                        // Copy the handle out and drop `self` before waiting: holding a strong
                        // reference across the wait would keep the datastore alive and land its
                        // destructor on this very thread.
                        broadcaster = self->broadcaster_;
                    }
                    else
                    {
                        threadRunning = false;
                    }

                    if ( threadRunning && broadcaster )
                    {
                        // Sleeping blind here cost a full interval of intake latency on every
                        // CRDT hop, and every transaction is several hops.
                        broadcaster->WaitForNext( threadSleepTimeInMilliseconds_ );
                    }
                }
            } );

        root_cid_sync_enabled_ = true;
    }

    void CrdtDatastore::StartRebroadcastHeads()
    {
        if ( rebroadcastThreadRunning_ )
        {
            return;
        }
        if ( broadcast_enabled_ )
        {
            return;
        }

        rebroadcastThreadRunning_ = true;
        // Starting Rebroadcast worker thread
        rebroadcastFuture_ = std::async(
            [weakptr{ weak_from_this() }]
            {
                auto self = weakptr.lock();
                if ( !self )
                {
                    return;
                }

                {
                    std::lock_guard lock( self->workerThreadIdsMutex_ );
                    self->rebroadcastThreadId_ = std::this_thread::get_id();
                }

                const auto interval = std::chrono::milliseconds(
                    self->options_ ? self->options_->rebroadcastIntervalMilliseconds : 100 );
                std::unique_lock lock( self->rebroadcastMutex_ );

                while ( self->rebroadcastThreadRunning_ )
                {
                    lock.unlock();
                    self->RebroadcastHeads();
                    lock.lock();
                    self->rebroadcastCv_.wait_for( lock,
                                                   interval,
                                                   [&]
                                                   {
                                                       return !self->rebroadcastThreadRunning_ || self->closeStarted_ ||
                                                              !self->pendingBroadcastTopics_.empty();
                                                   } );
                }
            } );

        broadcast_enabled_ = true;
    }

    CrdtDatastore::CrdtDatastore( std::shared_ptr<RocksDB>     aDatastore,
                                  const HierarchicalKey       &aKey,
                                  std::shared_ptr<DAGSyncer>   aDagSyncer,
                                  std::shared_ptr<Broadcaster> aBroadcaster,
                                  std::shared_ptr<CrdtOptions> aOptions ) :
        dataStore_( std::move( aDatastore ) ),
        options_( std::move( aOptions ) ),
        namespaceKey_( aKey ),
        broadcaster_( std::move( aBroadcaster ) ),
        dagSyncer_( std::move( aDagSyncer ) ),
        work_journal_( CRDTWorkJournal::New( dataStore_ ) ),
        crdt_filter_( work_journal_, true ),
        crdt_cb_manager_( work_journal_ )
    {
        logger_            = options_->logger;
        numberOfDagWorkers = options_->numWorkers;

        // Sync-health rollup gate seed (OBS-01/D-06): the FIRST rollup fires
        // at construction + kSyncHealthRollupInterval, never on the first
        // worker tick (no zero-data startup rollup line). The clock is the
        // dagsyncer's single injected time authority, reached through the
        // same typed cast the worker loop's gate uses (dagSyncer_ is the
        // abstract DAGSyncer; the Graphsync-specific accessors are not
        // virtuals on the shared interface by design - a use-site downcast
        // is the smaller mechanism than leaking skip counters and the
        // injected clock into every DAGSyncer implementor). A null cast
        // (CustomDagSyncer fixtures) leaves the default epoch, which is
        // never consulted because the gate sits inside the same null guard.
        // The constructor runs before New launches the worker threads, so
        // the plain-member write happens-before worker start.
        if ( auto graphsync_syncer = std::dynamic_pointer_cast<GraphsyncDAGSyncer>( dagSyncer_ ) )
        {
            last_rollup_ = graphsync_syncer->GetSteadyClockNow();
        }

        heads_ = std::make_shared<CrdtHeads>( dataStore_, aKey.ChildString( std::string( headsNamespace_ ) ) );

        size_t   numberOfHeads = 0;
        uint64_t maxHeight     = 0;

        auto getListResult = heads_->GetList();
        if ( !getListResult.has_failure() )
        {
            auto [head_map, height] = getListResult.value();
            for ( const auto &[topic_name, cid_set] : head_map )
            {
                numberOfHeads += cid_set.size();
                maxHeight      = std::max( maxHeight, height );
            }
        }

        logger_->info( "crdt Datastore created. Number of heads: {} Current max-height: {}", numberOfHeads, maxHeight );
    }

    CrdtDatastore::~CrdtDatastore()
    {
        logger_->debug( "~CrdtDatastore CALLED at {} ", std::this_thread::get_id() );
        Close();
    }

    std::shared_ptr<CrdtDatastore::Delta> CrdtDatastore::DeltaMerge( const std::shared_ptr<Delta> &aDelta1,
                                                                     const std::shared_ptr<Delta> &aDelta2 )
    {
        auto result = std::make_shared<Delta>();
        if ( aDelta1 != nullptr )
        {
            for ( const auto &elem : aDelta1->elements() )
            {
                auto newElement = result->add_elements();
                newElement->CopyFrom( elem );
            }
            for ( const auto &tomb : aDelta1->tombstones() )
            {
                auto newTomb = result->add_tombstones();
                newTomb->CopyFrom( tomb );
            }
            result->set_priority( aDelta1->priority() );
        }
        if ( aDelta2 != nullptr )
        {
            for ( const auto &elem : aDelta2->elements() )
            {
                auto newElement = result->add_elements();
                newElement->CopyFrom( elem );
            }
            for ( const auto &tomb : aDelta2->tombstones() )
            {
                auto newTomb = result->add_tombstones();
                newTomb->CopyFrom( tomb );
            }
            auto d2Priority = aDelta2->priority();
            if ( d2Priority > result->priority() )
            {
                result->set_priority( d2Priority );
            }
        }
        return result;
    }

    void CrdtDatastore::Close()
    {
        CancelAndCloseNow();
    }

    void CrdtDatastore::CancelAndCloseNow()
    {
        bool expected = false;
        if ( !shutdown_started_.compare_exchange_strong( expected, true ) )
        {
            logger_->warn( "CancelAndCloseNow called but shutdown has already started" );
            return;
        }

        logger_->info(
            "CancelAndCloseNow: begin (pending_jobs={}, self_queue={}, root_queue={}, pending_roots={}, active_root={})",
            pending_jobs_.size(),
            selfCreatedJobList_.size(),
            rootCIDJobList_.size(),
            pendingRootQueue_.size(),
            activeRootCID_.has_value() );

        closeStarted_ = true;
        {
            std::lock_guard lock( forcedWalkMutex_ );
            CancelForcedWalkLocked();
        }
        // Signal before the waits so a worker parked in DAGSyncer::getNode() can
        // see it and unwind; the actual syncer teardown has to come after the
        // waits, or it races the workers still polling graphsync state.
        if ( dagSyncer_ )
        {
            dagSyncer_->Stop();
        }
        StopWorkerLoops();

        if ( IsCurrentThreadInternalWorker() )
        {
            logger_->error( "{}: CancelAndCloseNow called from CRDT worker thread; deferring waits to helper thread",
                            __func__ );
            auto keep_alive = shared_from_this();
            std::thread( [keep_alive = std::move( keep_alive )]() { keep_alive->StopSyncerAfterWorkerDrain(); } )
                .detach();
            return;
        }

        StopSyncerAfterWorkerDrain();

        started_ = false;
        logger_->info( "CancelAndCloseNow: CRDT workers stopped" );
        logger_->debug(
            "CancelAndCloseNow: end (pending_jobs={}, self_queue={}, root_queue={}, pending_roots={}, active_root={})",
            pending_jobs_.size(),
            selfCreatedJobList_.size(),
            rootCIDJobList_.size(),
            pendingRootQueue_.size(),
            activeRootCID_.has_value() );
    }

    void CrdtDatastore::StopWorkerLoops()
    {
        if ( handleNextThreadRunning_ )
        {
            handleNextThreadRunning_ = false;
            if ( broadcaster_ )
            {
                broadcaster_->CancelWait();
            }
        }

        if ( rebroadcastThreadRunning_ )
        {
            rebroadcastThreadRunning_ = false;
            rebroadcastCv_.notify_all();
        }

        if ( dagWorkerJobListThreadRunning_ )
        {
            dagWorkerJobListThreadRunning_ = false;
            for ( auto &dagWorker : dagWorkers_ )
            {
                dagWorker->dagWorkerThreadRunning_ = false;
            }
        }

        dagWorkerCv_.notify_all();
    }

    bool CrdtDatastore::IsCurrentThreadInternalWorker() const
    {
        const auto      caller_id = std::this_thread::get_id();
        std::lock_guard lock( workerThreadIdsMutex_ );

        if ( caller_id == handleNextThreadId_ || caller_id == rebroadcastThreadId_ )
        {
            return true;
        }

        for ( const auto &dagWorker : dagWorkers_ )
        {
            if ( caller_id == dagWorker->threadId_ )
            {
                return true;
            }
        }
        return false;
    }

    void CrdtDatastore::StopSyncerAfterWorkerDrain()
    {
        WaitForWorkersToExit();
        if ( dagSyncer_ )
        {
            dagSyncer_->StopSync();
        }
    }

    void CrdtDatastore::WaitForWorkersToExit()
    {
        logger_->debug( "WaitForWorkersToExit: waiting for {} DAG worker(s)", dagWorkers_.size() );
        std::size_t worker_index = 0;
        for ( auto &dagWorker : dagWorkers_ )
        {
            if ( dagWorker->dagWorkerFuture_.valid() )
            {
                logger_->debug( "WaitForWorkersToExit: waiting for DAG worker {} thread_id={}",
                                worker_index,
                                dagWorker->threadId_ );
                dagWorker->dagWorkerFuture_.wait();
                logger_->debug( "WaitForWorkersToExit: DAG worker {} finished", worker_index );
            }
            ++worker_index;
        }

        if ( handleNextFuture_.valid() )
        {
            logger_->debug( "WaitForWorkersToExit: waiting for HandleNext thread_id={}", handleNextThreadId_ );
            handleNextFuture_.wait();
            logger_->debug( "WaitForWorkersToExit: HandleNext finished" );
        }

        if ( rebroadcastFuture_.valid() )
        {
            logger_->debug( "WaitForWorkersToExit: waiting for rebroadcast thread_id={}", rebroadcastThreadId_ );
            rebroadcastFuture_.wait();
            logger_->debug( "WaitForWorkersToExit: rebroadcast finished" );
        }

        {
            std::lock_guard        lock( dagWorkerMutex_ );
            std::queue<RootCIDJob> empty1, empty2;
            std::swap( rootCIDJobList_, empty1 );
            std::swap( selfCreatedJobList_, empty2 );
            pending_jobs_.clear();
            failedRootRetries_.clear();
            failedRootRetryCount_.store( 0, std::memory_order_relaxed );
        }

        {
            std::lock_guard lock( workerThreadIdsMutex_ );
            handleNextThreadId_  = {};
            rebroadcastThreadId_ = {};
            for ( auto &dagWorker : dagWorkers_ )
            {
                dagWorker->threadId_ = {};
            }
        }
    }

    void CrdtDatastore::HandleCIDBroadcast()
    {
        if ( broadcaster_ == nullptr )
        {
            handleNextThreadRunning_ = false;
            return;
        }

        // Drain everything queued. Taking one message per wake-up capped intake at
        // one announcement per wait interval however fast they arrived.
        while ( handleNextThreadRunning_ )
        {
            auto broadcasterNextResult = broadcaster_->Next();
            if ( broadcasterNextResult.has_failure() )
            {
                return;
            }

            auto decodeResult = DecodeBroadcast( broadcasterNextResult.value() );
            if ( decodeResult.has_failure() )
            {
                logger_->error( "Broadcaster: Unable to decode broadcast (error code {})",
                                std::to_string( broadcasterNextResult.error().value() ) );
                continue;
            }

            for ( const auto &bCastHeadCID : decodeResult.value() )
            {
                logger_->trace( "{}: Received CID {}", __func__, bCastHeadCID.toString().value() );
                auto dagSyncerResult = dagSyncer_->HasBlock( bCastHeadCID );
                if ( dagSyncerResult.has_failure() )
                {
                    logger_->error( "{}: error checking for known block", __func__ );
                    continue;
                }
                if ( dagSyncerResult.value() )
                {
                    // cid is known. Skip walking tree
                    logger_->trace( "{}: Already processed block {}", __func__, bCastHeadCID.toString().value() );
                    continue;
                }

                // D-02 re-delivery guard: the block is absent (HasBlock miss
                // above) but the never-erased seal marker may still record a
                // root this node processed and later pruned. Such a root is
                // terminal -- re-fetching it would resurrect pruned state on
                // the single DAG worker, so skip before any cache, pending, or
                // enqueue consult. The seal markers are the dedup of record;
                // no new durable state.
                auto resolved_result = dagSyncer_->isResolved( bCastHeadCID );
                if ( resolved_result.has_failure() )
                {
                    logger_->error( "{}: error checking resolved state for CID {}",
                                    __func__,
                                    bCastHeadCID.toString().value() );
                    continue;
                }
                if ( resolved_result.value() )
                {
                    logger_->trace( "{}: Pruned root {} re-delivered - terminal, skipping",
                                    __func__,
                                    bCastHeadCID.toString().value() );
                    continue;
                }

                if ( dagSyncer_->IsCIDInCache( bCastHeadCID ) )
                {
                    // If the CID request was already triggered but node didn't finish processing
                    bool retry_failed = false;
                    {
                        std::lock_guard lock( dagWorkerMutex_ );
                        auto            it = pending_jobs_.find( bCastHeadCID );
                        // CR-02: GIVEN_UP is restartable by rebroadcast exactly as
                        // FAILED is - the give-up design's stated backstop. The
                        // cumulative given_up_total counter is deliberately NOT
                        // reset (it counts historical give-ups); the current-state
                        // given_up count drops as the entry leaves the terminal.
                        if ( it != pending_jobs_.end()
                             && ( it->second == JobStatus::FAILED || it->second == JobStatus::GIVEN_UP ) )
                        {
                            pending_jobs_.erase( it );
                            // A fresh broadcast restarts the local retry budget.
                            ClearFailedRootRetryLocked( bCastHeadCID );
                            retry_failed = true;
                        }
                    }

                    if ( retry_failed )
                    {
                        logger_->warn( "{}: Clearing failed job for CID {}, allowing retry",
                                       __func__,
                                       bCastHeadCID.toString().value() );
                        (void) dagSyncer_->DeleteCIDBlock( bCastHeadCID );
                    }
                    else
                    {
                        logger_->trace( "{}: Processing block {} on graphsync",
                                        __func__,
                                        bCastHeadCID.toString().value() );
                        continue;
                    }
                }

                if ( IsRootCIDPendingOrActive( bCastHeadCID ) )
                {
                    logger_->trace( "{}: Root CID {} already pending/active",
                                    __func__,
                                    bCastHeadCID.toString().value() );
                    continue;
                }

                if ( EnqueueRootCID( bCastHeadCID ) )
                {
                    logger_->debug( "{}: Queueing processing for block {}", __func__, bCastHeadCID.toString().value() );
                    dagWorkerCv_.notify_one(); // wake a worker to possibly seed the next root
                }
                else
                {
                    logger_->trace( "{}: Root CID {} could not be enqueued (already pending)",
                                    __func__,
                                    bCastHeadCID.toString().value() );
                }
            }
        }
    }

    outcome::result<void> CrdtDatastore::HandleRootCIDBlock( const CID &aCid )
    {
        logger_->debug( "{}: begin for root CID {}", __func__, aCid.toString().value() );
        auto root_job_result = CreateRootJob( aCid );
        if ( root_job_result.has_failure() )
        {
            MarkJobFailed( aCid, root_job_result.error() );
            return root_job_result.as_failure();
        }
        logger_->debug( "{}: root job created for root CID {}", __func__, aCid.toString().value() );

        auto links_result = GetLinksToFetch( root_job_result.value() );
        if ( links_result.has_failure() )
        {
            MarkJobFailed( aCid, links_result.error() );
            return links_result.as_failure();
        }
        logger_->debug( "{}: {} link(s) discovered for root CID {}",
                        __func__,
                        links_result.value().size(),
                        aCid.toString().value() );

        auto fetch_result = FetchNodes( root_job_result.value(), links_result.value() );
        if ( fetch_result.has_failure() )
        {
            MarkJobFailed( aCid, fetch_result.error() );
            return fetch_result.as_failure();
        }
        logger_->debug( "{}: fetch complete for root CID {}", __func__, aCid.toString().value() );
        return outcome::success();
    }

    outcome::result<CrdtDatastore::RootCIDJob> CrdtDatastore::CreateRootJob( const CID &aRootCID )
    {
        logger_->debug( "{}: Creating the Root Job for CID {}", __func__, aRootCID.toString().value() );
        dagSyncer_->InitCIDBlock( aRootCID );
        logger_->debug( "{}: InitCIDBlock complete for root CID {}", __func__, aRootCID.toString().value() );
        BOOST_OUTCOME_TRY( auto root_node, dagSyncer_->getNode( aRootCID ) );

        logger_->debug( "{}: Root Job created for CID {}", __func__, aRootCID.toString().value() );

        RootCIDJob rootJob{ root_node, root_node, false };

        return rootJob;
    }

    outcome::result<std::set<CID>> CrdtDatastore::GetLinksToFetch( const RootCIDJob &job )
    {
        std::set<CID> cids_to_fetch;
        auto          node_to_process = job.node_;
        if ( node_to_process == nullptr )
        {
            node_to_process = job.root_node_;
        }

        std::set<std::string> topics_to_update_cid = node_to_process->getDestinations();

        for ( auto &topic : topics_to_update_cid )
        {
            logger_->debug( "{}: Recording head to add: {}, {}",
                            __func__,
                            job.root_node_->getCID().toString().value(),
                            topic );
            std::lock_guard<std::mutex> lock( pendingHeadsMutex_ );
            pendingHeadsByRootCID_[job.root_node_->getCID()].emplace( job.root_node_->getCID(), topic );
        }
        if ( !node_to_process->getLinks().empty() )
        {
            logger_->debug( "{}: Checking links for CID {}", __func__, node_to_process->getCID().toString().value() );
            for ( auto &topic : topics_to_update_cid )
            {
                logger_->trace( "{}: Verifying topic {}", __func__, topic );

                auto [links_to_fetch, known_cids] = dagSyncer_->TraverseCIDsLinks( *node_to_process, topic, {} );

                for ( const auto &[cid, _dontcare] : known_cids )
                {
                    if ( logger_->level() <= spdlog::level::trace )
                    {
                        logger_->trace( "{}: known cid: {}, {}", __func__, cid.toString().value(), _dontcare );
                    }
                    if ( heads_->IsHead( cid, _dontcare ) )
                    {
                        if ( logger_->level() <= spdlog::level::debug )
                        {
                            logger_->debug( "{}: Recording replacement of {} with {} on topic {} ({}) ",
                                            __func__,
                                            cid.toString().value(),
                                            job.root_node_->getCID().toString().value(),
                                            topic,
                                            _dontcare );
                        }
                        if ( topic != _dontcare )
                        {
                            logger_->error( "{}: Topic {} different from known {} ", __func__, topic, _dontcare );
                        }
                        std::lock_guard<std::mutex> lock( pendingHeadsMutex_ );
                        pendingHeadsByRootCID_[job.root_node_->getCID()].emplace( cid, topic );
                        logger_->debug( "{}: Recorded replacement of {} with {} on topic {} ({}) ",
                                        __func__,
                                        cid.toString().value(),
                                        job.root_node_->getCID().toString().value(),
                                        topic,
                                        _dontcare );
                    }
                }

                if ( known_cids.empty() )
                {
                    std::lock_guard<std::mutex> lock( pendingHeadsMutex_ );
                    pendingHeadsByRootCID_[job.root_node_->getCID()].emplace( job.root_node_->getCID(), topic );
                }

                for ( const auto &[cid, link_name] : links_to_fetch )
                {
                    logger_->debug( "{}: Not known cid: {}, {}", __func__, cid.toString().value(), link_name );
                    if ( topicNames_.find( link_name ) != topicNames_.end() )
                    {
                        cids_to_fetch.emplace( cid );
                    }
                }
            }
        }
        return cids_to_fetch;
    }

    outcome::result<void> CrdtDatastore::FetchNodes( const RootCIDJob &aRootJob, const std::set<CID> &aLinks )
    {
        if ( aLinks.empty() )
        {
            logger_->debug( "{}: No links to fetch, sending root CID", __func__ );
            {
                RootCIDJob       root_node_only_job{ nullptr, aRootJob.root_node_, aRootJob.created_by_self_ };
                std::unique_lock lock( dagWorkerMutex_ );
                rootCIDJobList_.push( root_node_only_job );
            }
            dagWorkerCv_.notify_one();
            return outcome::success();
        }

        for ( const auto &cid : aLinks )
        {
            if ( logger_->level() <= spdlog::level::debug )
            {
                logger_->debug( "{}: Trying to fetch node {} from Root Job {} ",
                                __func__,
                                cid.toString().value(),
                                aRootJob.root_node_->getCID().toString().value() );
            }

            dagSyncer_->InitCIDBlock( cid );
            logger_->debug( "{}: InitCIDBlock complete for node {} from Root Job {}",
                            __func__,
                            cid.toString().value(),
                            aRootJob.root_node_->getCID().toString().value() );
            logger_->debug( "{}: getNode begin for node {} from Root Job {}",
                            __func__,
                            cid.toString().value(),
                            aRootJob.root_node_->getCID().toString().value() );
            BOOST_OUTCOME_TRY( auto node, dagSyncer_->getNode( cid ) );
            logger_->debug( "{}: getNode complete for node {} from Root Job {}",
                            __func__,
                            cid.toString().value(),
                            aRootJob.root_node_->getCID().toString().value() );

            RootCIDJob newRootJob;

            newRootJob.root_node_       = aRootJob.root_node_;
            newRootJob.node_            = node;
            newRootJob.created_by_self_ = false;

            if ( logger_->level() <= spdlog::level::debug )
            {
                logger_->debug( "{}: Got the node {} sending to workers. Root Job {} ",
                                __func__,
                                cid.toString().value(),
                                aRootJob.root_node_->getCID().toString().value() );
            }
            {
                std::unique_lock lock( dagWorkerMutex_ );
                rootCIDJobList_.push( newRootJob );
            }
            dagWorkerCv_.notify_one();
        }
        return outcome::success();
    }

    outcome::result<CrdtDatastore::FilteredDelta> CrdtDatastore::GetDeltaFromNode( const IPLDNode &aNode,
                                                                                   bool            created_by_self )
    {
        auto nodeBuffer = aNode.content();

        FilteredDelta filtered;
        if ( !filtered.delta.ParseFromArray( nodeBuffer.data(), nodeBuffer.size() ) )
        {
            logger_->debug( "{}: Can't parse delta from node buffer {}", __func__, aNode.getCID().toString().value() );
            return CrdtDatastore::Error::NODE_DESERIALIZATION;
        }

        if ( !created_by_self )
        {
            filtered.dependency_stalled = crdt_filter_.FilterElementsOnDelta( filtered.delta );
            //crdt_filter_.FilterTombstonesOnDelta( aDelta );
            logger_->debug( "{}: Filtering node {} ", __func__, aNode.getCID().toString().value() );
        }
        else
        {
            logger_->debug( "{}: Posting node {} without filtering", __func__, aNode.getCID().toString().value() );
        }
        return filtered;
    }

    outcome::result<void> CrdtDatastore::MergeDataFromDelta( const CID &node_cid, const Delta &aDelta )
    {
        BOOST_OUTCOME_TRY( auto cid_string, node_cid.toString() );
        logger_->debug( "{}: Merging node {} On CRDT", __func__, cid_string );
        BOOST_OUTCOME_TRY( set_->Merge( aDelta, cid_string ) );
        return outcome::success();
    }

    outcome::result<void> CrdtDatastore::ProcessJobIteration( const RootCIDJob &job_to_process )
    {
        logger_->debug( "{}: Starting to process Root CID", __func__ );

        BOOST_OUTCOME_TRY( auto root_cid_string, job_to_process.root_node_->getCID().toString() );
        logger_->debug( "{}: Processing Root CID job {}", __func__, root_cid_string );

        auto node_to_process = job_to_process.node_;
        bool is_root         = false;
        if ( node_to_process == nullptr )
        {
            node_to_process = job_to_process.root_node_;
            is_root         = true;
        }

        BOOST_OUTCOME_TRY( auto cid_string, node_to_process->getCID().toString() );

        BOOST_OUTCOME_TRY( auto filtered, GetDeltaFromNode( *node_to_process, job_to_process.created_by_self_ ) );
        auto &delta = filtered.delta;
        if ( filtered.dependency_stalled )
        {
            // The stripped element belongs to this node, which may be deep inside the
            // walk: track the node itself, because re-walking the root would stop at
            // the already-resolved links and never look at this delta again.
            logger_->info( "{}: element dependency not synced, re-evaluating {} later", __func__, cid_string );
            std::lock_guard lock( dagWorkerMutex_ );
            ScheduleStalledDeltaRetryLocked( node_to_process->getCID() );
        }

        logger_->debug( "{}: Merging Deltas from {}", __func__, cid_string );

        BOOST_OUTCOME_TRY( MergeDataFromDelta( node_to_process->getCID(), delta ) );
        logger_->debug( "{}: Merge complete for {}", __func__, cid_string );

        logger_->debug( "{}: Recording block on DAG Syncher {}", __func__, cid_string );
        BOOST_OUTCOME_TRY( dagSyncer_->addNode( node_to_process ) );
        logger_->debug( "{}: addNode complete for {}", __func__, cid_string );

        (void) dagSyncer_->DeleteCIDBlock( node_to_process->getCID() );
        logger_->debug( "{}: DeleteCIDBlock complete for {}", __func__, cid_string );

        BOOST_OUTCOME_TRY( auto links, GetLinksToFetch( job_to_process ) );
        logger_->debug( "{}: GetLinksToFetch complete for {}, links={}", __func__, cid_string, links.size() );
        const bool should_fetch_links = !job_to_process.created_by_self_ && !links.empty();

        if ( links.empty() && !is_root )
        {
            //create one last job to finalize the root node
            logger_->debug( "{}: Finishing root job: {}, Creating the root CID job.", __func__, root_cid_string );
            RootCIDJob root_final_job{ nullptr, job_to_process.root_node_, job_to_process.created_by_self_ };
            {
                std::unique_lock lock( dagWorkerMutex_ );
                rootCIDJobList_.push( root_final_job );
            }
        }
        else if ( should_fetch_links )
        {
            logger_->debug( "{}: Fetching {} links for Root job: {}", __func__, links.size(), root_cid_string );
            BOOST_OUTCOME_TRY( FetchNodes( job_to_process, links ) );
            logger_->debug( "{}: Nodes fetched for Root job: {}", __func__, root_cid_string );
        }
        else if ( is_root )
        {
            if ( job_to_process.created_by_self_ && !links.empty() )
            {
                logger_->error( "{}: Self-created job {}, skipping fetch of {} links and finalizing heads",
                                __func__,
                                root_cid_string,
                                links.size() );
            }
            logger_->debug( "{}: Root finalized: {}, Updating CRDT Heads", __func__, root_cid_string );
            // ConvergentImmutablePriority is a sentinel, not a height: recording it
            // in the heads table poisons maxHeight for every later CreateDAGNode,
            // whose height+1 wraps to 0 and makes fresh-key writes tie at priority 0
            // (SetValue then fails the tie-break value read with NOT_FOUND). Record
            // the immutable delta at the current max height instead so the sequence
            // stays monotonic without ever reaching the sentinel.
            uint64_t head_priority = delta.priority();
            if ( head_priority == CrdtSet::ConvergentImmutablePriority )
            {
                BOOST_OUTCOME_TRY( auto current_heads, heads_->GetList( {} ) );
                head_priority = current_heads.second;
            }
            UpdateCRDTHeads( job_to_process.root_node_->getCID(),
                             head_priority,
                             job_to_process.created_by_self_ || has_full_node_topic_ );
            logger_->debug( "{}: UpdateCRDTHeads complete for {}", __func__, root_cid_string );
            {
                std::unique_lock lk( dagWorkerMutex_ );
                activeRootCID_.reset(); // this root fully done
            }
            dagWorkerCv_.notify_all(); // let one worker seed the next root

            // Signal job completion after UpdateCRDTHeads is done
            {
                std::lock_guard lock( dagWorkerMutex_ );
                auto            it = pending_jobs_.find( job_to_process.root_node_->getCID() );
                if ( it != pending_jobs_.end() )
                {
                    it->second = JobStatus::COMPLETED;
                }
            }
            dagWorkerCv_.notify_all();
        }

        return outcome::success();
    }

    outcome::result<std::vector<CID>> CrdtDatastore::DecodeBroadcast( const Buffer &buff )
    {
        CRDTBroadcast bcastData;
        auto          string_data = std::string( buff.toString() );

        if ( !string_data.size() )
        {
            return outcome::failure( boost::system::error_code{} );
        }
        if ( !bcastData.MergeFromString( string_data ) )
        {
            return outcome::failure( boost::system::error_code{} );
        }
        if ( !bcastData.IsInitialized() )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        auto msgReflect = bcastData.GetReflection();

        if ( msgReflect == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        if ( !msgReflect->GetUnknownFields( bcastData ).empty() )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        std::vector<CID> bCastHeads;
        for ( const auto &head : bcastData.heads() )
        {
            auto cidResult = CID::fromString( head.cid() );
            if ( cidResult.has_failure() )
            {
                return outcome::failure( boost::system::error_code{} );
            }

            bCastHeads.push_back( cidResult.value() );
        }
        return bCastHeads;
    }

    outcome::result<CrdtDatastore::Buffer> CrdtDatastore::EncodeBroadcast( const std::unordered_set<CID> &heads )
    {
        CRDTBroadcast bcastData;

        for ( const auto &head : heads )
        {
            auto encodedHead = bcastData.add_heads();

            // Check cache first to avoid expensive base58 encoding
            std::string cid_string;
            {
                std::lock_guard<std::mutex> lock( cid_string_cache_mutex_ );
                auto                        it = cid_string_cache_.find( head );
                if ( it != cid_string_cache_.end() )
                {
                    cid_string = it->second;
                    logger_->trace( "CID string cache hit for CID {}", cid_string );
                }
            }

            // Cache miss - compute and cache the string
            if ( cid_string.empty() )
            {
                auto strHeadResult = head.toString();
                if ( !strHeadResult.has_failure() )
                {
                    cid_string = strHeadResult.value();
                    std::lock_guard<std::mutex> lock( cid_string_cache_mutex_ );
                    cid_string_cache_[head] = cid_string;
                    logger_->trace( "CID string cache miss - cached CID {}", cid_string );
                }
                else
                {
                    continue; // Skip this CID if conversion fails
                }
            }

            encodedHead->set_cid( cid_string );
        }

        Buffer outputBuffer;
        outputBuffer.put( bcastData.SerializeAsString() );
        return outputBuffer;
    }

    outcome::result<CrdtDatastore::Buffer> CrdtDatastore::EncodeBroadcastStatic( const std::set<CID> &heads )
    {
        CRDTBroadcast bcastData;
        for ( const auto &head : heads )
        {
            auto encodedHead   = bcastData.add_heads();
            auto strHeadResult = head.toString();
            if ( !strHeadResult.has_failure() )
            {
                encodedHead->set_cid( strHeadResult.value() );
            }
        }

        Buffer outputBuffer;
        outputBuffer.put( bcastData.SerializeAsString() );
        return outputBuffer;
    }

    void CrdtDatastore::RebroadcastHeads()
    {
        std::unordered_set<std::string> pending_topics;
        {
            std::lock_guard lock( rebroadcastMutex_ );
            pending_topics.swap( pendingBroadcastTopics_ );
        }

        std::unordered_set<std::string> topics_to_broadcast = GetTopicNames();
        topics_to_broadcast.insert( pending_topics.begin(), pending_topics.end() );

        if ( topics_to_broadcast.empty() )
        {
            return;
        }

        auto getListResult = heads_->GetList( topics_to_broadcast );
        if ( getListResult.has_failure() )
        {
            logger_->error( "RebroadcastHeads: Failed to get list of heads (error code {})", getListResult.error() );
            return;
        }
        auto [head_map, maxHeight] = getListResult.value();

        // Get PeerInfo once before the loop to avoid repeated calls
        boost::optional<libp2p::peer::PeerInfo> peerInfo;
        if ( broadcaster_ )
        {
            // Cast the broadcaster's DAG syncer to GraphsyncDAGSyncer to get PeerInfo
            auto dagSyncerPtr = std::static_pointer_cast<GraphsyncDAGSyncer>( broadcaster_->GetDagSyncer() );
            if ( dagSyncerPtr )
            {
                auto peerInfoResult = dagSyncerPtr->GetPeerInfo();
                if ( peerInfoResult.has_value() )
                {
                    peerInfo = peerInfoResult.value();
                }
                else
                {
                    logger_->warn( "RebroadcastHeads: Failed to get peer info, broadcasts will retry per-call" );
                }
            }
        }

        for ( const auto &[topic_name, cid_set] : head_map ) // Changed from cid_map to head_map
        {
            auto broadcastResult = Broadcast( cid_set, topic_name, peerInfo );
            if ( broadcastResult.has_failure() )
            {
                logger_->error( "RebroadcastHeads: Broadcast failed" );
            }
            else
            {
                logger_->trace( "RebroadcastHeads: Broadcasted CIDs to topic {} ", topic_name );
                for ( const auto &cid : cid_set )
                {
                    if ( logger_->level() == spdlog::level::trace )
                    {
                        logger_->trace( "RebroadcastHeads: CID {} ", cid.toString().value() );
                    }
                }
            }
        }
    }

    outcome::result<void> CrdtDatastore::BroadcastHeadsForTopics( const std::set<std::string> &topics )
    {
        if ( !broadcast_enabled_ )
        {
            logger_->error( "{}: broadcast suppressed", __func__ );
            return outcome::success();
        }

        if ( topics.empty() )
        {
            logger_->debug( "BroadcastHeadsForTopics: No topics requested" );
            return outcome::success();
        }

        auto head_list_result = heads_->GetList();
        if ( head_list_result.has_error() )
        {
            logger_->error( "BroadcastHeadsForTopics: Failed to get head list" );
            return outcome::failure( head_list_result.error() );
        }

        auto [head_map, maxHeight] = head_list_result.value();

        // Get PeerInfo once to reuse across broadcasts
        boost::optional<libp2p::peer::PeerInfo> peerInfo;
        {
            auto dagSyncerPtr = std::static_pointer_cast<GraphsyncDAGSyncer>( broadcaster_->GetDagSyncer() );
            if ( dagSyncerPtr )
            {
                auto peerInfoResult = dagSyncerPtr->GetPeerInfo();
                if ( peerInfoResult.has_value() )
                {
                    peerInfo = peerInfoResult.value();
                }
                else
                {
                    logger_->warn( "BroadcastHeadsForTopics: Failed to get peer info, broadcasts will retry per-call" );
                }
            }
        }

        // Broadcast heads for each requested topic
        for ( const auto &topic_name : topics )
        {
            auto it = head_map.find( topic_name );
            if ( it == head_map.end() || it->second.empty() )
            {
                logger_->debug( "BroadcastHeadsForTopics: No heads to broadcast for topic {}", topic_name );
                continue;
            }

            // Joiner-directed (sole caller: GlobalDB::RequestHeadBroadcast,
            // the signed HeadRequest response): force past the change gate,
            // rate-limited per topic inside Broadcast so concurrent requesters
            // amortize into one publish per window.
            auto broadcastResult = Broadcast( it->second, topic_name, peerInfo, /*force_broadcast=*/true );
            if ( broadcastResult.has_failure() )
            {
                logger_->error( "BroadcastHeadsForTopics: Broadcast failed for topic {}", topic_name );
            }
            else
            {
                logger_->debug( "BroadcastHeadsForTopics: Broadcasted {} heads for topic {}",
                                it->second.size(),
                                topic_name );
            }
        }

        return outcome::success();
    }

    outcome::result<CrdtDatastore::Buffer> CrdtDatastore::GetKey( const HierarchicalKey &aKey ) const
    {
        return set_->GetElement( aKey.GetKey() );
    }

    std::string CrdtDatastore::GetKeysPrefix() const
    {
        return set_->KeysKey( "" ).GetKey();
    }

    std::string CrdtDatastore::GetValueSuffix()
    {
        return '/' + CrdtSet::GetValueSuffix();
    }

    outcome::result<CrdtDatastore::QueryResult> CrdtDatastore::QueryKeyValues( std::string_view aPrefix ) const
    {
        return set_->QueryElements( aPrefix, CrdtSet::QuerySuffix::QUERY_VALUESUFFIX );
    }

    outcome::result<CrdtDatastore::QueryResult> CrdtDatastore::QueryKeyValues(
        const std::string &prefix_base,
        const std::string &middle_part,
        const std::string &remainder_prefix ) const
    {
        if ( set_ == nullptr )
        {
            return outcome::failure( storage::DatabaseError::UNITIALIZED );
        }
        return set_->QueryElements( prefix_base,
                                    middle_part,
                                    remainder_prefix,
                                    CrdtSet::QuerySuffix::QUERY_VALUESUFFIX );
    }

    outcome::result<bool> CrdtDatastore::HasKey( const HierarchicalKey &aKey ) const
    {
        return set_->IsValueInSet( aKey.GetKey() );
    }

    outcome::result<void> CrdtDatastore::StageEraseElement( const std::unique_ptr<storage::BufferBatch> &aDataStore,
                                                            const std::string                           &aKey )
    {
        if ( set_ == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        return set_->StageEraseElement( aDataStore, aKey );
    }

    std::unique_lock<std::recursive_mutex> CrdtDatastore::MakeComposeLock()
    {
        if ( set_ == nullptr )
        {
            // Non-owning guard -- the caller fails closed on !owns_lock().
            return std::unique_lock<std::recursive_mutex>{};
        }

        return set_->MakeComposeLock();
    }

    outcome::result<CID> CrdtDatastore::PutKey( const HierarchicalKey                 &aKey,
                                                const Buffer                          &aValue,
                                                const std::unordered_set<std::string> &topics )
    {
        auto deltaResult = CreateDeltaToAdd( aKey.GetKey(), std::string( aValue.toString() ) );
        if ( deltaResult.has_failure() )
        {
            return outcome::failure( deltaResult.error() );
        }

        return Publish( deltaResult.value(), topics );
    }

    outcome::result<void> CrdtDatastore::PutKeyLocal( const HierarchicalKey &aKey,
                                                      const Buffer          &aValue,
                                                      const std::string     &aID )
    {
        auto deltaResult = CreateDeltaToAdd( aKey.GetKey(), std::string( aValue.toString() ) );
        if ( deltaResult.has_failure() )
        {
            return outcome::failure( deltaResult.error() );
        }

        auto priorityResult = set_->GetPriority( aKey.GetKey() );
        if ( priorityResult.has_failure() )
        {
            return outcome::failure( priorityResult.error() );
        }

        // Write at the SAME priority as the stored value, not +1: a local
        // derived write (e.g. ParseRevokeTransaction's detach_flag rewrite) is
        // not a chain advance in the broadcast height sequence. Bumping +1 let
        // one local write permanently outrank every later broadcast write to the
        // key on this node (a certified re-registration could never overwrite a
        // revoked record). At equal priority the tie-break writes the new value
        // (values differ), keeping derived state mutable by authoritative
        // broadcasts while still replacing whatever was stored.
        deltaResult.value()->set_priority( priorityResult.value() );

        return set_->Merge( *deltaResult.value(), aID );
    }

    outcome::result<CID> CrdtDatastore::PutConvergentImmutableKey(
        const HierarchicalKey                 &aKey,
        const Buffer                          &aValue,
        const std::unordered_set<std::string> &topics )
    {
        auto deltaResult = CreateDeltaToAdd( aKey.GetKey(), std::string( aValue.toString() ) );
        if ( deltaResult.has_failure() )
        {
            return outcome::failure( deltaResult.error() );
        }

        deltaResult.value()->set_priority( CrdtSet::ConvergentImmutablePriority );
        return Publish( deltaResult.value(), topics );
    }

    outcome::result<CID> CrdtDatastore::DeleteKey( const HierarchicalKey                 &aKey,
                                                   const std::unordered_set<std::string> &topics )
    {
        auto deltaResult = CreateDeltaToRemove( aKey.GetKey() );
        if ( deltaResult.has_failure() )
        {
            return outcome::failure( deltaResult.error() );
        }

        if ( deltaResult.value()->tombstones().empty() )
        {
            return outcome::success();
        }

        return Publish( deltaResult.value(), topics );
    }

    outcome::result<CID> CrdtDatastore::Publish( const std::shared_ptr<Delta>          &aDelta,
                                                 const std::unordered_set<std::string> &topics )
    {
        BOOST_OUTCOME_TRY( auto node, CreateDAGNode( aDelta, topics ) );
        BOOST_OUTCOME_TRY( auto newCID, AddDAGNode( node ) );
        return newCID;
    }

    outcome::result<void> CrdtDatastore::Broadcast( const std::unordered_set<CID>          &cids,
                                                    const std::string                      &topic,
                                                    boost::optional<libp2p::peer::PeerInfo> peerInfo,
                                                    bool                                    force_broadcast )
    {
        if ( !broadcast_enabled_ )
        {
            logger_->error( "{}: No broadcaster, Failed to broadcast", __func__ );
            return outcome::success();
        }

        if ( !broadcaster_ )
        {
            logger_->error( "{}: No broadcaster, Failed to broadcast", __func__ );
            return outcome::failure( boost::system::error_code{} );
        }
        if ( cids.empty() )
        {
            logger_->error( "{}: Cids Empty, Failed to broadcast", __func__ );
            return outcome::success();
        }

        const uint64_t head_hash = HashHeadSet( topic, cids );
        if ( force_broadcast )
        {
            // Joiner pull (sole caller chain: BroadcastHeadsForTopics <-
            // GlobalDB::RequestHeadBroadcast <- the signed HeadRequest
            // handler): bypasses the change gate, but is rate-limited per
            // topic so N concurrent requesters amortize into one publish.
            // The default 60 s window is shorter than gossip's
            // message_cache_lifetime (2 min), so a suppressed requester is
            // still served by the recent copy replaying from mesh mcaches;
            // a parked client's retry loop re-pulls after expiry otherwise.
            // Aggregate bound: M servers x 1 publish per window = the
            // pre-gate heartbeat baseline, only while clients actually pull.
            std::lock_guard<std::mutex> lock( lastBroadcastHeadMutex_ );
            const auto                  now  = std::chrono::steady_clock::now();
            const auto                  last = lastForcedBroadcastTime_.find( topic );
            if ( last != lastForcedBroadcastTime_.end()
                 && ( now - last->second ) < forcedBroadcastMinInterval_ )
            {
                logger_->debug( "{}: forced broadcast for topic {} suppressed (last forced {} s ago)",
                                __func__,
                                topic,
                                std::chrono::duration_cast<std::chrono::seconds>( now - last->second ).count() );
                return outcome::success();
            }
        }
        else
        {
            // Change gate: skip re-publishing a head set identical to this topic's
            // last SUCCESSFUL broadcast (both the rebroadcast timer and the write-event
            // path land here). The hash is recorded only after the broadcaster accepted
            // the payload, so a failed send retries on the next tick.
            std::lock_guard<std::mutex> lock( lastBroadcastHeadMutex_ );
            const auto                  it = lastBroadcastHeadHash_.find( topic );
            if ( ( it != lastBroadcastHeadHash_.end() ) && ( it->second == head_hash ) )
            {
                return outcome::success();
            }
        }

        auto encodedBufferResult = EncodeBroadcast( cids );
        if ( encodedBufferResult.has_failure() )
        {
            logger_->error( "{}: Encoding failed, Failed to broadcast", __func__ );
            return outcome::failure( encodedBufferResult.error() );
        }

        auto bcastResult = broadcaster_->Broadcast( encodedBufferResult.value(), topic, peerInfo );
        if ( bcastResult.has_failure() )
        {
            logger_->error( "{}: Broadcaster failed to broadcast", __func__ );
            return outcome::failure( bcastResult.error() );
        }
        {
            std::lock_guard<std::mutex> lock( lastBroadcastHeadMutex_ );
            lastBroadcastHeadHash_[topic] = head_hash;
            if ( force_broadcast )
            {
                lastForcedBroadcastTime_[topic] = std::chrono::steady_clock::now();
            }
        }
        return outcome::success();
    }

    void CrdtDatastore::SetForcedBroadcastMinIntervalForTest( std::chrono::steady_clock::duration interval )
    {
        std::lock_guard<std::mutex> lock( lastBroadcastHeadMutex_ );
        forcedBroadcastMinInterval_ = interval;
    }

    outcome::result<std::shared_ptr<CrdtDatastore::IPLDNode>> CrdtDatastore::CreateIPLDNode(
        const std::vector<std::pair<CID, std::string>> &aHeads,
        const std::shared_ptr<Delta>                   &aDelta,
        const std::unordered_set<std::string>          &topics ) const
    {
        if ( aDelta == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        auto node = ipfs_lite::ipld::IPLDNodeImpl::createFromString( aDelta->SerializeAsString() );
        if ( node == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }
        //Log expensive toString only if trace enabled
        if ( logger_->level() == spdlog::level::trace )
        {
            logger_->trace( "{}: added destination for block {{ cid=\"{}\" }}",
                            __func__,
                            node->getCID().toString().value() );
        }

        for ( auto &topic : topics )
        {
            logger_->info( "Topics {{ name=\"{}\" }}", topic );
            node->addDestination( topic );
        }
        for ( const auto &[head, topic] : aHeads )
        {
            auto cidByte = head.toBytes();
            if ( cidByte.has_failure() )
            {
                continue;
            }
            ipfs_lite::ipld::IPLDLink link( head, topic, cidByte.value().size() );
            node->addLink( link );
            //Log expensive toString only if trace enabled
            if ( logger_->level() == spdlog::level::trace )
            {
                logger_->trace( "{}: added link {{ cid=\"{}\", name=\"{}\", size={} }}",
                                __func__,
                                link.getCID().toString().value(),
                                link.getName(),
                                link.getSize() );
            }
        }

        return node;
    }

    outcome::result<std::shared_ptr<CrdtDatastore::IPLDNode>> CrdtDatastore::CreateDAGNode(
        const std::shared_ptr<Delta>          &aDelta,
        const std::unordered_set<std::string> &topics )
    {
        BOOST_OUTCOME_TRY( auto head_list, heads_->GetList( topics ) );
        auto [head_map, height] = head_list;

        height = height + 1; // This implies our minimum height is 1
        if ( aDelta->priority() != CrdtSet::ConvergentImmutablePriority )
        {
            aDelta->set_priority( height );
        }

        std::vector<std::pair<CID, std::string>> headsWithTopics;

        // Link EVERY live head as a parent, never a subset: a head is retired
        // only when a new node's links reach it (UpdateCRDTHeads walks the new
        // node's ancestry), so any concurrent head left out of the parent set
        // survives forever — re-broadcast in every announcement, re-fetched by
        // peers, and unreachable from the newest head (its branch syncs only
        // while its own head announcement is not lost). Linking all heads makes
        // each new node a merge point that collapses the head set back to one
        // per topic.
        for ( const auto &[topic_name, cid_set] : head_map )
        {
            for ( const auto &cid : cid_set )
            {
                headsWithTopics.emplace_back( cid, topic_name );
            }
        }

        BOOST_OUTCOME_TRY( auto node, CreateIPLDNode( headsWithTopics, aDelta, topics ) );

        //Log expensive toString only if trace enabled
        if ( logger_->level() == spdlog::level::debug )
        {
            logger_->debug( "{}: Created Node to insert in DAG: {} (instance {})",
                            __func__,
                            node->getCID().toString().value(),
                            reinterpret_cast<uint64_t>( this ) );
        }
        return node;
    }

    outcome::result<CID> CrdtDatastore::AddDAGNode( const std::shared_ptr<CrdtDatastore::IPLDNode> &node )
    {
        if ( closeStarted_ )
        {
            logger_->warn( "{}: datastore is closing, refusing AddDAGNode", __func__ );
            return outcome::failure( Error::NODE_CREATION );
        }

        RootCIDJob rootJob{ nullptr, node, true };

        {
            MarkJobPending( node->getCID() );
            std::unique_lock lock( dagWorkerMutex_ );
            selfCreatedJobList_.push( rootJob ); // Use high-priority self-created queue
            if ( logger_->level() == spdlog::level::trace )
            {
                logger_->trace(
                    "AddDAGNode: Added SELF-CREATED job for CID {}, self-queue size: {}, external-queue size: {}",
                    node->getCID().toString().value(),
                    selfCreatedJobList_.size(),
                    rootCIDJobList_.size() );
            }
        }

        // Notify all workers to ensure immediate processing
        dagWorkerCv_.notify_all();

        return WaitForJob( node->getCID() );
    }

    outcome::result<CID> CrdtDatastore::WaitForJob( const CID &cid )
    {
        auto cid_string_result = cid.toString();
        logger_->debug( "WaitForJob: Starting to wait for CID {} completion", cid_string_result.value() );

        // Root jobs are processed one at a time, so a worker waiting on a job it
        // (or a sibling) must process would wait forever. Fail instead of hanging.
        if ( IsCurrentThreadInternalWorker() )
        {
            logger_->error( "WaitForJob: called from CRDT worker thread for CID {}; refusing to self-deadlock",
                            cid_string_result.value() );
            std::lock_guard lock( dagWorkerMutex_ );
            pending_jobs_.erase( cid );
            return outcome::failure( Error::NODE_CREATION );
        }

        auto timeout_duration = std::chrono::minutes( 20 );
        auto start_time       = std::chrono::steady_clock::now();
        auto deadline         = start_time + timeout_duration;
        auto next_log_time    = start_time + std::chrono::seconds( 30 );

        std::unique_lock lock( dagWorkerMutex_ );
        while ( std::chrono::steady_clock::now() < deadline )
        {
            if ( closeStarted_ )
            {
                pending_jobs_.erase( cid );
                logger_->warn( "WaitForJob: Aborting wait for CID {} due to datastore shutdown",
                               cid_string_result.value() );
                return outcome::failure( Error::NODE_CREATION );
            }

            auto it = pending_jobs_.find( cid );
            if ( it != pending_jobs_.end() )
            {
                if ( it->second == JobStatus::COMPLETED )
                {
                    pending_jobs_.erase( it );
                    logger_->debug( "WaitForJob: CID {} completed successfully", cid_string_result.value() );
                    return cid;
                }
                if ( it->second == JobStatus::FAILED )
                {
                    pending_jobs_.erase( it );
                    logger_->error( "WaitForJob: CID {} processing failed", cid_string_result.value() );
                    return outcome::failure( Error::NODE_CREATION );
                }
                if ( it->second == JobStatus::GIVEN_UP )
                {
                    // CR-03: GIVEN_UP is terminal - return the failure NOW,
                    // never fall through to the wait (the predicate below
                    // returns true for ANY non-PENDING status, so an unhandled
                    // terminal busy-spins holding dagWorkerMutex_ until the
                    // 20-minute deadline, starving every worker and every
                    // mutex-taking snapshot read). The entry is deliberately
                    // NOT erased: the given-up state stays queryable for
                    // health observers (GetSyncHealth's given_up count) until
                    // a rebroadcast restart or a later MarkJobPending
                    // overwrites it.
                    logger_->warn(
                        "WaitForJob: CID {} given up after max retries - local retries ended, "
                        "rebroadcast remains the backstop",
                        cid_string_result.value() );
                    return outcome::failure( Error::NODE_CREATION );
                }
            }
            else
            {
                logger_->error( "WaitForJob: CID {} not found in pending jobs", cid_string_result.value() );
                return outcome::failure( Error::NODE_CREATION );
            }

            auto current_time = std::chrono::steady_clock::now();

            // Log progress every 30 seconds
            if ( current_time >= next_log_time )
            {
                auto elapsed_seconds = std::chrono::duration_cast<std::chrono::seconds>( current_time - start_time )
                                           .count();
                logger_->info( "WaitForJob: Still waiting for CID {} (elapsed: {}s)",
                               cid_string_result.value(),
                               elapsed_seconds );
                next_log_time = current_time + std::chrono::seconds( 30 );
                continue;
            }

            // The predicate/handler pair is exhaustive over JobStatus:
            // PENDING waits here; every other status (COMPLETED, FAILED,
            // GIVEN_UP) has an explicit handler in the loop body above, so
            // no terminal status can reach this wait and spin unhandled.
            const auto wait_until = next_log_time < deadline ? next_log_time : deadline;
            dagWorkerCv_.wait_until( lock,
                                     wait_until,
                                     [&]
                                     {
                                         if ( closeStarted_ )
                                         {
                                             return true;
                                         }
                                         const auto it = pending_jobs_.find( cid );
                                         return it == pending_jobs_.end() || it->second != JobStatus::PENDING;
                                     } );
        }

        // Timeout reached
        logger_->error( "WaitForJob: Timeout (20 minutes) waiting for CID {} - size of the rootCIDJobList_: {}",
                        cid_string_result.value(),
                        rootCIDJobList_.size() );
        // Clean up the pending job
        pending_jobs_.erase( cid );
        return outcome::failure( Error::NODE_CREATION );
    }

    void CrdtDatastore::MarkJobPending( const CID &cid )
    {
        std::lock_guard lock( dagWorkerMutex_ );
        auto            it = pending_jobs_.find( cid );
        if ( it == pending_jobs_.end() || it->second != JobStatus::COMPLETED )
        {
            pending_jobs_[cid] = JobStatus::PENDING;
        }
    }

    void CrdtDatastore::MarkJobFailed( const CID &cid, std::error_code reason )
    {
        {
            std::lock_guard lock( dagWorkerMutex_ );
            // Only external root jobs reach MarkJobFailed (HandleRootCIDBlock).
            MarkJobFailedLocked( cid, /*schedule_retry=*/true, reason );
        }
        dagWorkerCv_.notify_all();
    }

    void CrdtDatastore::MarkJobFailedLocked( const CID &cid, bool schedule_retry, std::error_code reason )
    {
        pending_jobs_[cid] = JobStatus::FAILED;
        // FailureRecord (OBS-02): the job-level reason is RETAINED per CID.
        // A repeated failure updates the record in place - attempts
        // incremented, last_failure refreshed, first_failure preserved on
        // the first write. A caller without a concrete reason (mid-
        // processing failures) keeps the previously captured reason rather
        // than clobbering it with an empty error code.
        auto &record        = failure_records_[cid];
        record.last_failure = std::chrono::steady_clock::now();
        if ( record.attempts == 0 )
        {
            record.first_failure = record.last_failure;
        }
        ++record.attempts;
        if ( reason )
        {
            record.error = reason;
        }
        if ( schedule_retry )
        {
            ScheduleFailedRootRetryLocked( cid );
        }
    }

    void CrdtDatastore::ScheduleFailedRootRetryLocked( const CID &cid )
    {
        auto &entry = failedRootRetries_[cid];
        ++entry.attempts;
        if ( entry.attempts > MAX_FAILED_ROOT_RETRIES )
        {
            // Give up locally; the sender's periodic rebroadcast remains as backstop.
            failedRootRetries_.erase( cid );
            // OBS-02: the give-up is an EXPLICIT terminal state distinguishable
            // from still-retrying FAILED, plus a monotonic counter for the
            // aggregate health surface - "given up, waiting for rebroadcast"
            // is queryable without log forensics.
            pending_jobs_[cid] = JobStatus::GIVEN_UP;
            given_up_count_.fetch_add( 1, std::memory_order_relaxed );
            logger_->warn( "ScheduleFailedRootRetry: giving up local retries for CID {}", cid.toString().value() );
            // CR-03: the give-up transition itself wakes its waiters. Every
            // path to GIVEN_UP (the MarkJobFailed walk, RetryDueFailedRoots,
            // and the ScheduleFailedRootRetryForTest seam) runs under
            // dagWorkerMutex_, and MarkJobFailed's outer notify is bypassed by
            // direct ScheduleFailedRootRetryLocked callers - without this
            // notify, a blocked WaitForJob waiter sleeps to the 30 s progress
            // tick and then spins holding the mutex to the 20-minute deadline.
            // Notifying under the lock is legal: the woken waiter re-acquires
            // on the unlock.
            dagWorkerCv_.notify_all();
        }
        else
        {
            // attempts <= 8, so the shift cannot overflow.
            entry.next_attempt = std::chrono::steady_clock::now() +
                                 std::min( FAILED_ROOT_RETRY_BASE_DELAY * ( 1U << ( entry.attempts - 1 ) ),
                                           FAILED_ROOT_RETRY_MAX_DELAY );
        }
        failedRootRetryCount_.store( failedRootRetries_.size(), std::memory_order_relaxed );
    }

    void CrdtDatastore::ClearFailedRootRetryLocked( const CID &cid )
    {
        failedRootRetries_.erase( cid );
        failedRootRetryCount_.store( failedRootRetries_.size(), std::memory_order_relaxed );
    }

    void CrdtDatastore::RetryDueFailedRoots()
    {
        if ( failedRootRetryCount_.load( std::memory_order_relaxed ) == 0 )
        {
            return;
        }

        std::vector<CID> due;
        {
            std::lock_guard lock( dagWorkerMutex_ );
            const auto      now = std::chrono::steady_clock::now();
            due.reserve( failedRootRetries_.size() );
            for ( auto &[cid, entry] : failedRootRetries_ )
            {
                if ( entry.next_attempt <= now )
                {
                    due.push_back( cid );
                    // Re-armed rather than parked: the retried job's failure reschedules
                    // and its success erases the entry, so this only fires again if the
                    // enqueue below was lost to a race.
                    entry.next_attempt = now + FAILED_ROOT_RETRY_MAX_DELAY;
                }
            }
        }

        for ( const auto &cid : due )
        {
            // SC-5 retry guard: the never-erased seal marker may have appeared
            // since this root failed (processed through another root's walk,
            // since pruned). Terminal BEFORE the fetch-attempt counter site:
            // evidence first, never a doomed fetch on unknown state.
            auto resolved_result = dagSyncer_->isResolved( cid );
            if ( resolved_result.has_failure() )
            {
                logger_->error( "RetryDueFailedRoots: error checking resolved state for CID {}",
                                cid.toString().value() );
                continue;
            }
            if ( resolved_result.value() )
            {
                logger_->info( "RetryDueFailedRoots: pruned/resolved root {} terminal, skipping",
                               cid.toString().value() );
                std::lock_guard lock( dagWorkerMutex_ );
                ClearFailedRootRetryLocked( cid );
                continue;
            }
            // EnqueueRootCID flips a FAILED pending_jobs_ entry back to PENDING itself.
            (void) dagSyncer_->DeleteCIDBlock( cid );
            if ( EnqueueRootCID( cid ) )
            {
                logger_->info( "RetryDueFailedRoots: retrying root CID {}", cid.toString().value() );
                dagWorkerCv_.notify_one();
            }
        }
    }

    void CrdtDatastore::ScheduleStalledDeltaRetryLocked( const CID &cid )
    {
        auto &entry = stalledDeltas_[cid];
        ++entry.attempts;
        if ( entry.attempts > MAX_FAILED_ROOT_RETRIES )
        {
            stalledDeltas_.erase( cid );
            logger_->warn( "{}: giving up on stalled delta {}", __func__, cid.toString().value() );
        }
        else
        {
            // attempts <= 8, so the shift cannot overflow.
            entry.next_attempt = std::chrono::steady_clock::now() +
                                 std::min( FAILED_ROOT_RETRY_BASE_DELAY * ( 1U << ( entry.attempts - 1 ) ),
                                           FAILED_ROOT_RETRY_MAX_DELAY );
        }
        stalledDeltaRetryCount_.store( stalledDeltas_.size(), std::memory_order_relaxed );
    }

    void CrdtDatastore::RetryStalledDeltas()
    {
        if ( stalledDeltaRetryCount_.load( std::memory_order_relaxed ) == 0 )
        {
            return;
        }

        std::vector<CID> due;
        {
            std::lock_guard lock( dagWorkerMutex_ );
            const auto      now = std::chrono::steady_clock::now();
            due.reserve( stalledDeltas_.size() );
            for ( auto &[cid, entry] : stalledDeltas_ )
            {
                if ( entry.next_attempt <= now )
                {
                    due.push_back( cid );
                    // Re-armed rather than parked, so a lost pass cannot strand the entry.
                    entry.next_attempt = now + FAILED_ROOT_RETRY_MAX_DELAY;
                }
            }
        }

        for ( const auto &cid : due )
        {
            // The node is already in the DAG: only the element the filter stripped is
            // missing from the set, so re-filter and re-merge it in place. Re-walking
            // it as a root would instead record an interior node as a head.
            auto node = dagSyncer_->GetNodeWithoutRequest( cid );
            if ( node.has_failure() || node.value() == nullptr )
            {
                std::lock_guard lock( dagWorkerMutex_ );
                ScheduleStalledDeltaRetryLocked( cid );
                continue;
            }

            auto filtered = GetDeltaFromNode( *node.value(), false );
            if ( filtered.has_failure() )
            {
                std::lock_guard lock( dagWorkerMutex_ );
                ScheduleStalledDeltaRetryLocked( cid );
                continue;
            }

            auto merge_result = MergeDataFromDelta( cid, filtered.value().delta );
            if ( merge_result.has_failure() || filtered.value().dependency_stalled )
            {
                std::lock_guard lock( dagWorkerMutex_ );
                ScheduleStalledDeltaRetryLocked( cid );
                continue;
            }

            logger_->info( "{}: stalled delta {} applied after its dependency synced",
                           __func__,
                           cid.toString().value() );
            std::lock_guard lock( dagWorkerMutex_ );
            stalledDeltas_.erase( cid );
            stalledDeltaRetryCount_.store( stalledDeltas_.size(), std::memory_order_relaxed );
        }
    }

    outcome::result<CrdtDatastore::JobStatus> CrdtDatastore::GetJobStatus( const CID &cid )
    {
        auto has_block = dagSyncer_->HasBlock( cid );
        if ( has_block.has_value() && has_block.value() )
        {
            return JobStatus::COMPLETED;
        }

        std::lock_guard lock( dagWorkerMutex_ );
        auto            it = pending_jobs_.find( cid );
        if ( it != pending_jobs_.end() )
        {
            return it->second;
        }
        return outcome::failure( boost::system::error_code{} );
    }

    CrdtDatastore::SyncHealth CrdtDatastore::GetSyncHealth()
    {
        // The GetJobStatus snapshot shape (OBS-02): aggregate counts computed
        // under dagWorkerMutex_ (job states from pending_jobs_, retrying from
        // failedRootRetries_, failure records copied by value); the
        // dagsyncer-sourced fields read through the same typed cast the
        // worker-loop gate uses - a null cast (non-Graphsync DAGSyncer)
        // leaves them at their zeroed/empty defaults rather than erroring.
        // No dialing, no mutation, no expiry-checking reads (P13).
        SyncHealth health;
        {
            std::lock_guard lock( dagWorkerMutex_ );
            for ( const auto &[job_cid, status] : pending_jobs_ )
            {
                switch ( status )
                {
                    case JobStatus::PENDING:
                        ++health.pending;
                        break;
                    case JobStatus::COMPLETED:
                        ++health.completed;
                        break;
                    case JobStatus::FAILED:
                        ++health.failed;
                        break;
                    case JobStatus::GIVEN_UP:
                        ++health.given_up;
                        break;
                }
            }
            health.retrying        = failedRootRetries_.size();
            health.failure_records = failure_records_;
        }
        health.given_up_total = given_up_count_.load( std::memory_order_relaxed );
        health.rollup_count   = rollup_count_.load( std::memory_order_relaxed );
        if ( auto graphsync_syncer = std::dynamic_pointer_cast<GraphsyncDAGSyncer>( dagSyncer_ ) )
        {
            health.skip_counters = graphsync_syncer->GetSkipCounters();
            health.peer_stats    = graphsync_syncer->GetPeerStatsSnapshot();
        }
        return health;
    }

    outcome::result<void> CrdtDatastore::PrintDAG()
    {
        auto getListResult = heads_->GetList();
        if ( getListResult.has_failure() )
        {
            return outcome::failure( getListResult.error() );
        }
        auto [head_map, height] = getListResult.value();

        std::vector<CID> set;
        for ( const auto &[topic_name, cid_set] : head_map )
        {
            for ( const auto &cid : cid_set )
            {
                auto printResult = PrintDAGRec( cid, 0, set );
                if ( printResult.has_failure() )
                {
                    return outcome::failure( printResult.error() );
                }
            }
        }
        return outcome::success();
    }

    outcome::result<void> CrdtDatastore::PrintDAGRec( const CID &aCID, uint64_t aDepth, std::vector<CID> &aSet )
    {
        std::ostringstream line;
        for ( uint64_t i = 0; i < aDepth; ++i )
        {
            line << " ";
        }

        // add a Cid to the set only if it is
        // not in it already.
        if ( std::find( aSet.begin(), aSet.end(), aCID ) != aSet.end() )
        {
            line << "...";
            std::cout << line.str() << std::endl;
            return outcome::success();
        }
        aSet.push_back( aCID );

        auto getNodeResult = dagSyncer_->GetNodeWithoutRequest( aCID );

        if ( getNodeResult.has_failure() )
        {
            return outcome::failure( getNodeResult.error() );
        }
        auto node = getNodeResult.value();

        auto delta      = std::make_shared<Delta>();
        auto nodeBuffer = node->content();
        if ( !delta->ParseFromArray( nodeBuffer.data(), nodeBuffer.size() ) )
        {
            logger_->error( "PrintDAGRec: failed to parse delta from node" );
            return outcome::failure( boost::system::error_code{} );
        }

        std::string strCID = node->getCID().toString().value();
        strCID             = strCID.substr( strCID.size() - 4 );
        line << " - " << delta->priority() << " | " << strCID << ": ";
        line << "Add: {";
        for ( const auto &elem : delta->elements() )
        {
            line << elem.key() << ":" << elem.value() << ",";
        }
        line << "}. Rmv: {";
        for ( const auto &tomb : delta->tombstones() )
        {
            line << tomb.key() << ",";
        }
        line << "}. Links: {";
        for ( const auto &link : node->getLinks() )
        {
            auto strCid = link.get().getCID().toString().value();
            strCid      = strCid.substr( strCid.size() - 4 );
            line << strCid << ",";
        }
        line << "}:";
        std::cout << line.str() << std::endl;

        for ( const auto &link : node->getLinks() )
        {
            BOOST_OUTCOME_TRY( PrintDAGRec( link.get().getCID(), aDepth + 1, aSet ) );
        }

        return outcome::success();
    }

    outcome::result<void> CrdtDatastore::Sync( const HierarchicalKey &aKey )
    {
        // This is a quick write-up of the internals from the time when
        // I was thinking many underlying datastore entries are affected when
        // an add operation happens:
        //
        // When a key is added:
        // - a new delta is made
        // - Delta is marshalled and a DAG-node is created with the bytes,
        //   pointing to previous heads. DAG-node is added to DAGService.
        // - Heads are replaced with new CID.
        // - New CID is broadcasted to everyone
        // - The new CID is processed (up until now the delta had not
        //   taken effect). Implementation detail: it is processed before
        //   broadcast actually.
        // - processNode() starts processing that branch from that CID
        // - it calls set.Merge()
        // - that calls putElems() and putTombs()
        // - that may make a batch for all the elems which is later committed
        // - each element has a datastore entry /setNamespace/elemsNamespace/<key>/<block_id>
        // - each tomb has a datastore entry /setNamespace/tombsNamespace/<key>/<block_id>
        // - each value has a datastore entry /setNamespace/keysNamespace/<key>/valueSuffix
        // - each value has an additional priority entry /setNamespace/keysNamespace/<key>/prioritySuffix
        // - the last two are only written if the added entry has more priority than any the existing
        // - For a value to not be lost, those entries should be fully synced.
        // - In order to check if a value is in the set:
        //   - List all elements on /setNamespace/elemsNamespace/<key> (will return several block_ids)
        //   - If we find an element which is not tombstoned, then value is in the set
        // - In order to retrieve an element's value:
        //   - Check that it is in the set
        //   - Read the value entry from the /setNamespace/keysNamespace/<key>/valueSuffix path

        // Be safe and just sync everything in our namespace
        if ( aKey.GetKey() == "/" )
        {
            return Sync( namespaceKey_ );
        }

        // attempt to be intelligent and sync only all heads and the
        // set entries related to the given prefix.
        std::vector<HierarchicalKey> keysToSync;
        keysToSync.push_back( set_->ElemsPrefix( aKey.GetKey() ) );
        keysToSync.push_back( set_->TombsPrefix( aKey.GetKey() ) );
        keysToSync.push_back( set_->KeysKey( aKey.GetKey() ) ); // covers values and priorities
        keysToSync.push_back( heads_->GetNamespaceKey() );
        return SyncDatastore( keysToSync );
    }

    outcome::result<void> CrdtDatastore::SyncDatastore( const std::vector<HierarchicalKey> &aKeyList )
    {
        // Call the crdt set sync. We don't need to
        // Because a store is shared with SET. Only
        return set_->DataStoreSync( aKeyList );
    }

    outcome::result<std::shared_ptr<CrdtDatastore::Delta>> CrdtDatastore::CreateDeltaToAdd( const std::string &key,
                                                                                            const std::string &value )
    {
        return CrdtSet::CreateDeltaToAdd( key, value );
    }

    outcome::result<std::shared_ptr<CrdtDatastore::Delta>> CrdtDatastore::CreateDeltaToRemove(
        const std::string &key ) const
    {
        return set_->CreateDeltaToRemove( key );
    }

    void CrdtDatastore::PrintDataStore()
    {
        set_->PrintDataStore();
    }

    bool CrdtDatastore::RegisterElementFilter( const std::string &pattern, CRDTElementFilterCallback filter )
    {
        return crdt_filter_.RegisterElementFilter( pattern, std::move( filter ) );
    }

    bool CrdtDatastore::RegisterNewElementCallback( const std::string &pattern, CRDTNewElementCallback callback )
    {
        return crdt_cb_manager_.RegisterNewDataCallback( pattern, std::move( callback ) );
    }

    bool CrdtDatastore::RegisterDeletedElementCallback( const std::string         &pattern,
                                                        CRDTDeletedElementCallback callback )
    {
        return crdt_cb_manager_.RegisterDeletedDataCallback( pattern, std::move( callback ) );
    }

    void CrdtDatastore::UnregisterElementFilter( const std::string &pattern )
    {
        crdt_filter_.UnregisterElementFilter( pattern );
    }

    void CrdtDatastore::UnregisterNewElementCallback( const std::string &pattern )
    {
        crdt_cb_manager_.UnregisterNewDataCallback( pattern );
    }

    void CrdtDatastore::UnregisterDeletedElementCallback( const std::string &pattern )
    {
        crdt_cb_manager_.UnregisterDeletedDataCallback( pattern );
    }

    void CrdtDatastore::PutElementsCallback( const std::string &key, const Buffer &value, const std::string &cid )
    {
        crdt_cb_manager_.PutDataCallback( key, value, cid );
    }

    void CrdtDatastore::DeleteElementsCallback( const std::string &key, const std::string &cid )
    {
        crdt_cb_manager_.DeleteDataCallback( key, cid );
    }

    std::shared_ptr<CRDTWorkJournal> CrdtDatastore::GetWorkJournal() const
    {
        return work_journal_;
    }

    void CrdtDatastore::UpdateCRDTHeads( const CID &rootCID, uint64_t rootPriority, bool add_topics_to_broadcast )
    {
        std::lock_guard<std::mutex> lock( pendingHeadsMutex_ );
        auto                        it = pendingHeadsByRootCID_.find( rootCID );
        if ( it == pendingHeadsByRootCID_.end() )
        {
            logger_->error( "{}: Error, untracked head {}", __func__, rootCID.toString().value() );
            return;
        }
        std::set<std::string> updated_topics;
        for ( const auto &[cid, topic] : it->second )
        {
            if ( cid == rootCID )
            {
                auto resolve_result = dagSyncer_->markResolved( cid );
                if ( resolve_result.has_failure() )
                {
                    if ( logger_->level() <= spdlog::level::err )
                    {
                        logger_->error( "{}: error marking Root CID {} as resolved", __func__, cid.toString().value() );
                    }
                }
                auto add_result = heads_->Add( rootCID, rootPriority, topic );
                if ( add_result.has_failure() )
                {
                    if ( logger_->level() <= spdlog::level::err )
                    {
                        logger_->error( "{}: error adding head {}", __func__, rootCID.toString().value() );
                    }
                }
                updated_topics.insert( topic );
                if ( logger_->level() <= spdlog::level::debug )
                {
                    logger_->debug( "{}: Marking Head CID {} as resolved", __func__, rootCID.toString().value() );
                }
            }
            else
            {
                auto is_resolved_result = dagSyncer_->isResolved( cid );
                if ( is_resolved_result.has_failure() )
                {
                    if ( logger_->level() <= spdlog::level::err )
                    {
                        logger_->error( "{}: error checking if CID {} IS resolved", __func__, cid.toString().value() );
                    }
                    continue;
                }
                if ( !is_resolved_result.value() )
                {
                    //Log expensive toString only if trace enabled
                    if ( logger_->level() == spdlog::level::trace )
                    {
                        logger_->trace( "{}: Previous Head {} not resolved before replacement with {}",
                                        __func__,
                                        cid.toString().value(),
                                        rootCID.toString().value() );
                    }
                    auto resolve_result = dagSyncer_->markResolved( cid );
                    if ( resolve_result.has_failure() && logger_->level() <= spdlog::level::err )
                    {
                        logger_->error( "{}: error marking old Head CID {} as resolved",
                                        __func__,
                                        cid.toString().value() );
                    }
                }
                auto resolve_result = dagSyncer_->markResolved( rootCID );
                if ( resolve_result.has_failure() && logger_->level() <= spdlog::level::err )
                {
                    logger_->error( "{}: error marking new Head CID {} as resolved", __func__, cid.toString().value() );
                }
                auto replace_result = heads_->Replace( cid, rootCID, rootPriority, topic );
                if ( replace_result.has_failure() && logger_->level() <= spdlog::level::err )
                {
                    logger_->error( "{}: error replacing head {} with {}",
                                    __func__,
                                    cid.toString().value(),
                                    rootCID.toString().value() );
                }
                updated_topics.insert( topic );
            }
        }
        if ( add_topics_to_broadcast )
        {
            std::lock_guard<std::mutex> lock( rebroadcastMutex_ );
            pendingBroadcastTopics_.insert( updated_topics.begin(), updated_topics.end() );
        }

        rebroadcastCv_.notify_one();
    }

    bool CrdtDatastore::IsRootCIDPendingOrActive( const CID &cid )
    {
        std::lock_guard lk( dagWorkerMutex_ );
        return IsRootCIDPendingOrActiveLocked( cid );
    }

    bool CrdtDatastore::IsRootCIDPendingOrActiveLocked( const CID &cid ) const
    {
        if ( activeRootCID_.has_value() && activeRootCID_.value() == cid )
        {
            return true;
        }

        auto queue_copy = pendingRootQueue_;
        while ( !queue_copy.empty() )
        {
            if ( queue_copy.front() == cid )
            {
                return true;
            }
            queue_copy.pop();
        }

        return false;
    }

    /// Test-only fetch-attempt counter (SC-3); declared in the header beside
    /// its accessors. Relaxed ordering suffices: tests only read deltas.
    std::atomic<uint64_t> CrdtDatastore::root_fetch_attempts_for_test_{ 0 };

    bool CrdtDatastore::EnqueueRootCID( const CID &cid )
    {
        std::unique_lock lk( dagWorkerMutex_ );
        if ( IsRootCIDPendingOrActiveLocked( cid ) )
        {
            return false;
        }

        pendingRootQueue_.push( cid );
        auto it = pending_jobs_.find( cid );
        if ( it == pending_jobs_.end() || it->second != JobStatus::COMPLETED )
        {
            pending_jobs_[cid] = JobStatus::PENDING;
        }
        // Test-only observable (SC-3): count only fetch attempts that actually
        // reached the pending root queue (this return-true branch).
        root_fetch_attempts_for_test_.fetch_add( 1, std::memory_order_relaxed );
        return true;
    }

    uint64_t CrdtDatastore::GetRootFetchAttemptsForTest()
    {
        return root_fetch_attempts_for_test_.load( std::memory_order_relaxed );
    }

    void CrdtDatastore::ResetRootFetchAttemptsForTest()
    {
        root_fetch_attempts_for_test_.store( 0, std::memory_order_relaxed );
    }

    void CrdtDatastore::ScheduleFailedRootRetryForTest( CrdtDatastore &datastore, const CID &cid )
    {
        std::lock_guard lock( datastore.dagWorkerMutex_ );
        datastore.ScheduleFailedRootRetryLocked( cid );
    }

    void CrdtDatastore::ScheduleStalledDeltaRetryForTest( CrdtDatastore &datastore, const CID &cid )
    {
        std::lock_guard lock( datastore.dagWorkerMutex_ );
        datastore.ScheduleStalledDeltaRetryLocked( cid );
    }

    size_t CrdtDatastore::GetFailedRootRetryCountForTest() const
    {
        return failedRootRetryCount_.load( std::memory_order_relaxed );
    }

    size_t CrdtDatastore::GetStalledDeltaRetryCountForTest() const
    {
        return stalledDeltaRetryCount_.load( std::memory_order_relaxed );
    }

    outcome::result<CrdtHeads::CRDTListResult> CrdtDatastore::GetHeadList()
    {
        return heads_->GetList();
    }

    outcome::result<uint64_t> CrdtDatastore::GetPriority( const std::string &aKey ) const
    {
        return set_->GetPriority( aKey );
    }

    outcome::result<void> CrdtDatastore::RemoveHead( const CID &aCid, const std::string &topic )
    {
        return heads_->Remove( aCid, topic );
    }

    outcome::result<uint64_t> CrdtDatastore::GetHeadHeight( const CID &aCid, const std::string &topic )
    {
        return heads_->GetHeadHeight( aCid, topic );
    }

    outcome::result<void> CrdtDatastore::AddHead( const CID &aCid, const std::string &topic, uint64_t priority )
    {
        return heads_->Add( aCid, priority, topic );
    }

    void CrdtDatastore::AddTopicName( std::string topic )
    {
        if ( topic == "SuperGNUSNode.TestNet.FullNode" )
        {
            has_full_node_topic_ = true;
        }
        std::lock_guard lock( topicNamesMutex_ );
        topicNames_.emplace( std::move( topic ) );
    }

    std::unordered_set<std::string> CrdtDatastore::GetTopicNames() const
    {
        std::lock_guard lock( topicNamesMutex_ );
        return topicNames_;
    }

    outcome::result<std::vector<std::pair<std::string, base::Buffer>>> CrdtDatastore::GetLocalDeltaKeyValues(
        const std::string &cid_string )
    {
        BOOST_OUTCOME_TRY( auto cid, CID::fromString( cid_string ) );

        BOOST_OUTCOME_TRY( auto node, dagSyncer_->GetNodeWithoutRequest( cid ) );

        //TODO - Check if filtering is needed here. Currently not filtering.
        BOOST_OUTCOME_TRY( auto filtered, GetDeltaFromNode( *node, true ) );
        const auto &delta = filtered.delta;

        //TODO - Maybe check tombstones, right now just grabbing elements.
        std::vector elements( delta.elements().begin(), delta.elements().end() );

        std::vector<std::pair<std::string, base::Buffer>> result;
        for ( const auto &elem : elements )
        {
            Buffer valueBuffer;
            valueBuffer.put( elem.value() );
            result.emplace_back( elem.key(), valueBuffer );
        }
        return result;
    }

    outcome::result<std::vector<std::string>> CrdtDatastore::GetLocalDeltaKeys( const std::string &cid_string )
    {
        BOOST_OUTCOME_TRY( auto cid, CID::fromString( cid_string ) );

        BOOST_OUTCOME_TRY( auto node, dagSyncer_->GetNodeWithoutRequest( cid ) );

        BOOST_OUTCOME_TRY( auto filtered, GetDeltaFromNode( *node, true ) );
        const auto &delta = filtered.delta;

        std::vector<std::string> keys;
        keys.reserve( delta.elements().size() + delta.tombstones().size() );
        for ( const auto &element : delta.elements() )
        {
            keys.emplace_back( element.key() );
        }
        for ( const auto &tombstone : delta.tombstones() )
        {
            keys.emplace_back( tombstone.key() );
        }
        return keys;
    }
}
