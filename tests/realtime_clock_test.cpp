#include <chrono>

#include "cata_catch.h"
#include "realtime_clock.h"

TEST_CASE( "realtime_clock", "[server_clock]" )
{
    using namespace std::chrono_literals;
    const realtime_clock::time_point t0 = realtime_clock::time_point{} + 1000s;
    realtime_clock clk;

    SECTION( "no_due_before_period" ) {
        clk.start( t0 );
        CHECK_FALSE( clk.due( t0 + 999ms ) );
    }

    SECTION( "due_exactly_once_at_period" ) {
        clk.start( t0 );
        CHECK( clk.due( t0 + 1000ms ) );
        CHECK_FALSE( clk.due( t0 + 1000ms ) );
    }

    SECTION( "keeps_cadence_when_slightly_late" ) {
        clk.start( t0 );
        CHECK( clk.due( t0 + 1300ms ) );
        CHECK_FALSE( clk.due( t0 + 1999ms ) );
        CHECK( clk.due( t0 + 2000ms ) );
    }

    SECTION( "no_burst_after_long_stall" ) {
        clk.start( t0 );
        CHECK( clk.due( t0 + 5000ms ) );
        CHECK_FALSE( clk.due( t0 + 5001ms ) );
        CHECK_FALSE( clk.due( t0 + 5999ms ) );
        CHECK( clk.due( t0 + 6000ms ) );
    }

    SECTION( "backward_clock_is_safe" ) {
        clk.start( t0 + 10s );
        CHECK_FALSE( clk.due( t0 ) );
        CHECK( clk.until_next( t0 ) <= 1000ms );
        CHECK( clk.until_next( t0 ) >= 0ms );
    }

    SECTION( "until_next_never_negative" ) {
        clk.start( t0 );
        CHECK( clk.until_next( t0 + 5000ms ) == 0ms );
    }
}
