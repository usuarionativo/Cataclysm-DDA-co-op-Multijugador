#include "net_server.h"
#include "net_protocol.h"
#include "calendar.h"
#include "realtime_clock.h"
#include "server_headless.h"
#include "server_world_step.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <chrono>
#include <exception>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include "platform_win.h"
#endif

// Set to 0 by the signal handler; the main loop checks it between steps.
static volatile std::sig_atomic_t g_running = 1;

// Async-signal-safe: only stores to a sig_atomic_t and re-arms the handler
// (the Windows CRT resets it to SIG_DFL before calling it).
static void handle_sigint( int sig ) {
    g_running = 0;
    std::signal( sig, handle_sigint );
}

static void print_usage( const char *prog ) {
    printf( "Usage: %s --world NAME [--create-world] [--autosave-minutes N] [--port PORT]"
            " [--players MAX] [--user-dir DIR]\n"
            "       %s --list-worlds [--user-dir DIR]\n"
            "       %s --headless-selftest | --world-selftest [--user-dir DIR]\n",
            prog, prog, prog );
    printf( "  --world             World to run (required unless --list-worlds)\n" );
    printf( "  --create-world      Create the world if it does not exist\n" );
    printf( "  --list-worlds       Print the worlds under --user-dir and exit\n" );
    printf( "  --autosave-minutes  Real-time minutes between autosaves, 0 = off (default: 10)\n" );
    printf( "  --port              UDP port to listen on   (default: %u)\n", NET_DEFAULT_PORT );
    printf( "  --players           Max simultaneous players (default: %d)\n", NET_MAX_CLIENTS );
    printf( "  --user-dir          Engine user/save directory (default: ./server_user_dir/)\n" );
    printf( "  --headless-selftest Boot the engine headless, run the gate checks and exit\n" );
    printf( "  --world-selftest    Boot headless, run 180 world turns (zombie test) and exit\n" );
    printf( "\nExample:\n  %s --world Coop --create-world --port 7777 --players 4\n", prog );
}

// Prints a line and flushes it, so log files redirected from stdout stay current.
static void log_line( const std::string &line ) {
    std::printf( "%s\n", line.c_str() );
    std::fflush( stdout );
}

// The only way out once boot() has been attempted (after the world lock).
// Order: save (once) -> NetServer::stop -> unlock -> engine shutdown -> flush
// -> _Exit. Returning from main would run the engine's static destructors,
// which segfault after a full data load on this platform (Ruling 9).
[[noreturn]] static void finish( int rc, bool do_save, NetServer *server ) {
    if( do_save ) {
        log_line( "[server] saving world..." );
        std::string err;
        if( server_headless::save_world( err ) ) {
            log_line( "[server] world saved" );
        } else {
            std::fprintf( stderr, "[server] save failed: %s\n", err.c_str() );
            rc = 1;
        }
    }
    if( server != nullptr ) {
        server->stop();
    }
    server_headless::unlock_world();
    server_headless::shutdown();
    log_line( "[server] exit code " + std::to_string( rc ) );
    std::fflush( stdout );
    std::fflush( stderr );
    std::_Exit( rc );
}

int main( int argc, char *argv[] ) {
    uint16_t port       = NET_DEFAULT_PORT;
    int      max_players = NET_MAX_CLIENTS;
    std::string user_dir = "./server_user_dir/";
    std::string world_name;
    bool create_world = false;
    bool list_worlds = false;
    int autosave_minutes = 10;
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
        } else if( std::strcmp( argv[i], "--world" ) == 0 && i + 1 < argc ) {
            world_name = argv[++i];
        } else if( std::strcmp( argv[i], "--create-world" ) == 0 ) {
            create_world = true;
        } else if( std::strcmp( argv[i], "--list-worlds" ) == 0 ) {
            list_worlds = true;
        } else if( std::strcmp( argv[i], "--autosave-minutes" ) == 0 && i + 1 < argc ) {
            autosave_minutes = std::max( 0, std::atoi( argv[++i] ) );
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
        } else {
            std::fprintf( stderr, "Unknown or incomplete argument: %s\n\n", argv[i] );
            print_usage( argv[0] );
            return 2;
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

    if( list_worlds ) {
        // Only scans the save directory; the engine is not booted.
        const std::vector<std::string> worlds = server_headless::list_worlds( user_dir );
        for( const std::string &w : worlds ) {
            printf( "%s\n", w.c_str() );
        }
        if( worlds.empty() ) {
            std::fprintf( stderr, "(no worlds in %ssave/)\n", user_dir.c_str() );
        }
        return 0;
    }

    if( world_name.empty() ) {
        std::fprintf( stderr, "--world NAME is required (use --list-worlds to see them)\n\n" );
        print_usage( argv[0] );
        return 2;
    }

    // Checked here too (boot() checks it as well) so this failure returns
    // normally, before any engine state exists.
    std::error_code ec;
    if( !std::filesystem::is_directory( "data", ec ) ) {
        std::fprintf( stderr, "data/ directory not found (run from the repo root)\n" );
        return 1;
    }

#if defined(_WIN32)
    // A process started in a new process group (CREATE_NEW_PROCESS_GROUP, as
    // MSYS2/Cygwin shells and some launchers do) inherits "ignore Ctrl+C", so
    // Ctrl+C would never reach the SIGINT handler. Restore normal processing.
    SetConsoleCtrlHandler( nullptr, FALSE );
#endif
    std::signal( SIGINT,  handle_sigint );
    std::signal( SIGTERM, handle_sigint );
#if defined(SIGBREAK)
    // Windows: Ctrl+Break (CTRL_BREAK_EVENT) also stops the server cleanly.
    std::signal( SIGBREAK, handle_sigint );
#endif

    log_line( "=== Cataclysm-DDA Co-op Server ===" );
    log_line( "Protocol version: " + std::to_string( NET_PROTOCOL_VERSION ) );
    // Lock before boot() so a second server is refused before it touches any
    // shared state (see lock_world). The engine is not booted yet, so these
    // failures return normally; nothing to save (the world may belong to
    // another running server) and no lock is held.
    std::string err;
    if( !server_headless::lock_world( user_dir, world_name, create_world, err ) ) {
        std::fprintf( stderr, "[server] %s\n", err.c_str() );
        std::fflush( stderr );
        return 1;
    }

    log_line( "[server] world locked; booting engine, world '" + world_name + "'..." );

    if( !server_headless::boot( world_name, user_dir, create_world, err ) ) {
        std::fprintf( stderr, "[server] boot failed: %s\n", err.c_str() );
        finish( 1, false, nullptr );
    }

    NetServer server;
    server.on_connect( []( const NetClientInfo & c ) {
        log_line( "[event] New player slot " + std::to_string( c.id ) + " from " + c.address +
                  "  (total: waiting for handshake)" );
    } );
    server.on_disconnect( []( uint32_t id ) {
        log_line( "[event] Player " + std::to_string( id ) + " left the game" );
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
        std::fprintf( stderr, "[server] failed to start network server. Is port %u already in use?\n",
                      port );
        finish( 1, true, nullptr );
    }

    log_line( "[server] world '" + world_name + "' turn=" +
              std::to_string( to_turn<int>( calendar::turn ) ) + " autosave_minutes=" +
              std::to_string( autosave_minutes ) );
    log_line( "Server ready — press Ctrl+C to stop" );

    using wall_clock = std::chrono::steady_clock;
    const std::chrono::seconds heartbeat_period( 10 );
    const std::chrono::minutes autosave_period( autosave_minutes );
    constexpr int max_consecutive_step_errors = 5;

    realtime_clock clock;
    clock.start( wall_clock::now() );
    wall_clock::time_point last_heartbeat = wall_clock::now();
    wall_clock::time_point last_autosave = last_heartbeat;
    double window_step_ms_sum = 0.0;
    double window_step_ms_max = 0.0;
    int window_steps = 0;
    int consecutive_step_errors = 0;
    int rc = 0;

    while( g_running ) {
        server.poll( 0 );

        wall_clock::time_point now = wall_clock::now();
        if( clock.due( now ) ) {
            const wall_clock::time_point step_start = wall_clock::now();
            bool ok = false;
            std::string step_err;
            try {
                if( !server_world::step() ) {
                    log_line( "[server] the engine reported game over; shutting down" );
                    break;
                }
                ok = true;
            } catch( const std::exception &e ) {
                step_err = e.what();
            } catch( ... ) {
                step_err = "unknown exception";
            }
            const double step_ms = std::chrono::duration<double, std::milli>(
                                       wall_clock::now() - step_start ).count();
            if( ok ) {
                consecutive_step_errors = 0;
                window_step_ms_sum += step_ms;
                window_step_ms_max = std::max( window_step_ms_max, step_ms );
                ++window_steps;
            } else {
                log_line( "[server] step error: " + step_err );
                if( ++consecutive_step_errors >= max_consecutive_step_errors ) {
                    log_line( "[server] " + std::to_string( consecutive_step_errors ) +
                              " consecutive step errors; shutting down" );
                    rc = 1;
                    break;
                }
            }

            now = wall_clock::now();
            if( autosave_minutes > 0 && now - last_autosave >= autosave_period ) {
                last_autosave = now;
                std::string save_err;
                if( server_headless::save_world( save_err ) ) {
                    log_line( "[server] autosave OK turn=" +
                              std::to_string( to_turn<int>( calendar::turn ) ) );
                } else {
                    log_line( "[server] autosave failed: " + save_err );
                }
            }
        }

        now = wall_clock::now();
        if( now - last_heartbeat >= heartbeat_period ) {
            last_heartbeat = now;
            char line[160];
            std::snprintf( line, sizeof( line ),
                           "[server] turn=%d clients=%d avg_step_ms=%.1f max_step_ms=%.1f",
                           to_turn<int>( calendar::turn ), server.client_count(),
                           window_steps > 0 ? window_step_ms_sum / window_steps : 0.0,
                           window_step_ms_max );
            log_line( line );
            window_step_ms_sum = 0.0;
            window_step_ms_max = 0.0;
            window_steps = 0;
        }

        const std::chrono::milliseconds sleep_for = std::min( clock.until_next( wall_clock::now() ),
                std::chrono::milliseconds( 10 ) );
        if( sleep_for.count() > 0 ) {
            std::this_thread::sleep_for( sleep_for );
        }
    }

    log_line( "[server] shutting down..." );
    finish( rc, true, &server );
}
