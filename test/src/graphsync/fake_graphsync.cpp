/**
 * @file       fake_graphsync.cpp
 * @brief      Implementation of the Graphsync test double.
 */

#include "fake_graphsync.hpp"

#include <boost/system/error_code.hpp>
#include <utility>

namespace sgns::crdt
{
    FakeGraphsync::~FakeGraphsync()
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        block_callback_ = nullptr;
        callbacks_.clear();
    }

    void FakeGraphsync::start( std::shared_ptr<ipfs_lite::ipfs::merkledag::MerkleDagService> /*service*/,
                               BlockCallback                                            callback )
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        block_callback_ = std::move( callback );
    }

    void FakeGraphsync::stop()
    {
        // No-op: the dagsyncer calls this from StopSync; cancelling held
        // callbacks here would break zombie late-delivery scripting.
    }

    IPFS::outcome::result<FakeGraphsync::RequestState> FakeGraphsync::getRequestState( const CID &root_cid ) const
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        if ( auto it = request_states_.find( root_cid ); it != request_states_.end() )
        {
            return it->second;
        }
        // Mirrors GraphsyncImpl::REQUEST_NOT_FOUND; the dagsyncer's wait
        // loop only inspects the error's presence.
        return IPFS::outcome::failure( boost::system::error_code{} );
    }

    // The LEADING return type of an out-of-line member definition is looked
    // up in the enclosing namespace (sgns::crdt), not class scope - spell it
    // through the class alias, mirroring the production impl's qualified
    // ipfs_lite::ipfs::graphsync::Subscription return type.
    FakeGraphsync::Subscription FakeGraphsync::makeRequest( const libp2p::peer::PeerId                               &peer,
                                             boost::optional<std::vector<libp2p::multi::Multiaddress>> /*address*/,
                                             const CID                                                &root_cid,
                                             gsl::span<const uint8_t>                                  /*selector*/,
                                             const std::vector<Extension>                             &/*extensions*/,
                                             RequestProgressCallback                                   callback )
    {
        RequestProgressCallback reject_notify;
        {
            std::lock_guard<std::mutex> lock( state_mutex_ );
            request_log_.emplace_back( peer, root_cid );
            if ( reject_next_ )
            {
                // Faithful rejection: the vendored layer returns a valid
                // Subscription, notifies RS_REJECTED_LOCALLY (the production
                // async notify simulated synchronously from the calling
                // thread - SetRequestStatus is mutex-guarded and safe), and
                // NEVER tracks the request.
                reject_next_ = false;
                reject_notify = std::move( callback );
            }
            else
            {
                // Accepted: tracked IN_PROGRESS, callback retained for later
                // scripting (completeRequest / failRequest / failStaleRequest).
                callbacks_[root_cid].push_back( std::move( callback ) );
                request_states_[root_cid] = RequestState::IN_PROGRESS;
            }
        }
        if ( reject_notify )
        {
            reject_notify( ResponseStatusCode::RS_REJECTED_LOCALLY, {} );
        }
        return Subscription{};
    }

    void FakeGraphsync::deliverBlock( const CID &cid, common::Buffer data )
    {
        BlockCallback callback;
        {
            std::lock_guard<std::mutex> lock( state_mutex_ );
            callback = block_callback_;
        }
        if ( callback )
        {
            // Invoked from the test thread: the production callback lambda
            // is thread-safe by design (weak_from_this + mutex-guarded
            // state), exactly as the libp2p io thread would call it.
            callback( cid, std::move( data ) );
        }
    }

    void FakeGraphsync::completeRequest( const CID &cid )
    {
        {
            std::lock_guard<std::mutex> lock( state_mutex_ );
            request_states_[cid] = RequestState::COMPLETED;
        }
        notifyNewest( cid, ResponseStatusCode::RS_FULL_CONTENT );
    }

    void FakeGraphsync::failRequest( const CID &cid, ResponseStatusCode code )
    {
        {
            std::lock_guard<std::mutex> lock( state_mutex_ );
            request_states_[cid] = RequestState::FAILED;
        }
        notifyNewest( cid, code );
    }

    void FakeGraphsync::failStaleRequest( const CID &cid, ResponseStatusCode code )
    {
        notifyOldest( cid, code );
    }

    void FakeGraphsync::setRejectNext()
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        reject_next_ = true;
    }

    void FakeGraphsync::setRequestState( const CID &cid, RequestState state )
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        request_states_[cid] = state;
    }

    void FakeGraphsync::silentCleanup( const CID &cid )
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        request_states_.erase( cid );
    }

    std::vector<std::pair<libp2p::peer::PeerId, CID>> FakeGraphsync::requestLog() const
    {
        std::lock_guard<std::mutex> lock( state_mutex_ );
        return request_log_;
    }

    void FakeGraphsync::notifyNewest( const CID &cid, ResponseStatusCode code )
    {
        RequestProgressCallback callback;
        {
            std::lock_guard<std::mutex> lock( state_mutex_ );
            if ( auto it = callbacks_.find( cid ); it != callbacks_.end() && !it->second.empty() )
            {
                callback = std::move( it->second.back() );
                it->second.pop_back();
                if ( it->second.empty() )
                {
                    callbacks_.erase( it );
                }
            }
        }
        if ( callback )
        {
            callback( code, {} );
        }
    }

    void FakeGraphsync::notifyOldest( const CID &cid, ResponseStatusCode code )
    {
        RequestProgressCallback callback;
        {
            std::lock_guard<std::mutex> lock( state_mutex_ );
            if ( auto it = callbacks_.find( cid ); it != callbacks_.end() && !it->second.empty() )
            {
                callback = std::move( it->second.front() );
                it->second.erase( it->second.begin() );
                if ( it->second.empty() )
                {
                    callbacks_.erase( it );
                }
            }
        }
        if ( callback )
        {
            callback( code, {} );
        }
    }
} // namespace sgns::crdt
