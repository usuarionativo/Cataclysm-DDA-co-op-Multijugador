#include "net_server.h"
#include "net_protocol.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <chrono>
#include <thread>

static volatile bool g_running = true;

static void handle_sigint( int ) {
    g_running = false;
}

static void print_usage( const char *prog ) {
    printf( "Usage: %s [--port PORT] [--players MAX]\n", prog );
    printf( "  --port     UDP port to listen on   (default: %u)\n", NET_DEFAULT_PORT );
    printf( "  --players  Max simultaneous players (default: %d)\n", NET_MAX_CLIENTS );
    printf( "\nExample:\n  %s --port 7777 --players 4\n", prog );
}

int main( int argc, char *argv[] ) {
    uint16_t port       = NET_DEFAULT_PORT;
    int      max_players = NET_MAX_CLIENTS;

    for( int i = 1; i < argc; ++i ) {
        if( std::strcmp( argv[i], "--port" ) == 0 && i + 1 < argc ) {
            port = static_cast<uint16_t>( std::atoi( argv[++i] ) );
        } else if( std::strcmp( argv[i], "--players" ) == 0 && i + 1 < argc ) {
            max_players = std::atoi( argv[++i] );
        } else if( std::strcmp( argv[i], "--help" ) == 0 ||
                   std::strcmp( argv[i], "-h" ) == 0 ) {
            print_usage( argv[0] );
            return 0;
        }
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
