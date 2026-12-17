#include "crdt/graphsync_dagsyncer.hpp"
#include "outcome/outcome.hpp"

#include <ipfs_lite/ipld/impl/ipld_node_impl.hpp>
#include <memory>
#include <utility>
#include <thread>
#include <deque>
#include <condition_variable>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace
{
    std::mutex              g_request_wait_mutex;
    std::condition_variable g_request_wait_cv;
    // Longer than graphsync's own 3-minute activity sweep is pointless; shorter
    // keeps a single dead peer from stalling replication for minutes.
    constexpr auto kInProgressRequestTimeout = std::chrono::seconds( 120 );
    // Hard wall-clock budget for one getNode across ALL route peers. getNode runs
    // synchronously on the (single) CRDT DAG worker via FetchNodes, so a CID whose
    // peers never deliver would otherwise pin every CRDT operation - consensus
    // publishes, registrations, certificates - for kInProgressRequestTimeout per
    // peer (120s x N). Expiring here fails the fetch; the datastore's failed-root
    // retry ladder reschedules it with backoff while the worker keeps serving.
    constexpr auto kTotalFetchTimeout = std::chrono::seconds( 20 );

    /// Decayed reliability score over ONE consistent stats entry and a
    /// FIXED now (the CR-04 single-snapshot core, shared by
    /// GraphsyncDAGSyncer::ReliabilityScore and the getNode route sort so
    /// the score semantics stay single-sourced): neutral-mid 0.5 for no
    /// entry or all-zero counters, 0.0 failures-only, 1.0 serves-only,
    /// else S'/(S'+F') over lazily decayed counters. The horizon and decay
    /// floor arrive as parameters because the class constants are private
    /// (a file-local helper is not a friend); every caller passes the same
    /// class constants it reads, so the values stay single-sourced.
    double decayedReliabilityScore(
        const boost::optional<sgns::crdt::GraphsyncDAGSyncer::PeerReliabilityStats> &entry,
        std::chrono::steady_clock::time_point                                        now,
        std::chrono::duration<double>                                                horizon,
        double                                                                       decay_floor )
    {
        if ( !entry )
        {
            // Neutral-mid: a peer with no history is unknown, not bad.
            return 0.5;
        }

        // Lazy per-class decay (D-06): a counter's effective weight is its
        // raw value times decay_floor^(elapsed/horizon) - fresh evidence
        // weighs fully, horizon-old evidence ~1%. The serve and failure
        // classes age on SEPARATE recency fields, so a serve never
        // competes with a failure for one timestamp.
        const auto decayedWeight = [&now, &horizon, decay_floor](
            uint64_t                                         raw_count,
            const std::chrono::steady_clock::time_point     &last_event )
        {
            if ( raw_count == 0 )
            {
                return 0.0;
            }
            const std::chrono::duration<double> elapsed = now - last_event;
            // Steady clocks are monotonic; the clamp keeps a misfed clock
            // from AMPLIFYING history through a negative exponent.
            const double ratio = std::max( 0.0, elapsed.count() / horizon.count() );
            return static_cast<double>( raw_count ) * std::pow( decay_floor, ratio );
        };

        const double decayed_serves   = decayedWeight( entry->blocks_served, entry->last_serve );
        const double decayed_failures = decayedWeight( entry->dial_failures, entry->last_dial_failure );

        const double total = decayed_serves + decayed_failures;
        if ( total <= 0.0 )
        {
            // All-zero counters: neutral-mid, same as no history.
            return 0.5;
        }
        return decayed_serves / total;
    }

    /// Snapshot-map form of the score: one lookup in an ALREADY-COPIED
    /// PeerStatsSnapshot, then the shared core - the getNode sort's
    /// per-candidate computation (no locks, no clock reads inside; the
    /// CR-04 one-consistent-snapshot ordering).
    double decayedScoreFromSnapshot( const sgns::crdt::GraphsyncDAGSyncer::PeerStatsSnapshot &snapshot,
                                     sgns::crdt::GraphsyncDAGSyncer::PeerKey                  peer,
                                     std::chrono::steady_clock::time_point                    now,
                                     std::chrono::duration<double>                           horizon,
                                     double                                                   decay_floor )
    {
        boost::optional<sgns::crdt::GraphsyncDAGSyncer::PeerReliabilityStats> entry;
        if ( auto it = snapshot.find( peer ); it != snapshot.end() )
        {
            entry = it->second;
        }
        return decayedReliabilityScore( entry, now, horizon, decay_floor );
    }
}

OUTCOME_CPP_DEFINE_CATEGORY_3( sgns::crdt, GraphsyncDAGSyncer::Error, e )
{
    switch ( e )
    {
        case sgns::crdt::GraphsyncDAGSyncer::Error::CID_NOT_FOUND:
            return "The Requested CID was not found";
        case sgns::crdt::GraphsyncDAGSyncer::Error::ROUTE_NOT_FOUND:
            return "No route to find the CID";
        case sgns::crdt::GraphsyncDAGSyncer::Error::PEER_BLACKLISTED:
            return "The peer who has the CID is blacklisted";
        case sgns::crdt::GraphsyncDAGSyncer::Error::TIMED_OUT:
            return "The request has timed out";
        case sgns::crdt::GraphsyncDAGSyncer::Error::DAGSYNCER_NOT_STARTED:
            return "The Start method was never called, or StopSync was called";
        case sgns::crdt::GraphsyncDAGSyncer::Error::GRAPHSYNC_IS_NULL:
            return "The graphsync member is null";
        case sgns::crdt::GraphsyncDAGSyncer::Error::HOST_IS_NULL:
            return "The host member is null";
        case sgns::crdt::GraphsyncDAGSyncer::Error::IN_FLIGHT_BLOCKED:
            return "A request for this CID is already in flight (the peer was not tried)";
        case sgns::crdt::GraphsyncDAGSyncer::Error::ALL_ROUTES_EXHAUSTED:
            return "All routes to the CID were exhausted (every candidate was skipped or failed)";
    }
    return "Unknown error";
}

namespace sgns::crdt
{
    // Test-only blacklist backoff override (milliseconds); 0 == production formula.
    // Default-initialized to 0 so an unconfigured process keeps production durations.
    std::atomic<uint64_t> GraphsyncDAGSyncer::blacklist_backoff_override_ms_for_test_{ 0 };

    GraphsyncDAGSyncer::GraphsyncDAGSyncer( std::shared_ptr<IpfsDatastore> block_datastore,
                                            std::shared_ptr<Graphsync>     graphsync,
                                            std::shared_ptr<libp2p::Host>  host,
                                            SteadyClockFn                  steadyNow ) :
        block_datastore_( block_datastore ),
        dagService_(
            std::make_shared<ipfs_lite::ipfs::merkledag::MerkleDagServiceImpl>( std::move( block_datastore ) ) ),
        graphsync_( std::move( graphsync ) ),
        host_( std::move( host ) ),
        steady_now_( steadyNow ? steadyNow : [] { return std::chrono::steady_clock::now(); } )
    {
        logger_->debug( "GraphSyncer created {} ", reinterpret_cast<size_t>( this ) );
    }

    GraphsyncDAGSyncer::PeerKey GraphsyncDAGSyncer::RegisterPeer( const PeerId             &peer,
                                                                  std::vector<Multiaddress> address )
    {
        std::lock_guard lock( registry_mutex_ );

        // Check if peer already exists in the registry
        if ( auto it = peer_index_.find( peer ); it != peer_index_.end() )
        {
            // Peer already registered, update addresses
            PeerKey key                = it->second;
            peer_registry_[key].second = address;
            return key;
        }

        // Register new peer
        PeerKey key = peer_registry_.size();
        peer_registry_.emplace_back( peer, address );
        peer_index_.emplace( peer, key );

        logger_->debug( "Registered new peer {} with key {}", peer.toBase58(), key );
        return key;
    }

    outcome::result<GraphsyncDAGSyncer::PeerEntry> GraphsyncDAGSyncer::GetPeerById( PeerKey id ) const
    {
        std::lock_guard lock( registry_mutex_ );

        if ( id >= peer_registry_.size() )
        {
            logger_->error( "No route for the requested PeerID  {}", id );
            return outcome::failure( Error::ROUTE_NOT_FOUND );
        }

        return peer_registry_[id];
    }

    outcome::result<void> GraphsyncDAGSyncer::Listen( const Multiaddress &listen_to )
    {
        logger_->debug( "Starting to listen {} ", reinterpret_cast<size_t>( this ) );

        if ( this->host_ == nullptr )
        {
            return outcome::failure( Error::HOST_IS_NULL );
        }

        BOOST_OUTCOME_TRY( host_->listen( listen_to ) );
        BOOST_OUTCOME_TRY( this->StartSync() );
        host_->start();

        return outcome::success();
    }

    outcome::result<ipfs_lite::ipfs::graphsync::Subscription> GraphsyncDAGSyncer::RequestNode(
        const PeerId                              &peer,
        boost::optional<std::vector<Multiaddress>> address,
        const CID                                 &root_cid,
        uint64_t                                   attribution_generation ) const
    {
        if ( !started_ )
        {
            logger_->error( "DagSyncer not started" );
            return outcome::failure( Error::DAGSYNCER_NOT_STARTED );
        }

        if ( graphsync_ == nullptr )
        {
            logger_->error( "graphsyncer is null" );
            return outcome::failure( Error::GRAPHSYNC_IS_NULL );
        }

        Extension              response_metadata_extension = ipfs_lite::ipfs::graphsync::encodeResponseMetadata( {} );
        std::vector<Extension> extensions{ response_metadata_extension };

        Extension do_not_send_cids_extension = ipfs_lite::ipfs::graphsync::encodeDontSendCids( {} );
        extensions.push_back( do_not_send_cids_extension );

        auto subscription = graphsync_->makeRequest(
            peer,
            std::move( address ),
            root_cid,
            {},
            extensions,
            [weakptr = weak_from_this(), root_cid, attribution_generation](
                const ResponseStatusCode      code,
                const std::vector<Extension> &extensions )
            {
                if ( auto self = weakptr.lock() )
                {
                    self->SetRequestStatus( root_cid, code );
                    self->RequestProgressCallback( code, extensions );
                    // Request-scoped attribution teardown (VEND-02): a
                    // terminal status tears down the entry only when its
                    // generation matches this attempt's arm. Budget-expiry
                    // and fail-fast abort paths never reach here, so an
                    // abandoned (zombie) request keeps its entry and a late
                    // delivery still credits the arming peer (SC#1).
                    // Real-wire-order exception (found by the 01-04 fleet,
                    // 2026-12-14): the vendored CLIENT processes a graphsync
                    // message's responses BEFORE its data and defers block
                    // delivery (peer_context.cpp onReaderEvent), so a
                    // SUCCESS terminal (RS_FULL_CONTENT) notify arrives
                    // BEFORE the block it announces. Tearing down on it
                    // would orphan the arriving block's credit - the
                    // fleet's blocks_served==0 failure mode. Success
                    // terminals keep the entry armed: the block lands
                    // moments later through BlockReceivedCallback (credit +
                    // child routes, ATTR-01/ATTR-03), which tears the entry
                    // down post-credit, and the getNode loop's COMPLETED
                    // branch tears down any survivor after its own
                    // loop-side credit attempt. FAILURE terminals keep the
                    // immediate teardown - no block is coming for a dead
                    // request, and a late unrelated delivery must not
                    // credit the failed peer.
                    if ( isTerminal( code ) && code != ResponseStatusCode::RS_FULL_CONTENT )
                    {
                        self->TeardownAttributionIfGeneration( root_cid, attribution_generation );
                    }
                }
            } );

        logger_->debug( "Requesting Node {} on this {}",
                        root_cid.toString().value(),
                        reinterpret_cast<size_t>( this ) );

        return subscription;
    }

    void GraphsyncDAGSyncer::AddRoute( const CID &cid, const PeerId &peer, std::vector<Multiaddress> address )
    {
        // Register the peer (or get existing key if already registered)
        PeerKey peerKey = RegisterPeer( peer, std::move( address ) );

        // Add the CID route to the routing table
        std::lock_guard lock( routing_mutex_ );
        auto           &routes = routing_[cid];
        if ( std::find( routes.begin(), routes.end(), peerKey ) == routes.end() )
        {
            routes.push_back( peerKey );
        }

        // 03-early-analysis (2026-12-16): announcement redelivery re-invokes
        // AddRoute for already-routed CIDs at ~9 passes/s; the unconditional
        // debug line produced 99.7% of a 6.6 MB/s log firehose. Demoted to
        // trace behind a level guard so no-op re-adds cost nothing at debug.
        if ( logger_->level() <= spdlog::level::trace )
        {
            logger_->trace( "Added route for CID {} to peer {} (key {}, route_count={})",
                            cid.toString().value(),
                            peer.toBase58(),
                            peerKey,
                            routes.size() );
        }
    }

    void GraphsyncDAGSyncer::InheritRoutes( const CID &parent, const CID &child )
    {
        std::lock_guard lock( routing_mutex_ );
        const auto      parent_routes = routing_.find( parent );
        if ( parent_routes == routing_.end() || parent_routes->second.empty() )
        {
            return;
        }

        auto &child_routes = routing_[child];
        for ( const auto peer_key : parent_routes->second )
        {
            if ( std::find( child_routes.begin(), child_routes.end(), peer_key ) == child_routes.end() )
            {
                child_routes.push_back( peer_key );
            }
        }
    }

    outcome::result<void> GraphsyncDAGSyncer::addNode( std::shared_ptr<const ipfs_lite::ipld::IPLDNode> node )
    {
        std::lock_guard lock( dagMutex_ );
        auto            cid = node->getCID();
        auto            ret = dagService_->addNode( std::move( node ) );

        if ( !ret.has_error() )
        {
            logger_->debug( "{}: Added node {} on dagService ", __func__, cid.toString().value() );
            EraseRoute( cid );
        }
        else
        {
            logger_->error( "{}: ERROR Adding node {} on dagService ", __func__, cid.toString().value() );
        }
        return ret;
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GraphsyncDAGSyncer::getNode( const CID &cid ) const
    {
        auto node = GrabCIDBlock( cid );

        if ( !node.has_error() )
        {
            logger_->debug( "Return node for CID {} instance={}",
                            cid.toString().value(),
                            reinterpret_cast<size_t>( this ) );
            return node;
        }

        node = GetNodeFromMerkleDAG( cid );

        if ( !node.has_error() )
        {
            logger_->debug( "Return node for CID {} instance={}",
                            cid.toString().value(),
                            reinterpret_cast<size_t>( this ) );
            return node;
        }

        // OBS-02: distinguish the two no-usable-candidate terminals at the
        // job level. GetRouteKeys fails ONLY when no route entry existed at
        // all (routing_.find miss or an empty list) - keep ROUTE_NOT_FOUND
        // for that case and count it, so "nobody ever advertised this CID"
        // stays distinct from "providers existed but every one was skipped
        // or failed" (the ALL_ROUTES_EXHAUSTED terminal below).
        auto route_keys_result = GetRouteKeys( cid );
        if ( route_keys_result.has_error() )
        {
            RecordNoRoute();
            logger_->error( "Fetch for CID {} failed: no route entry existed (nobody advertised it)",
                            cid.toString().value() );
            return outcome::failure( Error::ROUTE_NOT_FOUND );
        }
        auto route_keys = std::move( route_keys_result.value() );

        // Advisory reliability ordering of the LOCAL copy only; routing_
        // itself keeps arrival order. CR-04: the ordering is computed from
        // ONE consistent snapshot - a single GetPeerStatsSnapshot() copy
        // plus a single steady_now_() read - with each candidate's score
        // built from that snapshot through the file-local helper, and
        // stable_sort running on the retained (PeerKey, score) pairs with
        // a pure value comparator (captures nothing, reads no clock,
        // re-consults no map; the pre-CR-04 comparator re-read the
        // mutable stats table and the injected clock per comparison,
        // violating stable_sort's strict-weak-ordering precondition
        // whenever the io thread's RecordPeerServed landed mid-sort).
        // stable_sort: equal scores keep arrival order (the deterministic
        // tie-break); a peer with no history scores neutral-mid. The skip
        // gates below run AFTER the sort, on the sorted order, and are
        // unchanged - ordering changes which peer the budget reaches
        // first, never whether any peer is reachable (REL-02,
        // advisory-only).
        {
            const auto stats_snapshot = GetPeerStatsSnapshot();
            const auto score_now      = steady_now_();
            std::vector<std::pair<PeerKey, double>> scored_routes;
            scored_routes.reserve( route_keys.size() );
            for ( const auto peer_key : route_keys )
            {
                scored_routes.emplace_back(
                    peer_key,
                    decayedScoreFromSnapshot( stats_snapshot, peer_key, score_now, kStatsIdleHorizon, kStatsDecayFloor ) );
            }
            std::stable_sort( scored_routes.begin(),
                              scored_routes.end(),
                              []( const std::pair<PeerKey, double> &a, const std::pair<PeerKey, double> &b )
                              { return a.second > b.second; } );
            route_keys.clear();
            route_keys.reserve( scored_routes.size() );
            for ( const auto &scored_route : scored_routes )
            {
                route_keys.push_back( scored_route.first );
            }
        }

        const auto fetch_deadline = std::chrono::steady_clock::now() + kTotalFetchTimeout;

        for ( const auto peer_key : route_keys )
        {
            if ( std::chrono::steady_clock::now() >= fetch_deadline )
            {
                RecordBudgetExhausted();
                logger_->error( "Fetch for CID {} abandoned: total budget of {}s exhausted across route peers",
                                cid.toString().value(),
                                std::chrono::duration_cast<std::chrono::seconds>( kTotalFetchTimeout ).count() );
                return outcome::failure( Error::ROUTE_NOT_FOUND );
            }

            BOOST_OUTCOME_TRY( auto peerEntry, GetPeerById( peer_key ) );
            auto &peerID  = peerEntry.first;
            auto &address = peerEntry.second;

            if ( IsOnBlackList( peerID ) )
            {
                RecordSkippedBlacklist();
                logger_->debug( "Skipping blacklisted peer {} for CID {}", peerID.toBase58(), cid.toString().value() );
                continue;
            }

            if ( HasRecentCIDFailure( peerID, cid ) )
            {
                RecordSkippedCidSuppression();
                logger_->debug( "Skipping peer {} for CID {} due to recent CID-specific failure",
                                peerID.toBase58(),
                                cid.toString().value() );
                continue;
            }

            // D-01/D-02 pre-check: the vendored one-in-flight-per-CID guard
            // rejects makeRequest when a request for this CID is already
            // IN_PROGRESS (graphsync_impl.cpp:117-126). Such a rejection means
            // the peer was NOT tried - no dial bookkeeping, no blame, no
            // CID-failure record - so the attempt fails fast with the
            // in-flight-blocked counter (D-03) and the retry ladder owns the
            // re-attempt.
            if ( graphsync_ != nullptr )
            {
                auto in_flight_state = graphsync_->getRequestState( cid );
                if ( in_flight_state.has_value()
                     && in_flight_state.value() == Graphsync::RequestState::IN_PROGRESS )
                {
                    logger_->debug( "Fetch for CID {} blocked by an in-flight request - failing fast without peer blame",
                                    cid.toString().value() );
                    RecordInFlightBlocked();
                    return outcome::failure( Error::IN_FLIGHT_BLOCKED );
                }
            }

            ClearRequestStatus( cid );
            // Arm the per-CID serving-peer attribution (VEND-01): any block
            // delivered for this CID while the request is live credits this
            // peer. Overwrites any stale (zombie) entry with a fresh
            // generation so a stale terminal signal cannot tear it down.
            // TOCTOU residue (documented): if the tracked entry flips terminal
            // between this pre-check and makeRequest, the request is accepted
            // but its first block is treated as unsolicited (stored,
            // uncredited) - self-correcting on the next fetch.
            const auto attribution_generation = ArmAttribution( cid, peer_key );
            RecordPeerDialAttempt( peer_key );
            auto subscription = RequestNode( peerID, address, cid, attribution_generation );
            if ( subscription.has_error() )
            {
                // The request failed synchronously (e.g. the dial was refused
                // outright), which previously returned from getNode via
                // BOOST_OUTCOME_TRY before any failover bookkeeping ran — one
                // refused connection failed the fetch even when other routes
                // to the CID existed. Record the failure the same way the
                // wait loop does and fall through to the next peer.
                logger_->warn( "Request setup failed for CID {} from peer {}: {}. Trying fallback.",
                               cid.toString().value(),
                               peerID.toBase58(),
                               subscription.error().message() );
                (void) BlackListPeer( peerID );
                continue;
            }
            const auto    request_start_time      = std::chrono::steady_clock::now();
            auto          next_in_progress_log_at = request_start_time + std::chrono::seconds( 30 );
            std::uint64_t in_progress_checks      = 0;

            while ( true )
            {
                bool try_next_peer = false;

                if ( is_stopped_ )
                {
                    logger_->error( "We exited while trying to sync {} as it must have been still in progress.",
                                    cid.toString().value() );
                    return outcome::failure( Error::DAGSYNCER_NOT_STARTED );
                }
                // Check request state
                auto state_result = graphsync_->getRequestState( cid );
                if ( !state_result )
                {
                    // D-01 (Pitfall 1): a request the vendored layer REJECTED
                    // (one-in-flight guard, canSendRequest) was never dialed.
                    // The rejection arrives as an async RS_REJECTED_LOCALLY
                    // notify that leaves NO tracked entry - exactly this
                    // state-miss - so consult the request status BEFORE any
                    // blame call: fail fast with the in-flight-blocked
                    // counter (D-02/D-03), no BlackListPeer, no
                    // RecordCIDFailure.
                    if ( auto status = GetRequestStatus( cid );
                         status && *status == ResponseStatusCode::RS_REJECTED_LOCALLY )
                    {
                        logger_->debug(
                            "Request for CID {} was rejected locally without a dial - failing fast without peer "
                            "blame",
                            cid.toString().value() );
                        RecordInFlightBlocked();
                        ClearRequestStatus( cid );
                        return outcome::failure( Error::IN_FLIGHT_BLOCKED );
                    }
                    // Request not found - This could indicate a failure, but it's also possible it just got cleaned up,
                    // so check cache or storage to see if we have the block.
                    if ( auto result = GrabCIDBlock( cid ) )
                    {
                        logger_->debug( "Return node for CID {} instance={}",
                                        cid.toString().value(),
                                        reinterpret_cast<size_t>( this ) );
                        MoveRoutePeerToFront( cid, peer_key );
                        ClearRequestStatus( cid );
                        return result;
                    }
                    if ( auto result = GetNodeWithoutRequest( cid ) )
                    {
                        logger_->debug( "Return node for CID {} instance={}",
                                        cid.toString().value(),
                                        reinterpret_cast<size_t>( this ) );
                        MoveRoutePeerToFront( cid, peer_key );
                        ClearRequestStatus( cid );
                        return result;
                    }

                    logger_->error( "Request state not found for CID {} from peer {}",
                                    cid.toString().value(),
                                    peerID.toBase58() );
                    (void) BlackListPeer( peerID );
                    ClearRequestStatus( cid );
                    try_next_peer = true;
                }

                if ( try_next_peer )
                {
                    break;
                }

                switch ( state_result.value() )
                {
                    case Graphsync::RequestState::COMPLETED:
                    {
                        // Loop-side served credit (VEND-01/OBS-01): when the
                        // attribution entry is still armed at the COMPLETED
                        // observation AND the block is actually in hand, the
                        // io-thread callback has not credited the arming peer
                        // (its notify never reached the progress callback - the
                        // 01-02 seed shape, or the io credit path was skipped by
                        // its blacklist gate) - credit it here so a served
                        // block is never under-counted. The block-in-hand gate
                        // is load-bearing since the 01-04 real-wire-order fix:
                        // a success-terminal notify (RS_FULL_CONTENT) no longer
                        // tears the entry down (the vendored client delivers
                        // the status BEFORE the block), so "still armed" alone
                        // no longer proves "callback never credited" - a
                        // terminal-without-block completion must stay
                        // uncredited. Exactly-once: the io callback tears the
                        // entry down post-credit, so when it already credited,
                        // this lookup misses and no double count happens.
                        auto armed = LookupAttribution( cid );
                        TeardownAttributionIfGeneration( cid, attribution_generation );
                        // Request completed but we don't have the block?
                        // Try one more cache grab
                        if ( auto result = GrabCIDBlock( cid ) )
                        {
                            if ( armed )
                            {
                                RecordPeerServed( armed->peer );
                            }
                            logger_->debug( "Return node for CID {} instance={}",
                                            cid.toString().value(),
                                            reinterpret_cast<size_t>( this ) );
                            RecordSuccessfulConnection( peerID );
                            ClearCIDFailure( peerID, cid );
                            MoveRoutePeerToFront( cid, peer_key );
                            ClearRequestStatus( cid );
                            return result;
                        }
                        if ( auto result = GetNodeWithoutRequest( cid ) )
                        {
                            if ( armed )
                            {
                                RecordPeerServed( armed->peer );
                            }
                            logger_->debug( "Return node for CID {} instance={}",
                                            cid.toString().value(),
                                            reinterpret_cast<size_t>( this ) );
                            RecordSuccessfulConnection( peerID );
                            ClearCIDFailure( peerID, cid );
                            MoveRoutePeerToFront( cid, peer_key );
                            ClearRequestStatus( cid );
                            return result;
                        }
                        // If still not found, this is strange but we'll fail over
                        logger_->error( "Request marked COMPLETED but block not in cache or storage: {} from peer {}",
                                        cid.toString().value(),
                                        peerID.toBase58() );
                        RecordCIDFailure( peerID, cid );
                        ClearRequestStatus( cid );
                        try_next_peer = true;
                        break;
                    }
                    case Graphsync::RequestState::FAILED:
                    {
                        // Terminal observation (VEND-02): generation-guarded
                        // teardown only - the budget-expiry and
                        // in-progress-timeout branches above deliberately keep
                        // the entry armed so a late zombie delivery still
                        // credits the arming peer (SC#1).
                        TeardownAttributionIfGeneration( cid, attribution_generation );
                        auto status = GetRequestStatus( cid );
                        if ( status && IsConnectionFailureStatus( *status ) )
                        {
                            logger_->warn( "Request failed for CID {} from peer {} with connection error {}. "
                                           "Blacklisting peer and trying fallback.",
                                           cid.toString().value(),
                                           peerID.toBase58(),
                                           statusCodeToString( *status ) );
                            (void) BlackListPeer( peerID );
                        }
                        else
                        {
                            logger_->debug( "Request failed for CID {} from peer {} - recording CID-specific failure",
                                            cid.toString().value(),
                                            peerID.toBase58() );
                            RecordCIDFailure( peerID, cid );
                        }
                        ClearRequestStatus( cid );
                        try_next_peer = true;
                        break;
                    }
                    case Graphsync::RequestState::IN_PROGRESS:
                    {
                        // D-01 mid-wait rejection observation (Pitfall 1): a
                        // rejection notify can arrive while the vendored
                        // layer still tracks the request IN_PROGRESS (e.g.
                        // stop()-driven cancellation cancels at the network
                        // layer without removing the tracked entry). Exit at
                        // once without peer blame, counted by the
                        // in-flight-blocked counter - never spin to the
                        // budget on a request the vendored layer already
                        // refused.
                        if ( auto status = GetRequestStatus( cid );
                             status && *status == ResponseStatusCode::RS_REJECTED_LOCALLY )
                        {
                            logger_->debug(
                                "Request for CID {} rejected mid-wait - failing fast without peer blame",
                                cid.toString().value() );
                            RecordInFlightBlocked();
                            ClearRequestStatus( cid );
                            return outcome::failure( Error::IN_FLIGHT_BLOCKED );
                        }
                        // Still in progress, keep waiting
                        ++in_progress_checks;
                        const auto now = std::chrono::steady_clock::now();
                        // A response that never delivers its blocks stays IN_PROGRESS
                        // indefinitely and would pin this (single) CRDT worker. Give up
                        // on the peer and let the route failover / root retry handle it.
                        if ( now - request_start_time >= kInProgressRequestTimeout )
                        {
                            logger_->error( "Request for CID {} from peer {} still IN_PROGRESS after {}s - giving up on peer",
                                            cid.toString().value(),
                                            peerID.toBase58(),
                                            std::chrono::duration_cast<std::chrono::seconds>( now - request_start_time )
                                                .count() );
                            RecordCIDFailure( peerID, cid );
                            ClearRequestStatus( cid );
                            try_next_peer = true;
                            break;
                        }
                        if ( now >= fetch_deadline )
                        {
                            // The whole-fetch budget is the binding bound: fail with
                            // the same per-peer accounting so the retry ladder owns
                            // the re-attempt, and stop walking further peers.
                            logger_->error( "Fetch for CID {} exceeded the total {}s budget (last peer {}) - "
                                            "giving up, root retry will reschedule",
                                            cid.toString().value(),
                                            std::chrono::duration_cast<std::chrono::seconds>( kTotalFetchTimeout )
                                                .count(),
                                            peerID.toBase58() );
                            RecordCIDFailure( peerID, cid );
                            ClearRequestStatus( cid );
                            try_next_peer = true;
                            break;
                        }
                        if ( now >= next_in_progress_log_at )
                        {
                            const auto elapsed_seconds =
                                std::chrono::duration_cast<std::chrono::seconds>( now - request_start_time ).count();
                            logger_->debug( "Request for CID {} from peer {} still IN_PROGRESS after {}s "
                                            "(checks={}, stopped={}, instance={})",
                                            cid.toString().value(),
                                            peerID.toBase58(),
                                            elapsed_seconds,
                                            in_progress_checks,
                                            is_stopped_.load(),
                                            reinterpret_cast<size_t>( this ) );
                            next_in_progress_log_at = now + std::chrono::seconds( 30 );
                        }
                        logger_->trace( "Request for CID {} from peer {} - In Progress",
                                        cid.toString().value(),
                                        peerID.toBase58() );

                        std::unique_lock<std::mutex> wait_lock( g_request_wait_mutex );
                        g_request_wait_cv.wait_for( wait_lock,
                                                    std::chrono::milliseconds( 100 ),
                                                    [this]() { return this->is_stopped_.load(); } );
                        break;
                    }
                }

                if ( try_next_peer )
                {
                    break;
                }
            }
        }

        // OBS-02: route entries existed (GetRouteKeys succeeded above) but
        // the loop consumed every candidate without a delivery - all were
        // skipped (blacklist / CID suppression) or failed. That is the
        // all-peers-dead terminal, DISTINCT from the no-entry ROUTE_NOT
        // _FOUND above, so job-level failure accounting can tell a
        // never-advertised root from a root whose providers all proved dead.
        logger_->error( "All route candidates exhausted for CID {} (every candidate was skipped or failed)",
                        cid.toString().value() );
        return outcome::failure( Error::ALL_ROUTES_EXHAUSTED );
    }

    outcome::result<void> GraphsyncDAGSyncer::removeNode( const CID &cid )
    {
        std::lock_guard lock( dagMutex_ );
        return dagService_->removeNode( cid );
    }

    outcome::result<void> GraphsyncDAGSyncer::StageBlockRemoval( const CID                                   &cid,
                                                                 const std::unique_ptr<storage::BufferBatch> &aBatch )
    {
        if ( aBatch == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        std::lock_guard lock( dagMutex_ );
        BOOST_OUTCOME_TRY( auto key_bytes, cid.toBytes() );
        return aBatch->remove( storage::Buffer( std::move( key_bytes ) ) );
    }

    outcome::result<bool> GraphsyncDAGSyncer::HasRawBlockBytes( const CID &cid ) const
    {
        if ( block_datastore_ == nullptr )
        {
            return outcome::failure( Error::CID_NOT_FOUND );
        }
        return block_datastore_->contains( cid );
    }

    outcome::result<size_t> GraphsyncDAGSyncer::select(
        gsl::span<const uint8_t>                                                     root_cid,
        gsl::span<const uint8_t>                                                     selector,
        std::function<bool( std::shared_ptr<const ipfs_lite::ipld::IPLDNode> node )> handler ) const
    {
        std::lock_guard lock( dagMutex_ );
        return dagService_->select( root_cid, selector, handler );
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipfs::merkledag::Leaf>> GraphsyncDAGSyncer::fetchGraph(
        const CID &cid ) const
    {
        return ipfs_lite::ipfs::merkledag::MerkleDagServiceImpl::fetchGraphOnDepth(
            [weakptr = weak_from_this()](
                const CID &cid ) -> outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>
            {
                if ( auto self = weakptr.lock() )
                {
                    return self->getNode( cid );
                }
                return outcome::failure( boost::system::error_code{} );
            },
            cid,
            {} );
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipfs::merkledag::Leaf>> GraphsyncDAGSyncer::fetchGraphOnDepth(
        const CID &cid,
        uint64_t   depth ) const
    {
        return ipfs_lite::ipfs::merkledag::MerkleDagServiceImpl::fetchGraphOnDepth(
            [weakptr = weak_from_this()](
                const CID &cid ) -> outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>>
            {
                if ( auto self = weakptr.lock() )
                {
                    return self->getNode( cid );
                }
                return outcome::failure( boost::system::error_code{} );
            },
            cid,
            depth );
    }

    outcome::result<bool> GraphsyncDAGSyncer::HasBlock( const CID &cid ) const
    {
        auto getNodeResult       = GetNodeFromMerkleDAG( cid );
        auto getCachedNodeResult = GrabCIDBlock( cid );

        return getNodeResult.has_value() || getCachedNodeResult.has_value();
    }

    outcome::result<bool> GraphsyncDAGSyncer::HasStoredBlock( const CID &cid ) const
    {
        return HasRawBlockBytes( cid );
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GraphsyncDAGSyncer::GetStoredNode(
        const CID &cid ) const
    {
        return GetNodeFromMerkleDAG( cid );
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GraphsyncDAGSyncer::GetNodeWithoutRequest(
        const CID &cid ) const
    {
        auto getNodeResult = GetNodeFromMerkleDAG( cid );

        if ( getNodeResult.has_value() )
        {
            return getNodeResult;
        }

        return GrabCIDBlock( cid );
    }

    outcome::result<void> GraphsyncDAGSyncer::StartSync()
    {
        if ( started_ )
        {
            return outcome::success();
        }

        if ( graphsync_ == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }

        BlockCallback blockCallback = [weakptr = weak_from_this()]( const CID &cid, common::Buffer buffer )
        {
            if ( auto self = weakptr.lock() )
            {
                self->BlockReceivedCallback( cid, buffer );
            }
        };

        // Not shared_from_this(): graphsync serves incoming requests off this service on the
        // libp2p host's io_context, and GraphsyncDAGSyncer::getNode fetches a block it does not
        // have from the network, polling for up to two minutes. That pins the host's only
        // thread and freezes the whole node. Responders serve what they already hold.
        graphsync_->start( dagService_, blockCallback );

        if ( host_ == nullptr )
        {
            return outcome::failure( boost::system::error_code{} );
        }
        started_ = true;

        return outcome::success();
    }

    void GraphsyncDAGSyncer::StopSync()
    {
        if ( graphsync_ != nullptr )
        {
            graphsync_->stop();
        }
        started_ = false;
    }

    outcome::result<GraphsyncDAGSyncer::PeerId> GraphsyncDAGSyncer::GetId() const
    {
        if ( host_ != nullptr )
        {
            return host_->getId();
        }
        return outcome::failure( boost::system::error_code{} );
    }

    outcome::result<libp2p::peer::PeerInfo> GraphsyncDAGSyncer::GetPeerInfo() const
    {
        if ( host_ != nullptr )
        {
            return host_->getPeerInfo();
        }
        return outcome::failure( boost::system::error_code{} );
    }

    void GraphsyncDAGSyncer::RequestProgressCallback( ResponseStatusCode            code,
                                                      const std::vector<Extension> &extensions ) const
    {
        std::string s;
        for ( const auto &[name, data] : extensions )
        {
            s += fmt::format( "({}: 0x{}) ", name, common::Buffer( data ).toHex() );
        }

        logger_->debug( "request progress: code={}, extensions={}", statusCodeToString( code ), s );
    }

    void GraphsyncDAGSyncer::BlockReceivedCallback( const CID &cid, common::Buffer buffer )
    {
        logger_->trace( "Block received: cid={}", cid.toString().value() );
        auto hb = HasBlock( cid );

        if ( hb.has_failure() )
        {
            logger_->debug( "HasBlock failed: {}, cid: {}", hb.error().message().c_str(), cid.toString().value() );
            return;
        }
        logger_->debug( "HasBlock: {}, cid: {}", hb.value(), cid.toString().value() );

        if ( hb.value() )
        {
            logger_->debug( "We already have this node {}", cid.toString().value() );
            return;
        }

        auto node = ipfs_lite::ipld::IPLDNodeImpl::createFromRawBytes( buffer );
        if ( node.has_failure() )
        {
            logger_->error( "Cannot create node from received block data for CID {}", cid.toString().value() );
            return;
        }

        if ( AddCIDBlock( cid, node.value() ) )
        {
            logger_->error( " Block received without CRDT asking for it explicitly " );
        }

        std::stringstream sslinks;
        for ( const auto &link : node.value()->getLinks() )
        {
            sslinks << "[";
            sslinks << link.get().getCID().toString().value();
            sslinks << link.get().getName();
            sslinks << "], ";
        }
        logger_->debug( "Node added to dagService. CID: {}, links: [{}]",
                        node.value()->getCID().toString().value(),
                        sslinks.str() );

        // ATTR-01: credit the peer whose accepted request armed this CID -
        // never a route-list first-entry guess. A miss (no attribution
        // context) or an unresolvable arming peer degrades to the
        // unsolicited rule (VEND-02): the block is already stored above, and
        // no credit, no route mutation, and no stats event may occur - a
        // malicious peer cannot farm connection credit with unsolicited
        // blocks (T-01-01).
        if ( auto armed = LookupAttribution( cid ) )
        {
            auto peerEntryResult = GetPeerById( armed->peer );
            if ( peerEntryResult.has_value() )
            {
                auto &[peerID, address] = peerEntryResult.value();
                logger_->debug( "Seeing if peer {} has links to AddRoute", peerID.toBase58() );

                // Single admission gate (CR-01, 01-VERIFICATION gap 1): the
                // blacklist admission gate applies ONCE, at peer-selection
                // time in getNode - this armed entry exists only because
                // that gate passed, and the vendored one-in-flight-per-CID
                // guard makes the delivered block the answer to that
                // admitted request. A delivery arriving inside a re-armed
                // backoff window (the standard recovery path: the admission
                // check's expiry renewal re-arms the window it just
                // released) or a late zombie delivery after the worker
                // exited still completes the FULL success transition below
                // - the blacklist's role is dial admission, never post-hoc
                // credit denial. The old second IsOnBlackList check here
                // (whose debug-only branch carried the false "I don't
                // think it should ever land here" assumption) dropped the
                // credit, the child routes, and the post-credit teardown on
                // exactly those deliveries.
                RecordSuccessfulConnection( peerID );

                // Clear any CID failure record for this peer and CID since they successfully provided it
                ClearCIDFailure( peerID, cid );

                // REL-01/OBS-01: the verification counter ships with the
                // credit so serve events are observable from day one.
                RecordPeerServed( armed->peer );

                // ATTR-03: child routes to the ACTUAL serving peer (the
                // registry-resolved entry), so subtree fetchability no
                // longer depends on publisher dialability.
                auto [links_to_fetch, _1] = TraverseCIDsLinks( *node.value() );
                for ( const auto &[link_cid, _2] : links_to_fetch )
                {
                    logger_->trace( "Adding route for peer {} and CID {}",
                                    peerID.toBase58(),
                                    link_cid.toString().value() );
                    AddRoute( link_cid, peerID, address );
                }

                // Post-credit teardown (the success-terminal companion
                // of the RequestNode notify exception): the credit this
                // callback just recorded consumed the entry's purpose,
                // so remove it generation-matched NOW - otherwise the
                // getNode loop's COMPLETED branch would find it still
                // armed and record a SECOND loop-side serve credit for
                // the same block. Valid for this deployment's one-block-
                // per-request pattern (the AttributionEntry note);
                // selectors/batching would need re-validation.
                TeardownAttributionIfGeneration( cid, armed->generation );
            }
        }
    }

    std::pair<DAGSyncer::LinkInfoSet, DAGSyncer::LinkInfoSet> GraphsyncDAGSyncer::TraverseCIDsLinks(
        ipfs_lite::ipld::IPLDNode &node,
        std::string                link_name,
        LinkInfoSet                visited ) const
    {
        LinkInfoSet links_to_fetch;

        // Use iterative approach with a work queue to avoid stack overflow
        // Each work item contains the node to process
        struct WorkItem
        {
            std::shared_ptr<ipfs_lite::ipld::IPLDNode> node;
        };

        std::deque<WorkItem> work_queue;

        // Start with the root node
        const CID &root_cid = node.getCID();

        auto tree_resolved_res = isResolved( root_cid );
        if ( tree_resolved_res.has_failure() )
        {
            logger_->error( "{}: isResolved failed: {}, cid: {}",
                            __func__,
                            tree_resolved_res.error().message().c_str(),
                            root_cid.toString().value() );
            return { std::move( links_to_fetch ), std::move( visited ) };
        }

        if ( tree_resolved_res.value() )
        {
            logger_->debug( "TraverseCIDsLinks: Skipping traversal of root {} (already resolved)",
                            root_cid.toString().value() );
            return { std::move( links_to_fetch ), std::move( visited ) };
        }

        logger_->info( "TraverseCIDsLinks: Checking links on {{ cid=\"{}\", name=\"{}\" }}",
                       root_cid.toString().value(),
                       link_name );

        // Add the root node to the work queue
        // Create a shared_ptr from the reference - note this assumes the node is already managed
        work_queue.push_back(
            WorkItem{ std::shared_ptr<ipfs_lite::ipld::IPLDNode>( &node, []( ipfs_lite::ipld::IPLDNode * ) {} ) } );

        // Process the queue iteratively
        while ( !work_queue.empty() )
        {
            WorkItem current_item = std::move( work_queue.front() );
            work_queue.pop_front();

            auto      &current_node = *current_item.node;
            const CID &current_cid  = current_node.getCID();

            logger_->trace( "TraverseCIDsLinks: Processing node {}", current_cid.toString().value() );

            // Process all links in the current node
            for ( const auto &link : current_node.getLinks() )
            {
                const CID         &child = link.get().getCID();
                const std::string &name  = link.get().getName();
                LinkInfoPair       pair{ child, name };

                logger_->trace( "TraverseCIDsLinks: Link: name '{}' != '{}'", name, link_name );
                if ( !link_name.empty() && name != link_name )
                {
                    logger_->debug( "TraverseCIDsLinks: Skipping link: name '{}' != '{}'", name, link_name );
                    continue;
                }

                if ( !visited.insert( pair ).second )
                {
                    logger_->info( "TraverseCIDsLinks: Already visited {{ link=\"{}\", name=\"{}\" }}",
                                   child.toString().value(),
                                   name );
                    continue;
                }

                auto child_resolved_res = isResolved( child );
                if ( child_resolved_res.has_failure() )
                {
                    logger_->error( "{}: isResolved failed: {}, cid: {}",
                                    __func__,
                                    child_resolved_res.error().message().c_str(),
                                    child.toString().value() );
                }
                else if ( child_resolved_res.value() )
                {
                    logger_->debug( "TraverseCIDsLinks: Skipping traversal of resolved child {}",
                                    child.toString().value() );
                    continue;
                }

                logger_->info( "TraverseCIDsLinks: Found link {{ cid=\"{}\", name=\"{}\", size={} }}",
                               child.toString().value(),
                               name,
                               link.get().getSize() );

                auto get_child_result = GetNodeWithoutRequest( child );
                if ( get_child_result.has_failure() )
                {
                    logger_->debug( "TraverseCIDsLinks: Missing block {}, adding as link to be fetched",
                                    child.toString().value() );
                    links_to_fetch.insert( pair );
                    continue;
                }

                // Add the child node to the front of the work queue for depth-first processing
                // This ensures children are resolved before their parents, maintaining the original
                // recursive behavior where we don't mark a CID as complete until all its children are processed
                work_queue.push_front( WorkItem{ get_child_result.value() } );

                logger_->trace( "TraverseCIDsLinks: Added child {} to work queue (queue size: {})",
                                child.toString().value(),
                                work_queue.size() );
            }
        }

        logger_->info( "TraverseCIDsLinks: Completed traversal. Links to fetch: {}, Visited: {}",
                       links_to_fetch.size(),
                       visited.size() );

        return { std::move( links_to_fetch ), std::move( visited ) };
    }

    outcome::result<void> GraphsyncDAGSyncer::markResolved( const CID &cid )
    {
        std::lock_guard<std::mutex> lock( dagMutex_ );
        return dagService_->markResolved( cid );
    }

    outcome::result<bool> GraphsyncDAGSyncer::isResolved( const CID &cid ) const
    {
        std::lock_guard<std::mutex> lock( dagMutex_ );
        return dagService_->isResolved( cid );
    }

    void GraphsyncDAGSyncer::InitCIDBlock( const CID &cid )
    {
        lru_cid_cache_.init( cid );
        logger_->debug( "Block initialized without content to LRU cache: CID {}, cache size: {}",
                        cid.toString().value(),
                        lru_cid_cache_.size() );
    }

    bool GraphsyncDAGSyncer::AddCIDBlock( const CID &cid, const std::shared_ptr<ipfs_lite::ipld::IPLDNode> &block )
    {
        bool was_created = lru_cid_cache_.add( cid, block );

        if ( was_created )
        {
            logger_->debug( "New block added to LRU cache: CID {}, cache size: {}",
                            cid.toString().value(),
                            lru_cid_cache_.size() );
        }
        else
        {
            logger_->debug( "Existing block updated in LRU cache: CID {}", cid.toString().value() );
        }

        return was_created;
    }

    bool GraphsyncDAGSyncer::IsCIDInCache( const CID &cid ) const
    {
        return lru_cid_cache_.contains( cid );
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GraphsyncDAGSyncer::GrabCIDBlock( const CID &cid ) const
    {
        if ( lru_cid_cache_.hasContent( cid ) )
        {
            if ( auto node = lru_cid_cache_.get( cid ) )
            {
                logger_->trace( "Block retrieved from LRU cache: CID {}", cid.toString().value() );
                return node;
            }
        }
        return outcome::failure( Error::CID_NOT_FOUND );
    }

    outcome::result<void> GraphsyncDAGSyncer::DeleteCIDBlock( const CID &cid )
    {
        if ( lru_cid_cache_.remove( cid ) )
        {
            logger_->debug( "Block removed from LRU cache: CID {}", cid.toString().value() );
        }
        return outcome::success();
    }

    void GraphsyncDAGSyncer::AddToBlackList( const PeerId &peer ) const
    {
        std::lock_guard lock( blacklist_mutex_ );

        // SC#2 (02-01): the epoch source is the injected steady clock, so
        // blacklist expiry is ManualClock-controllable in tests (the getNode
        // budget keeps its own wall-clock source by design).
        uint64_t now = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>( steady_now_().time_since_epoch() ).count() );

        if ( auto [it, inserted] = blacklist_.emplace( peer.toMultihash(), BlacklistEntry( now, 1 ) ); !inserted )
        {
            BlacklistEntry &entry   = it->second;
            uint64_t        timeout = getBackoffTimeout( entry.failures, entry.ever_connected );

            if ( now - entry.timestamp > timeout )
            {
                logger_->debug( "Peer {} blacklist timeout expired", peer.toBase58() );
            }

            entry.failures++;
            logger_->debug( "Peer {} failures incremented to {}", peer.toBase58(), entry.failures );

            entry.timestamp = now;
        }
    }

    uint64_t GraphsyncDAGSyncer::getBackoffTimeout( uint64_t failures, bool ever_connected )
    {
        // Test-only override (developer directive 2026-09-03): a nonzero value is
        // returned verbatim as a flat (non-exponential) millisecond backoff.
        if ( uint64_t override_ms = blacklist_backoff_override_ms_for_test_.load( std::memory_order_relaxed );
             override_ms != 0 )
        {
            return override_ms;
        }

        if ( ever_connected )
        {
            // For previously connected peers:
            // - Start with 5000 milliseconds (5 seconds)
            // - Cap at 30000 milliseconds (30 seconds)
            uint64_t base_ms = 5000;
            uint64_t max_ms  = 30000;

            // Calculate exponential backoff. WR-06 (12-REVIEW.md round 5):
            // failures increments without bound (AddToBlackList), entries
            // are never erased, and resets happen only on successful
            // connection, so shifting 1ULL by the raw failure count is UB
            // at failures >= 64; the
            // caps are reached by 2^6 and 2^8, so clamping the exponent at
            // 16 preserves every reachable behavior.
            const uint64_t exponent = failures < 16 ? failures : 16;
            uint64_t        timeout  = base_ms * ( 1ULL << exponent );
            return std::min( timeout, max_ms );
        }
        // For never-connected peers:
        // - Start with 10000 milliseconds (10 seconds)
        // - Cap at 1800000 milliseconds (30 minutes)
        uint64_t base_ms = 10000;
        uint64_t max_ms  = 1800000;

        // Calculate exponential backoff (exponent clamped per WR-06 above)
        const uint64_t exponent = failures < 16 ? failures : 16;
        uint64_t        timeout  = base_ms * ( 1ULL << exponent );
        return std::min( timeout, max_ms );
    }

    void GraphsyncDAGSyncer::SetBlacklistBackoffTimeoutForTest( uint64_t override_ms )
    {
        blacklist_backoff_override_ms_for_test_.store( override_ms, std::memory_order_relaxed );
    }

    bool GraphsyncDAGSyncer::IsOnBlackList( const PeerId &peer ) const
    {
        bool            ret = false;
        std::lock_guard lock( blacklist_mutex_ );
        do
        {
            auto it = blacklist_.find( peer.toMultihash() );
            if ( it == blacklist_.end() )
            {
                logger_->trace( "Peer {} in NOT blacklisted", peer.toBase58() );
                break;
            }

            uint64_t        now   = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>( steady_now_().time_since_epoch() ).count() );
            BlacklistEntry &entry = it->second;

            // If no failures yet, not blacklisted
            if ( entry.failures == 0 )
            {
                break;
            }

            // Calculate timeout based on connection history and failure count
            uint64_t timeout = getBackoffTimeout( entry.failures - 1, entry.ever_connected );

            if ( now - entry.timestamp > timeout )
            {
                // Timeout expired, so peer is NOT currently blacklisted
                // We don't reset failures, but we do allow this peer to be tried again
                entry.backoff_attempts++; // Track the number of times we've retried this peer
                entry.timestamp = now;
                logger_->trace( "Peer {} blacklist timeout expired, allowing retry (attempt {}, failures {})",
                                peer.toBase58(),
                                entry.backoff_attempts,
                                entry.failures );
                // ret remains false - peer is NOT on blacklist
                break;
            }

            // Still within blacklist timeout and has failures
            ret = true; // This peer IS on the blacklist
            logger_->trace( "Peer {} BLACKLISTED (failures: {}, timeout: {}ms)",
                            peer.toBase58(),
                            entry.failures,
                            timeout );
        } while ( false );

        return ret;
    }

    // Record successful connections
    void GraphsyncDAGSyncer::RecordSuccessfulConnection( const PeerId &peer ) const
    {
        std::lock_guard lock( blacklist_mutex_ );
        if ( auto it = blacklist_.find( peer.toMultihash() ); it != blacklist_.end() )
        {
            BlacklistEntry &entry  = it->second;
            entry.ever_connected   = true;
            entry.failures         = 0;
            entry.backoff_attempts = 0; // Reset backoff on successful connection
            logger_->debug( "Recorded successful connection for peer {}", peer.toBase58() );
        }
    }

    outcome::result<void> GraphsyncDAGSyncer::BlackListPeer( const PeerId &peer ) const
    {
        // Routes are kept: getNode already skips blacklisted peers, and erasing the
        // only route to a CID turned a temporary backoff into an unfetchable CID
        // until the sender's next rebroadcast re-added it.
        AddToBlackList( peer );
        // Stats v0 (OBS-01): dial_failures counts connection-class failures
        // only. This path is reached solely via the
        // IsConnectionFailureStatus allowlist (RS_CANNOT_CONNECT /
        // RS_CONNECTION_ERROR / RS_NO_PEERS) - RS_TIMEOUT stays excluded by
        // construction.
        if ( auto peer_key = FindPeerKey( peer ) )
        {
            RecordPeerDialFailure( *peer_key );
        }
        return outcome::success();
    }

    outcome::result<std::shared_ptr<ipfs_lite::ipld::IPLDNode>> GraphsyncDAGSyncer::GetNodeFromMerkleDAG(
        const CID &cid ) const
    {
        std::lock_guard lock( dagMutex_ );
        return dagService_->getNode( cid );
    }

    outcome::result<GraphsyncDAGSyncer::PeerEntry> GraphsyncDAGSyncer::GetRoute( const CID &cid ) const
    {
        BOOST_OUTCOME_TRY( auto routeKeys, GetRouteKeys( cid ) );
        for ( const auto key : routeKeys )
        {
            auto peerEntry = GetPeerById( key );
            if ( peerEntry.has_value() )
            {
                return peerEntry.value();
            }
        }
        logger_->error( "No route for the requested CID  {}", cid.toString().value() );
        return outcome::failure( Error::ROUTE_NOT_FOUND );
    }

    outcome::result<std::vector<GraphsyncDAGSyncer::PeerKey>> GraphsyncDAGSyncer::GetRouteKeys( const CID &cid ) const
    {
        std::lock_guard lock( routing_mutex_ );
        auto            it = routing_.find( cid );
        if ( it == routing_.end() || it->second.empty() )
        {
            logger_->error( "No route for the requested CID  {}", cid.toString().value() );
            return outcome::failure( Error::ROUTE_NOT_FOUND );
        }

        return it->second;
    }

    void GraphsyncDAGSyncer::MoveRoutePeerToFront( const CID &cid, PeerKey peerKey ) const
    {
        std::lock_guard lock( routing_mutex_ );
        auto            it = routing_.find( cid );
        if ( it == routing_.end() )
        {
            return;
        }

        auto &routes = it->second;
        auto  pos    = std::find( routes.begin(), routes.end(), peerKey );
        if ( pos == routes.end() || pos == routes.begin() )
        {
            return;
        }

        routes.erase( pos );
        routes.insert( routes.begin(), peerKey );
    }

    void GraphsyncDAGSyncer::EraseRoute( const CID &cid )
    {
        std::lock_guard lock( routing_mutex_ );
        if ( auto it = routing_.find( cid ); it != routing_.end() )
        {
            routing_.erase( it );
        }
    }

    void GraphsyncDAGSyncer::RecordCIDFailure( const PeerId &peer, const CID &cid ) const
    {
        std::lock_guard<std::mutex> lock( cid_failures_mutex_ );
        auto                        key = std::make_pair( peer.toMultihash(), cid );
        // SC#2 (02-01): seconds-epoch read from the injected steady clock -
        // the CID_FAILURE_SUPPRESSION window stays seconds-denominated, now
        // ManualClock-controllable in tests.
        cid_failures_[key]              = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>( steady_now_().time_since_epoch() ).count() );
        logger_->debug( "Recorded CID failure: peer {} cannot provide CID {}",
                        peer.toBase58(),
                        cid.toString().value() );
    }

    bool GraphsyncDAGSyncer::HasRecentCIDFailure( const PeerId &peer, const CID &cid ) const
    {
        std::lock_guard<std::mutex> lock( cid_failures_mutex_ );
        auto                        key = std::make_pair( peer.toMultihash(), cid );
        auto                        it  = cid_failures_.find( key );

        if ( it == cid_failures_.end() )
        {
            return false; // No failure recorded
        }

        // Short rather than minutes: when the failing peer is the only route (common
        // in small meshes), a long suppression makes the CID unfetchable for the
        // whole window even after the peer recovers.
        const uint64_t now = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>( steady_now_().time_since_epoch() ).count() );
        const std::chrono::seconds failure_age{ now - it->second };

        if ( failure_age > CID_FAILURE_SUPPRESSION )
        {
            // Failure is old, remove it and allow retry
            cid_failures_.erase( it );
            return false;
        }

        return true; // Recent failure exists
    }

    void GraphsyncDAGSyncer::ClearCIDFailure( const PeerId &peer, const CID &cid ) const
    {
        std::lock_guard<std::mutex> lock( cid_failures_mutex_ );
        auto                        key = std::make_pair( peer.toMultihash(), cid );
        auto                        it  = cid_failures_.find( key );
        if ( it != cid_failures_.end() )
        {
            cid_failures_.erase( it );
            logger_->debug( "Cleared CID failure record: peer {} can now be tried again for CID {}",
                            peer.toBase58(),
                            cid.toString().value() );
        }
    }

    uint64_t GraphsyncDAGSyncer::ArmAttribution( const CID &cid, PeerKey peer ) const
    {
        std::lock_guard<std::mutex> lock( attribution_mutex_ );
        const uint64_t              generation = ++attribution_generation_;
        request_attribution_[cid]               = AttributionEntry{ peer, generation };
        return generation;
    }

    boost::optional<GraphsyncDAGSyncer::AttributionEntry> GraphsyncDAGSyncer::LookupAttribution( const CID &cid ) const
    {
        std::lock_guard<std::mutex> lock( attribution_mutex_ );
        if ( auto it = request_attribution_.find( cid ); it != request_attribution_.end() )
        {
            return it->second;
        }
        return boost::none;
    }

    void GraphsyncDAGSyncer::TeardownAttributionIfGeneration( const CID &cid, uint64_t generation ) const
    {
        std::lock_guard<std::mutex> lock( attribution_mutex_ );
        if ( auto it = request_attribution_.find( cid );
             it != request_attribution_.end() && it->second.generation == generation )
        {
            request_attribution_.erase( it );
        }
    }

    void GraphsyncDAGSyncer::RecordPeerDialAttempt( PeerKey peer ) const
    {
        uint64_t new_value = 0;
        {
            std::lock_guard<std::mutex> lock( peer_stats_mutex_ );
            new_value = ++peer_stats_[peer].dial_attempts;
        }
        logger_->debug( "Peer stats: dial attempt (peer_key {}, dial_attempts {})", peer, new_value );
    }

    void GraphsyncDAGSyncer::RecordPeerServed( PeerKey peer ) const
    {
        uint64_t new_value = 0;
        {
            std::lock_guard<std::mutex> lock( peer_stats_mutex_ );
            auto                       &stats = peer_stats_[peer];
            new_value                   = ++stats.blocks_served;
            stats.last_serve            = steady_now_();
        }
        logger_->debug( "Peer stats: block served (peer_key {}, blocks_served {})", peer, new_value );
    }

    void GraphsyncDAGSyncer::RecordPeerDialFailure( PeerKey peer ) const
    {
        uint64_t new_value = 0;
        {
            std::lock_guard<std::mutex> lock( peer_stats_mutex_ );
            auto                       &stats = peer_stats_[peer];
            new_value                   = ++stats.dial_failures;
            stats.last_dial_failure     = steady_now_();
        }
        logger_->debug( "Peer stats: dial failure (peer_key {}, dial_failures {})", peer, new_value );
    }

    void GraphsyncDAGSyncer::RecordInFlightBlocked() const
    {
        const uint64_t new_value =
            skip_in_flight_blocked_.fetch_add( 1, std::memory_order_relaxed ) + 1;
        logger_->debug( "Skip reason: fetch attempt blocked by in-flight request (in_flight_blocked {})", new_value );
    }

    void GraphsyncDAGSyncer::RecordNoRoute() const
    {
        const uint64_t new_value = skip_no_route_.fetch_add( 1, std::memory_order_relaxed ) + 1;
        logger_->debug( "Skip reason: no route entry existed (no_route {})", new_value );
    }

    void GraphsyncDAGSyncer::RecordSkippedBlacklist() const
    {
        const uint64_t new_value = skip_skipped_blacklist_.fetch_add( 1, std::memory_order_relaxed ) + 1;
        logger_->debug( "Skip reason: candidate skipped by connection blacklist (skipped_blacklist {})", new_value );
    }

    void GraphsyncDAGSyncer::RecordSkippedCidSuppression() const
    {
        const uint64_t new_value =
            skip_skipped_cid_suppression_.fetch_add( 1, std::memory_order_relaxed ) + 1;
        logger_->debug( "Skip reason: candidate skipped by CID-failure suppression (skipped_cid_suppression {})",
            new_value );
    }

    void GraphsyncDAGSyncer::RecordBudgetExhausted() const
    {
        const uint64_t new_value = skip_budget_exhausted_.fetch_add( 1, std::memory_order_relaxed ) + 1;
        logger_->debug( "Skip reason: total fetch budget exhausted (budget_exhausted {})", new_value );
    }

    boost::optional<GraphsyncDAGSyncer::PeerKey> GraphsyncDAGSyncer::FindPeerKey( const PeerId &peer ) const
    {
        std::lock_guard lock( registry_mutex_ );
        if ( auto it = peer_index_.find( peer ); it != peer_index_.end() )
        {
            return it->second;
        }
        return boost::none;
    }

    GraphsyncDAGSyncer::PeerStatsSnapshot GraphsyncDAGSyncer::GetPeerStatsSnapshot() const
    {
        std::lock_guard<std::mutex> lock( peer_stats_mutex_ );
        return peer_stats_;
    }

    double GraphsyncDAGSyncer::ReliabilityScore( PeerKey peer ) const
    {
        // Copy the entry (or its absence) under the stats mutex; every
        // arithmetic step below runs lock-free (T-01-07: no callbacks and
        // no logging under the lock). The decay core is the file-local
        // helper shared with the getNode route sort (CR-04: one consistent
        // snapshot + one clock read per sort), so the score semantics stay
        // single-sourced.
        boost::optional<PeerReliabilityStats> entry;
        {
            std::lock_guard<std::mutex> lock( peer_stats_mutex_ );
            if ( auto it = peer_stats_.find( peer ); it != peer_stats_.end() )
            {
                entry = it->second;
            }
        }
        return decayedReliabilityScore( entry, steady_now_(), kStatsIdleHorizon, kStatsDecayFloor );
    }

    void GraphsyncDAGSyncer::SweepStaleStats()
    {
        const auto now    = steady_now_();
        size_t     erased = 0;
        {
            std::lock_guard<std::mutex> lock( peer_stats_mutex_ );
            for ( auto it = peer_stats_.begin(); it != peer_stats_.end(); )
            {
                // An entry is idle when its most recent verified event of
                // either class is older than the retention horizon.
                const auto last_activity = std::max( it->second.last_serve, it->second.last_dial_failure );
                if ( now - last_activity > kStatsIdleHorizon )
                {
                    it = peer_stats_.erase( it );
                    ++erased;
                }
                else
                {
                    ++it;
                }
            }
        }
        // Logging outside the lock (the leaf-helper convention).
        if ( erased > 0 )
        {
            logger_->debug( "Peer stats: idle-retention sweep dropped {} entries (horizon {} min)",
                            erased,
                            std::chrono::duration_cast<std::chrono::minutes>( kStatsIdleHorizon ).count() );
        }
    }

    GraphsyncDAGSyncer::BlacklistSnapshot GraphsyncDAGSyncer::GetBlacklistSnapshot( const PeerId &peer ) const
    {
        BlacklistSnapshot             snapshot;
        std::lock_guard<std::mutex>   lock( blacklist_mutex_ );
        if ( auto it = blacklist_.find( peer.toMultihash() ); it != blacklist_.end() )
        {
            const auto &entry          = it->second;
            snapshot.failures         = entry.failures;
            snapshot.backoff_attempts = entry.backoff_attempts;
            snapshot.ever_connected   = entry.ever_connected;
            // Preview only (P13): NEVER the IsOnBlackList expiry write - a
            // read must not mutate backoff_attempts or timestamp.
            snapshot.backoff_timeout_ms = entry.failures > 0
                                              ? getBackoffTimeout( entry.failures - 1, entry.ever_connected )
                                              : 0;
        }
        return snapshot;
    }

    GraphsyncDAGSyncer::SkipReasonCounters GraphsyncDAGSyncer::GetSkipCounters() const
    {
        SkipReasonCounters counters;
        counters.in_flight_blocked       = skip_in_flight_blocked_.load( std::memory_order_relaxed );
        counters.no_route                = skip_no_route_.load( std::memory_order_relaxed );
        counters.skipped_blacklist       = skip_skipped_blacklist_.load( std::memory_order_relaxed );
        counters.skipped_cid_suppression = skip_skipped_cid_suppression_.load( std::memory_order_relaxed );
        counters.budget_exhausted        = skip_budget_exhausted_.load( std::memory_order_relaxed );
        return counters;
    }

    std::chrono::steady_clock::time_point GraphsyncDAGSyncer::GetSteadyClockNow() const
    {
        return steady_now_();
    }

    bool GraphsyncDAGSyncer::IsConnectionFailureStatus( ResponseStatusCode code )
    {
        // RS_TIMEOUT is deliberately excluded: a timeout means the peer was slow
        // to answer (e.g. busy serving other requests), not that it is
        // unconnectable. Blacklisting on timeout excludes the peer for an
        // escalating backoff (up to 30 min) — fatal when it is the only route
        // for a CID. Slow peers are handled by the CID-specific failure count.
        return code == ipfs_lite::ipfs::graphsync::RS_NO_PEERS ||
               code == ipfs_lite::ipfs::graphsync::RS_CANNOT_CONNECT ||
               code == ipfs_lite::ipfs::graphsync::RS_CONNECTION_ERROR;
    }

    void GraphsyncDAGSyncer::SetRequestStatus( const CID &cid, ResponseStatusCode code ) const
    {
        std::lock_guard lock( request_status_mutex_ );
        request_status_[cid] = code;
    }

    boost::optional<GraphsyncDAGSyncer::ResponseStatusCode> GraphsyncDAGSyncer::GetRequestStatus( const CID &cid ) const
    {
        std::lock_guard lock( request_status_mutex_ );
        if ( auto it = request_status_.find( cid ); it != request_status_.end() )
        {
            return it->second;
        }
        return boost::none;
    }

    void GraphsyncDAGSyncer::ClearRequestStatus( const CID &cid ) const
    {
        std::lock_guard lock( request_status_mutex_ );
        request_status_.erase( cid );
    }

    void GraphsyncDAGSyncer::LRUCIDCache::init( const CID &cid )
    {
        std::lock_guard lock( mutex_ );
        // Check if the item already exists
        if ( auto it = cache_map_.find( cid ); it != cache_map_.end() )
        {
            // Already exists, just update its position in LRU list
            lru_list_.erase( it->second.second );
            lru_list_.push_front( cid );
            it->second.second = lru_list_.begin();
            return;
        }

        // If cache is full, remove the least recently used item
        if ( cache_map_.size() >= MAX_CACHE_SIZE )
        {
            // Get the least recently used CID
            const CID &lru_cid = lru_list_.back();
            // Remove it from the cache
            cache_map_.erase( lru_cid );
            // Remove it from the LRU list
            lru_list_.pop_back();
        }

        // Add the new item to the front of the LRU list
        lru_list_.push_front( cid );
        // Add to the cache map with nullptr and reference to its position in the LRU list
        cache_map_[cid] = std::make_pair( nullptr, lru_list_.begin() );
    }

    bool GraphsyncDAGSyncer::LRUCIDCache::add( const CID &cid, std::shared_ptr<ipfs_lite::ipld::IPLDNode> node )
    {
        std::lock_guard lock( mutex_ );
        // Check if the item already exists
        if ( auto it = cache_map_.find( cid ); it != cache_map_.end() )
        {
            // Existing entry - update it
            // Move the CID to the front of the LRU list
            lru_list_.erase( it->second.second );
            lru_list_.push_front( cid );
            // Update the cache item with new node and new iterator
            it->second = std::make_pair( node, lru_list_.begin() );
            return false; // Entry was updated, not created
        }

        // If cache is full, remove the least recently used item
        if ( cache_map_.size() >= MAX_CACHE_SIZE )
        {
            // Get the least recently used CID
            const CID &lru_cid = lru_list_.back();
            // Remove it from the cache
            cache_map_.erase( lru_cid );
            // Remove it from the LRU list
            lru_list_.pop_back();
        }

        // Add the new item to the front of the LRU list
        lru_list_.push_front( cid );
        // Add to the cache map with a reference to its position in the LRU list
        cache_map_[cid] = std::make_pair( std::move( node ), lru_list_.begin() );
        return true; // New entry was created
    }

    std::shared_ptr<ipfs_lite::ipld::IPLDNode> GraphsyncDAGSyncer::LRUCIDCache::get( const CID &cid )
    {
        std::lock_guard lock( mutex_ );
        auto            it = cache_map_.find( cid );
        if ( it == cache_map_.end() )
        {
            return nullptr;
        }

        // Move this item to the front of the LRU list
        lru_list_.erase( it->second.second );
        lru_list_.push_front( cid );

        // Update the iterator in the cache map
        it->second.second = lru_list_.begin();

        // Return the node
        return it->second.first;
    }

    bool GraphsyncDAGSyncer::LRUCIDCache::remove( const CID &cid )
    {
        std::lock_guard lock( mutex_ );
        auto            it = cache_map_.find( cid );
        if ( it == cache_map_.end() )
        {
            return false;
        }

        // Remove from LRU list
        lru_list_.erase( it->second.second );

        // Remove from cache map
        cache_map_.erase( it );

        return true;
    }

    bool GraphsyncDAGSyncer::LRUCIDCache::contains( const CID &cid ) const
    {
        std::lock_guard lock( mutex_ );
        return cache_map_.find( cid ) != cache_map_.end();
    }

    // Check if CID exists and has content
    bool GraphsyncDAGSyncer::LRUCIDCache::hasContent( const CID &cid ) const
    {
        std::lock_guard lock( mutex_ );
        auto            it = cache_map_.find( cid );
        return it != cache_map_.end() && it->second.first != nullptr;
    }

    void GraphsyncDAGSyncer::Stop()
    {
        logger_->debug( "Stopping Dagsyncer" );
        is_stopped_ = true;
        g_request_wait_cv.notify_all();
    }

}
