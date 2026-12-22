/**
 * @file       manual_clock.hpp
 * @brief      Test-only steady-clock source for the SteadyClockFn seam.
 *
 * Injected through GraphsyncDAGSyncer's trailing constructor parameter
 * (D-06/D-07) so per-peer stats recency (last_serve / last_dial_failure)
 * and later decay/idle-horizon logic are hermetic and deterministic.
 * Fixed epoch base - never steady_clock::now()/system_clock::now() - the
 * price_manager_test.cpp kEpochBase pattern. Guarded by its own small mutex
 * because the DAG worker thread (and, in later plans, the health rollup)
 * may read it from another thread.
 */

#ifndef SUPERGENIUS_TEST_GRAPHSYNC_MANUAL_CLOCK_HPP
#define SUPERGENIUS_TEST_GRAPHSYNC_MANUAL_CLOCK_HPP

#include "crdt/graphsync_dagsyncer.hpp"

#include <chrono>
#include <mutex>

namespace sgns::crdt
{
    class ManualClock
    {
    public:
        ManualClock() : now_( kEpochBase ) {}

        /// @brief Current time (thread-safe).
        /// @return the scripted time point.
        std::chrono::steady_clock::time_point now() const
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            return now_;
        }

        /// @brief Advance the clock by @p by (test-only scripting).
        /// @param by duration to add to the current time.
        void advance( std::chrono::steady_clock::duration by )
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            now_ += by;
        }

        /// @brief SteadyClockFn-compatible callable bound to this clock.
        /// @return a std::function that reads this clock under its mutex.
        /// @note The returned callable shares this clock's lifetime; the
        ///       fixture owning both outlives the dagsyncer it is injected
        ///       into.
        GraphsyncDAGSyncer::SteadyClockFn toFn() const
        {
            return [this]() { return this->now(); };
        }

    private:
        /// Fixed, arbitrary epoch base so all timestamp arithmetic is
        /// hermetic (never a real clock read).
        static constexpr std::chrono::steady_clock::time_point kEpochBase{};

        mutable std::mutex                     mutex_;
        std::chrono::steady_clock::time_point  now_;
    };
} // namespace sgns::crdt

#endif // SUPERGENIUS_TEST_GRAPHSYNC_MANUAL_CLOCK_HPP
