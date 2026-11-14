#pragma once
#ifndef CATA_SRC_REALTIME_CLOCK_H
#define CATA_SRC_REALTIME_CLOCK_H

#include <chrono>

// Fixed-cadence wall-clock ticker for the dedicated server: one step per
// `period`. Pure logic (time is passed in), so it is deterministic to test.
class realtime_clock
{
    public:
        using time_point = std::chrono::steady_clock::time_point;

        explicit realtime_clock( std::chrono::milliseconds period = std::chrono::milliseconds( 1000 ) )
            : period_( period ) {}

        // The first step is due at now + period.
        void start( time_point now ) {
            next_ = now + period_;
        }

        // Returns true at most once per call and reschedules. A lag smaller than
        // one period keeps the cadence; a larger one resets to now + period so
        // there is no catch-up burst.
        bool due( time_point now ) {
            if( now < next_ ) {
                return false;
            }
            if( now - next_ < period_ ) {
                next_ += period_;
            } else {
                next_ = now + period_;
            }
            return true;
        }

        // Time until the next step: never negative, never more than one period.
        std::chrono::milliseconds until_next( time_point now ) const {
            if( now >= next_ ) {
                return std::chrono::milliseconds( 0 );
            }
            const std::chrono::milliseconds left =
                std::chrono::duration_cast<std::chrono::milliseconds>( next_ - now );
            return left > period_ ? period_ : left;
        }

    private:
        std::chrono::milliseconds period_;
        time_point next_{};
};

#endif // CATA_SRC_REALTIME_CLOCK_H
