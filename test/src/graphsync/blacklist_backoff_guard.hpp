/**
 * @file       blacklist_backoff_guard.hpp
 * @brief      RAII guard for the process-global blacklist-backoff test seam.
 *
 * Extracts the inline guard pair used by
 * multi_node_finality_fault_test.cpp:1618-1633 for the exact same
 * GraphsyncDAGSyncer::SetBlacklistBackoffTimeoutForTest seam. Roadmap
 * constraint: the seam is process-global state, so any test that overrides
 * it MUST RAII-guard the override so later tests in the same binary (and
 * parallel fixtures) inherit no compressed backoff - the destructor
 * restores 0, the documented "production defaults" value.
 */

#ifndef SUPERGENIUS_TEST_GRAPHSYNC_BLACKLIST_BACKOFF_GUARD_HPP
#define SUPERGENIUS_TEST_GRAPHSYNC_BLACKLIST_BACKOFF_GUARD_HPP

#include "crdt/graphsync_dagsyncer.hpp"

#include <cstdint>

namespace sgns::crdt
{
    class BlacklistBackoffGuard
    {
    public:
        /// @brief Apply @p override_ms for the guard's lifetime (0 would
        ///        restore production defaults immediately - never useful).
        /// @param override_ms flat backoff timeout in MILLISECONDS.
        explicit BlacklistBackoffGuard( uint64_t override_ms )
        {
            GraphsyncDAGSyncer::SetBlacklistBackoffTimeoutForTest( override_ms );
        }

        /// @brief Restore production defaults on every exit path (including
        ///        ASSERT fatalities).
        ~BlacklistBackoffGuard()
        {
            GraphsyncDAGSyncer::SetBlacklistBackoffTimeoutForTest( 0 );
        }

        BlacklistBackoffGuard( const BlacklistBackoffGuard & )            = delete;
        BlacklistBackoffGuard &operator=( const BlacklistBackoffGuard & ) = delete;
        BlacklistBackoffGuard( BlacklistBackoffGuard && )                 = delete;
        BlacklistBackoffGuard &operator=( BlacklistBackoffGuard && )      = delete;
    };
} // namespace sgns::crdt

#endif // SUPERGENIUS_TEST_GRAPHSYNC_BLACKLIST_BACKOFF_GUARD_HPP
