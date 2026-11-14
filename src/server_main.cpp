#include "net_server.h"
#include "net_protocol.h"
#include "server_headless.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <chrono>
#include <string>
#include <thread>

static volatile bool g_running = true;

static void handle_sigint( int ) {
    g_running = false;
}

static void print_usage( const char *prog ) {
    printf( "Usage: %s [--port PORT] [--players MAX] [--user-dir DIR] [--headless-selftest]"
            " [--world-selftest]\n", prog );
    printf( "  --port              UDP port to listen on   (default: %u)\n", NET_DEFAULT_PORT );
    printf( "  --players           Max simultaneous players (default: %d)\n", NET_MAX_CLIENTS );
    printf( "  --user-dir          Engine user/save directory (default: ./server_user_dir/)\n" );
    printf( "  --headless-selftest Boot the engine headless, run the gate checks and exit\n" );
    printf( "  --world-selftest    Boot headless, run 180 world turns (zombie test) and exit\n" );
    printf( "\nExample:\n  %s --port 7777 --players 4\n", prog );
}

int main( int argc, char *argv[] ) {
    uint16_t port       = NET_DEFAULT_PORT;
    int      max_players = NET_MAX_CLIENTS;
    std::string user_dir = "./server_user_dir/";
    bool headless_selftest = false;
    bool selftest_phase2 = false;
    bool world_selftest = false;
    int expect_turn = 0;

    for( int i = 1; i < argc; ++i ) {
        if( std::strcmp( argv[i], "--port" ) == 0 && i + 1 < argc ) {
            port = static_cast<uint16_t>( std::atoi( argv[++i] ) );
        } else if( std::strcmp( argv[i], "--players" ) == 0 && i + 1 < argc ) {
            max_players = std::atoi( argv[++i] );
        } else if( std::strcmp( argv[i], "--user-dir" ) == 0 && i + 1 < argc ) {
            user_dir = argv[++i];
        } else if( std::strcmp( argv[i], "--headless-selftest" ) == 0 ) {
            headless_selftest = true;
        } else if( std::strcmp( argv[i], "--headless-selftest-phase2" ) == 0 ) {
            // Internal: launched by --headless-selftest itself.
            selftest_phase2 = true;
        } else if( std::strcmp( argv[i], "--world-selftest" ) == 0 ) {
            world_selftest = true;
        } else if( std::strcmp( argv[i], "--expect-turn" ) == 0 && i + 1 < argc ) {
            expect_turn = std::atoi( argv[++i] );
        } else if( std::strcmp( argv[i], "--help" ) == 0 ||
                   std::strcmp( argv[i], "-h" ) == 0 ) {
            print_usage( argv[0] );
            return 0;
        }
    }

    if( !user_dir.empty() && user_dir.back() == '\\' ) {
        user_dir.back() = '/';
    }
    if( user_dir.empty() || user_dir.back() != '/' ) {
        user_dir += '/';
    }

    if( headless_selftest || selftest_phase2 || world_selftest ) {
        int rc = 0;
        if( selftest_phase2 ) {
            rc = server_headless::run_selftest_phase2( user_dir, expect_turn );
        } else if( headless_selftest ) {
            rc = server_headless::run_selftest( user_dir, argv[0] );
        } else {
            rc = server_headless::run_world_selftest( user_dir );
        }
        // The selftest already shut the engine down. Skip static
        // destructors: after a full data load the engine's static teardown
        // segfaults on this platform (see task-1 report).
        std::fflush( nullptr );
        std::_Exit( rc );
    }

    std::signal( SIGINT,  handle_sigint );
    std::signal( SIGTERM, handle_sigint );

    printf( "=== Cataclysm-DDA Co-op Server (Phase 1) ===\n" );
    printf( "Protocol version: %u\n", NET_PROTOCOL_VERSION );

    NetServer server;
    server.on_connect( []( const NetClientInfo &c ) {
        printf( "[event] New player slot %u from %s  (total: waiting for handshake)\n",
                c.id, c.address.c_str() );
    } );
    server.on_disconnect( []( uint32_t id ) {
        printf( "[event] Player %u left the game\n", id );
    } );
    server.on_message( [&server]( uint32_t id, const uint8_t *data, size_t len ) {
        if( len < sizeof( NetHeader ) ) {
            return;
        }
        const auto *hdr = reinterpret_cast<const NetHeader *>( data );
        if( hdr->type == NetMsgType::PLAYER_STATE && len >= sizeof( NetPlayerState ) ) {
            // Relay this player's state to every OTHER connected client
            server.broadcast_except( id, data, len, false );
        }
    } );

    if( !server.start( port, max_players ) ) {
        fprintf( stderr, "Failed to start server. Is port %u already in use?\n", port );
        return 1;
    }

    printf( "Server ready — press Ctrl+C to stop\n\n" );

    using namespace std::chrono_literals;
    while( g_running ) {
        server.poll( 10 );
        std::this_thread::sleep_for( 5ms );
    }

    printf( "\nShutting down...\n" );
    server.stop();
    return 0;
}
