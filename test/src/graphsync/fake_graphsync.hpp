/**
 * @file       fake_graphsync.hpp
 * @brief      Graphsync test double implementing the four vendored virtuals.
 *
 * Logic-level unit seam (D-07 unit half): the production
 * GraphsyncDAGSyncer receives a std::shared_ptr<Graphsync>, so a fake
 * implementing the vendored interface (read-only contract reference:
 * thirdparty/ipfs-lite-cpp/ipfs_lite/ipfs/graphsync/graphsync.hpp:78-118)
 * gives the dagsyncer unit tests deterministic control over request
 * acceptance, request state, terminal notifies, and block delivery -
 * including zombie late-deliveries fired long after the fetch abandoned.
 *
 * Faithfulness notes (mirroring GraphsyncImpl, read-only reference
 * graphsync_impl.cpp):
 * - makeRequest appends (peer, root_cid) to the request log FIRST, then
 *   either rejects synchronously with RS_REJECTED_LOCALLY when reject_next
 *   is armed (a faithful simulation of the production async notify: the
 *   vendored layer rejects via newRejectedRequest BEFORE tracking the
 *   request, so getRequestState keeps returning REQUEST_NOT_FOUND) or
 *   stores the progress callback for later scripting and reports the
 *   request as IN_PROGRESS.
 * - getRequestState serves the scripted map and returns a failure on miss
 *   (the vendored REQUEST_NOT_FOUND behavior; the dagsyncer's wait loop
 *   only inspects the error's presence, never its value).
 * - Rejections are counted by the dagsyncer's own pre-check
 *   (D-01/D-02), so this fake keeps NO one-in-flight guard of its own -
 *   ground truth stays in the code under test.
 */

#ifndef SUPERGENIUS_TEST_GRAPHSYNC_FAKE_GRAPHSYNC_HPP
#define SUPERGENIUS_TEST_GRAPHSYNC_FAKE_GRAPHSYNC_HPP

#include <ipfs_lite/ipfs/graphsync/graphsync.hpp>

#include <boost/optional.hpp>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace sgns::crdt
{
    class FakeGraphsync : public ipfs_lite::ipfs::graphsync::Graphsync
    {
    public:
        using GraphsyncBase            = ipfs_lite::ipfs::graphsync::Graphsync;
        using RequestState             = GraphsyncBase::RequestState;
        using BlockCallback            = GraphsyncBase::BlockCallback;
        using RequestProgressCallback  = GraphsyncBase::RequestProgressCallback;
        using Extension                = ipfs_lite::ipfs::graphsync::Extension;
        using ResponseStatusCode       = ipfs_lite::ipfs::graphsync::ResponseStatusCode;
        /// The vendored Graphsync surface only re-exports Subscription at
        /// ITS namespace scope (sgns::ipfs_lite::...), which unqualified
        /// lookup from sgns::crdt cannot see - alias it here exactly the
        /// way the production GraphsyncDAGSyncer header does.
        using Subscription             = libp2p::protocol::Subscription;

        FakeGraphsync() = default;

        /// @brief Neutralizes held callbacks so a test ending mid-script
        ///        cannot fire into a dead fixture.
        /// @note The production callbacks capture weak_from_this() of the
        ///       dagsyncer (no-op after its destruction); clearing under the
        ///       state mutex is defense-in-depth for scripted callbacks.
        ~FakeGraphsync() override;

        // ---- Graphsync interface (the four vendored virtuals) ----

        /// @brief Captures the BlockCallback (what StartSync installs).
        /// @note The captured callback is what deliverBlock fires from the
        ///       test thread; the production callback lambda is
        ///       thread-safe by design (weak_from_this + mutex-guarded
        ///       state).
        void start( std::shared_ptr<ipfs_lite::ipfs::merkledag::MerkleDagService> service,
                    BlockCallback                                            callback ) override;

        /// @brief No-op (the dagsyncer calls it from StopSync).
        void stop() override;

        /// @brief Serves the scripted request-state map.
        /// @return the scripted state, or a REQUEST_NOT_FOUND-shaped failure
        ///         on miss (mirrors GraphsyncImpl::getRequestState).
        IPFS::outcome::result<RequestState> getRequestState( const CID &root_cid ) const override;

        /// @brief Logs the attempt and either rejects synchronously
        ///        (reject_next armed) or arms the request IN_PROGRESS with
        ///        its callback retained for later scripting.
        /// @return a default-constructed Subscription (the vendored
        ///         Subscription has a public default ctor; the fake's
        ///         subscription lifetime is a no-op).
        Subscription makeRequest( const libp2p::peer::PeerId                               &peer,
                                  boost::optional<std::vector<libp2p::multi::Multiaddress>> address,
                                  const CID                                                &root_cid,
                                  gsl::span<const uint8_t>                                  selector,
                                  const std::vector<Extension>                             &extensions,
                                  RequestProgressCallback                                   callback ) override;

        // ---- Test-only scripting surface ----

        /// @brief Deliver a block for @p cid by invoking the captured
        ///        BlockCallback from the calling (test) thread.
        /// @note The exact SC#1 zombie vector: may be fired long after the
        ///       fetch attempt abandoned (the entry stays armed).
        void deliverBlock( const CID &cid, common::Buffer data );

        /// @brief Mark the LATEST request for @p cid COMPLETED and fire its
        ///        terminal notify with RS_FULL_CONTENT (the success terminal).
        void completeRequest( const CID &cid );

        /// @brief Mark the LATEST request for @p cid FAILED and fire its
        ///        terminal notify with @p code.
        /// @note FAILED state + terminal notify is what routes the dagsyncer
        ///       into its blacklist / CID-failure branches.
        void failRequest( const CID &cid, ResponseStatusCode code );

        /// @brief Fire a terminal notify from the OLDEST still-held callback
        ///        for @p cid - a late signal belonging to an older attempt
        ///        racing a newer arm (the stale-generation teardown hazard
        ///        VEND-02's generation guard exists for).
        /// @note Does NOT touch the scripted state map: the older attempt is
        ///       no longer tracked (mirrors a notify arriving after the
        ///       vendored cleanup sweep erased the tracked entry).
        void failStaleRequest( const CID &cid, ResponseStatusCode code );

        /// @brief Arm the NEXT makeRequest to be rejected synchronously with
        ///        RS_REJECTED_LOCALLY (one-shot).
        /// @note Faithful to the vendored rejection: the callback fires, the
        ///       request is NOT tracked, and a valid Subscription is still
        ///       returned.
        void setRejectNext();

        /// @brief Script the request state for @p cid directly (no request
        ///        issued) - the pre-check observation input.
        /// @note Lets a test arm an IN_PROGRESS zombie state before the
        ///       first getNode (InFlightBlockedFailsFastWithoutBlame).
        void setRequestState( const CID &cid, RequestState state );

        /// @brief Erase the tracked state for @p cid WITHOUT firing any
        ///        notify - a silent cleanup sweep.
        /// @note Simulates the vendored cleanup erasing a tracked request
        ///       whose terminal notify never arrives (the wait-loop
        ///       "Request state not found" path, and the precondition for
        ///       scripting a stale-generation race).
        void silentCleanup( const CID &cid );

        /// @brief Snapshot of (peer, root_cid) makeRequest calls in call order.
        /// @note Ordering assertions (A attempted before B) read this.
        std::vector<std::pair<libp2p::peer::PeerId, CID>> requestLog() const;

    private:
        /// Fire and drop the newest retained callback for @p cid with @p code.
        void notifyNewest( const CID &cid, ResponseStatusCode code );

        /// Fire and drop the oldest retained callback for @p cid with @p code.
        void notifyOldest( const CID &cid, ResponseStatusCode code );

        mutable std::mutex state_mutex_;
        BlockCallback      block_callback_;  ///< captured by start()
        std::vector<std::pair<libp2p::peer::PeerId, CID>> request_log_;
        /// Retained progress callbacks per CID, oldest first: the scripting
        /// surface for terminal notifies (newest = current attempt).
        std::map<CID, std::vector<RequestProgressCallback>> callbacks_;
        /// Scripted tracked-request states per CID.
        std::map<CID, RequestState> request_states_;
        bool reject_next_ = false;
    };
} // namespace sgns::crdt

#endif // SUPERGENIUS_TEST_GRAPHSYNC_FAKE_GRAPHSYNC_HPP
