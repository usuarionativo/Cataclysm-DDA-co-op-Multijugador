#include "net_server.h"
#include "net_protocol.h"
#include "calendar.h"
#include "realtime_clock.h"
#include "server_headless.h"
#include "server_world_step.h"
#if defined(CATA_SERVER_DB)
#include "server_admission.h"
#include "server_characters.h"
#include "server_db.h"
#include "server_persistence.h"
#include "server_ticket.h"
#include <memory>
#endif
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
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

// Why the server was asked to stop (logged by the main loop).
enum stop_reason : int {
    stop_none = 0,
    stop_sigint,
    stop_sigterm,
    stop_sigbreak,
    stop_sighup,
    stop_console_close,
    stop_logoff,
    stop_system_shutdown,
    stop_test_hook,
};

// Lock-free atomics are async-signal-safe (C++17), and also visible to the
// Windows console-control thread.
static std::atomic<int> g_running{ 1 };
static std::atomic<int> g_stop_reason{ stop_none };
// Set by finish() right before _Exit; the console handler waits for it.
static std::atomic<int> g_exit_ready{ 0 };
static_assert( std::atomic<int>::is_always_lock_free, "signal handlers need lock-free atomics" );

static void request_stop( int reason ) {
    int expected = stop_none;
    g_stop_reason.compare_exchange_strong( expected, reason );
    g_running.store( 0 );
}

// Async-signal-safe: only stores to lock-free atomics and re-arms the handler
// (the Windows CRT resets it to SIG_DFL before calling it).
static void handle_sigint( int sig ) {
    int reason = stop_sigint;
    if( sig == SIGTERM ) {
        reason = stop_sigterm;
    }
#if defined(SIGBREAK)
    if( sig == SIGBREAK ) {
        reason = stop_sigbreak;
    }
#endif
#if defined(SIGHUP)
    if( sig == SIGHUP ) {
        reason = stop_sighup;
    }
#endif
    request_stop( reason );
    std::signal( sig, handle_sigint );
}

static const char *stop_reason_name( int reason ) {
    switch( reason ) {
        case stop_sigint:
            return "SIGINT / Ctrl+C";
        case stop_sigterm:
            return "SIGTERM";
        case stop_sigbreak:
            return "Ctrl+Break";
        case stop_sighup:
            return "SIGHUP";
        case stop_console_close:
            return "console window closed";
        case stop_logoff:
            return "user logoff";
        case stop_system_shutdown:
            return "system shutdown";
        case stop_test_hook:
            return "test hook stop (--persistence-test-hooks)";
        default:
            return "unknown";
    }
}

#if defined(_WIN32)
// Runs on a thread Windows creates for each console event. The CRT maps only
// Ctrl+C / Ctrl+Break to signals; closing the console window, logging off and
// shutting down would otherwise terminate the process without saving. For
// those three, Windows kills the process as soon as this routine returns (or
// after its own timeout, about 5 s), so it waits for finish() to save and
// release the lock first.
static BOOL WINAPI console_ctrl_handler( DWORD event ) {
    switch( event ) {
        case CTRL_C_EVENT:
            request_stop( stop_sigint );
            return TRUE;
        case CTRL_BREAK_EVENT:
            request_stop( stop_sigbreak );
            return TRUE;
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT: {
            request_stop( event == CTRL_CLOSE_EVENT ? stop_console_close :
                          event == CTRL_LOGOFF_EVENT ? stop_logoff : stop_system_shutdown );
            for( int waited_ms = 0; waited_ms < 5000 && g_exit_ready.load() == 0; waited_ms += 50 ) {
                Sleep( 50 );
            }
            return TRUE;
        }
        default:
            return FALSE;
    }
}
#endif

static void print_usage( const char *prog ) {
    printf( "Usage: %s --world NAME [--create-world] [--autosave-minutes N] [--port PORT]"
            " [--players MAX] [--user-dir DIR]\n"
            "       %s --list-worlds [--user-dir DIR]\n"
            "       %s --headless-selftest | --world-selftest | --zones-selftest | --zones-measure"
            " | --headless-mode-selftest [--user-dir DIR]\n",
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
    printf( "  --zones-selftest    Boot headless, run the multi-zone gate checks (save and reload\n"
            "                      of two zones in a child process included) and exit\n" );
    printf( "  --zones-measure     Boot headless, print multi-zone memory/time measurements and\n"
            "                      the zone overlap experiment ([zones-measure] lines) and exit\n" );
    printf( "  --headless-mode-selftest\n"
            "                      Boot with headless_mode (no test_mode), check debugmsg, query_yn,\n"
            "                      uilist, dispose_item and handle_all_liquid, one world step,\n"
            "                      compare the boot time with the old test_mode boot (child\n"
            "                      process) and exit. Creates/reloads the worlds\n"
            "                      \"HeadlessModeSelfTest\" and \"HeadlessModeSelfTestLegacy\": use a\n"
            "                      new --user-dir, or the boot times are skewed\n" );
    printf( "  --avatars-selftest  Boot headless (world \"AvatarsSelfTest\"), add a second avatar,\n"
            "                      check swap_avatar (nested, exceptions), remove_avatar with\n"
            "                      nested swaps, remove/recreate, a liquid spill under a swap,\n"
            "                      60 world steps with two avatars (per-avatar processing) and\n"
            "                      60 with one (same calls as before the registry), and exit\n"
            "                      (8 steps)\n" );
#if defined(CATA_SERVER_DB)
    printf( "  --db-selftest       PostgreSQL gate (DB=ON build; does not boot the engine): reads\n"
            "                      DATABASE_URL from the environment (never printed), checks the\n"
            "                      engine role's access, timeouts and reconnection, and exits\n" );
    printf( "  --db-deadline-selftest\n"
            "                      Client-side database deadlines (DB=ON build; no database, no\n"
            "                      DATABASE_URL, no engine boot): queries, connect and reconnection\n"
            "                      against toy servers on 127.0.0.1 that freeze, and exits\n" );
    printf( "  --ticket-selftest [--vectors PATH]\n"
            "                      Join-ticket gate (DB=ON build; no engine boot, no database,\n"
            "                      no network): runs every case of the gateway's vectors file\n"
            "                      (default: infra/gateway/testdata/ticket_vectors.json, relative\n"
            "                      to the CURRENT directory; an absolute PATH is accepted) and\n"
            "                      extra engine-side cases (one reads src/server_ticket.cpp, also\n"
            "                      relative to the current directory: run it from the repo root),\n"
            "                      and exits\n" );
    printf( "  --character-jsonb-spike [--spike-sabotage truncate|drop-skills]\n"
            "                      jsonb viability spike (DB=ON build): boots headless (world\n"
            "                      \"JsonbSpike\"), stores an avatar with recognisable state in\n"
            "                      the real characters table (DATABASE_URL, engine role;\n"
            "                      SPIKE_ACCOUNT_ID/SPIKE_WORLD_ID from infra/engine-spike.sh),\n"
            "                      reads it back, reloads it and compares; prints sizes and\n"
            "                      timings, and exits. Use a new --user-dir\n" );
    printf( "  --characters-selftest\n"
            "                      Character repository and async DB writer gate (DB=ON build;\n"
            "                      does not boot the engine): runs against cdda_test with the\n"
            "                      engine role (DATABASE_URL) and the CHARTEST_* fixtures of\n"
            "                      infra/engine-characters.sh, and exits\n" );
    printf( "  --admission-selftest\n"
            "                      Ticket handshake and admission gate (DB=ON build; does not\n"
            "                      boot the engine): NetServer in ticket mode on 127.0.0.1\n"
            "                      (ephemeral UDP port), test clients, cdda_test with the engine\n"
            "                      role (DATABASE_URL), TICKET_SECRET and the ADMTEST_* fixtures\n"
            "                      of infra/engine-admission.sh, and exits\n" );
    printf( "  --db --world-slug SLUG [--save-interval-sec N]\n"
            "                      Co-op server with PostgreSQL (DB=ON build): ticket admission\n"
            "                      and persistent characters. DATABASE_URL (engine role) and\n"
            "                      TICKET_SECRET come from the ENVIRONMENT only (never the command\n"
            "                      line); SLUG = worlds.slug; batch save every N turns (default 30)\n" );
    printf( "  --persistence-selftest\n"
            "                      Persistence gate (DB=ON build): launches this server twice as a\n"
            "                      child (--db, boots the engine), drives it over ENet against\n"
            "                      cdda_test (PERSTEST_* fixtures of infra/engine-persistence.sh)\n"
            "                      and exits. Use a new --user-dir\n" );
#endif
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
        std::vector<int> lost_zones;
        if( server_headless::save_world( err, &lost_zones ) ) {
            log_line( "[server] world saved" );
            // The disk is fine; zones that failed to reload are gone (only
            // possible with several server_zone zones).
            if( !lost_zones.empty() ) {
                std::fprintf( stderr, "[server] zones lost after the save: %s\n", err.c_str() );
            }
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
    g_exit_ready.store( 1 );
    std::_Exit( rc );
}

// Logs why the server is stopping, once the main thread sees the request.
static void log_stop_request() {
    log_line( std::string( "[server] shutdown requested (" ) +
              stop_reason_name( g_stop_reason.load() ) + ")" );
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
    bool zones_selftest = false;
    bool zones_phase2 = false;
    bool zones_measure = false;
    bool headless_mode_selftest = false;
    bool headless_mode_legacy_boot = false;
    bool avatars_selftest = false;
#if defined(CATA_SERVER_DB)
    bool db_selftest = false;
    bool db_deadline_selftest = false;
    bool ticket_selftest = false;
    std::string vectors_path = "infra/gateway/testdata/ticket_vectors.json";
    bool jsonb_spike = false;
    std::string spike_sabotage;
    bool characters_selftest = false;
    bool admission_selftest = false;
    bool use_db = false;
    std::string world_slug;
    int save_interval_s = 30;
    bool save_interval_given = false;
    bool persistence_selftest = false;
    bool persistence_test_hooks = false;
#endif
    int expect_turn = 0;
    std::string expect_marker;
    std::string expect_zones;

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
            // Whole number >= 0; 0 explicitly disables autosave. Anything else
            // is an argument error (atoi used to turn "abc" into 0 = off).
            const char *value = argv[++i];
            char *end = nullptr;
            errno = 0;
            const long parsed = std::strtol( value, &end, 10 );
            if( end == value || *end != '\0' || errno == ERANGE || parsed < 0 ||
                parsed > INT_MAX / 60 ) {
                std::fprintf( stderr, "Invalid --autosave-minutes value: '%s' (expected a whole "
                              "number of minutes >= 0; 0 = no autosave)\n\n", value );
                print_usage( argv[0] );
                return 2;
            }
            autosave_minutes = static_cast<int>( parsed );
        } else if( std::strcmp( argv[i], "--headless-selftest" ) == 0 ) {
            headless_selftest = true;
        } else if( std::strcmp( argv[i], "--headless-selftest-phase2" ) == 0 ) {
            // Internal: launched by --headless-selftest itself.
            selftest_phase2 = true;
        } else if( std::strcmp( argv[i], "--world-selftest" ) == 0 ) {
            world_selftest = true;
        } else if( std::strcmp( argv[i], "--zones-selftest" ) == 0 ) {
            zones_selftest = true;
        } else if( std::strcmp( argv[i], "--zones-measure" ) == 0 ) {
            zones_measure = true;
        } else if( std::strcmp( argv[i], "--headless-mode-selftest" ) == 0 ) {
            headless_mode_selftest = true;
        } else if( std::strcmp( argv[i], "--avatars-selftest" ) == 0 ) {
            avatars_selftest = true;
#if defined(CATA_SERVER_DB)
        } else if( std::strcmp( argv[i], "--db-selftest" ) == 0 ) {
            db_selftest = true;
        } else if( std::strcmp( argv[i], "--db-deadline-selftest" ) == 0 ) {
            db_deadline_selftest = true;
        } else if( std::strcmp( argv[i], "--ticket-selftest" ) == 0 ) {
            ticket_selftest = true;
        } else if( std::strcmp( argv[i], "--vectors" ) == 0 && i + 1 < argc ) {
            vectors_path = argv[++i];
        } else if( std::strcmp( argv[i], "--character-jsonb-spike" ) == 0 ) {
            jsonb_spike = true;
        } else if( std::strcmp( argv[i], "--spike-sabotage" ) == 0 && i + 1 < argc ) {
            spike_sabotage = argv[++i];
        } else if( std::strcmp( argv[i], "--characters-selftest" ) == 0 ) {
            characters_selftest = true;
        } else if( std::strcmp( argv[i], "--admission-selftest" ) == 0 ) {
            admission_selftest = true;
        } else if( std::strcmp( argv[i], "--db" ) == 0 ) {
            use_db = true;
        } else if( std::strcmp( argv[i], "--world-slug" ) == 0 && i + 1 < argc ) {
            world_slug = argv[++i];
        } else if( std::strcmp( argv[i], "--save-interval-sec" ) == 0 && i + 1 < argc ) {
            const char *value = argv[++i];
            char *end = nullptr;
            errno = 0;
            const long parsed = std::strtol( value, &end, 10 );
            if( end == value || *end != '\0' || errno == ERANGE || parsed < 1 || parsed > 86400 ) {
                std::fprintf( stderr, "Invalid --save-interval-sec value: '%s' (expected a whole "
                              "number of seconds between 1 and 86400)\n\n", value );
                print_usage( argv[0] );
                return 2;
            }
            save_interval_s = static_cast<int>( parsed );
            save_interval_given = true;
        } else if( std::strcmp( argv[i], "--persistence-selftest" ) == 0 ) {
            persistence_selftest = true;
        } else if( std::strcmp( argv[i], "--persistence-test-hooks" ) == 0 ) {
            // Internal: launched by --persistence-selftest itself.
            persistence_test_hooks = true;
#else
        } else if( std::strcmp( argv[i], "--db" ) == 0 ||
                   std::strcmp( argv[i], "--world-slug" ) == 0 ||
                   std::strcmp( argv[i], "--save-interval-sec" ) == 0 ||
                   std::strcmp( argv[i], "--persistence-selftest" ) == 0 ) {
            std::fprintf( stderr, "%s: this binary was built without database support "
                          "(rebuild cataclysm-server with -DDB=ON)\n", argv[i] );
            return 2;
#endif
        } else if( std::strcmp( argv[i], "--headless-mode-selftest-legacy-boot" ) == 0 ) {
            // Internal: launched by --headless-mode-selftest itself (step 6).
            headless_mode_legacy_boot = true;
        } else if( std::strcmp( argv[i], "--zones-selftest-phase2" ) == 0 ) {
            // Internal: launched by --zones-selftest itself.
            zones_phase2 = true;
        } else if( std::strcmp( argv[i], "--expect-zones" ) == 0 && i + 1 < argc ) {
            // Internal (phase 2 of --zones-selftest): key=value pairs separated by ';'.
            expect_zones = argv[++i];
        } else if( std::strcmp( argv[i], "--expect-turn" ) == 0 && i + 1 < argc ) {
            expect_turn = std::atoi( argv[++i] );
        } else if( std::strcmp( argv[i], "--expect-marker" ) == 0 && i + 1 < argc ) {
            // Internal (phase 2 of --headless-selftest): "x,y,z,terrain_id".
            expect_marker = argv[++i];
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

#if defined(CATA_SERVER_DB)
    if( db_selftest ) {
        // No engine boot: only libpq. Same exit path as the other selftests.
        const int rc = server_headless::run_db_selftest( user_dir );
        std::fflush( nullptr );
        std::_Exit( rc );
    }
    if( db_deadline_selftest ) {
        // No engine boot, no database: libpq against toy servers.
        const int rc = run_db_deadline_selftest();
        std::fflush( nullptr );
        std::_Exit( rc );
    }
    if( ticket_selftest ) {
        // No engine boot, no database, no network: only the verifier and
        // the engine's JSON reader. Same exit path as the other selftests.
        const int rc = server_headless::run_ticket_selftest( vectors_path );
        std::fflush( nullptr );
        std::_Exit( rc );
    }
    if( jsonb_spike ) {
        // Boots the engine; the spike shuts it down. Skip static destructors
        // like the other engine selftests.
        const int rc = server_headless::run_character_jsonb_spike( user_dir, spike_sabotage );
        std::fflush( nullptr );
        std::_Exit( rc );
    }
    if( characters_selftest ) {
        // No engine boot: libpq, the repository and the writer threads only.
        const int rc = server_characters::run_characters_selftest();
        std::fflush( nullptr );
        std::_Exit( rc );
    }
    if( admission_selftest ) {
        // No engine boot: ENet, libpq and the admission worker threads only.
        const int rc = server_admission::run_admission_selftest();
        std::fflush( nullptr );
        std::_Exit( rc );
    }
    if( persistence_selftest ) {
        // No engine boot in this process: it launches the server as children.
        const int rc = server_persistence::run_persistence_selftest( user_dir, argv[0] );
        std::fflush( nullptr );
        std::_Exit( rc );
    }
#endif

    if( headless_selftest || selftest_phase2 || world_selftest || zones_selftest || zones_phase2 ||
        zones_measure || headless_mode_selftest || headless_mode_legacy_boot || avatars_selftest ) {
        int rc = 0;
        if( avatars_selftest ) {
            rc = server_headless::run_avatars_selftest( user_dir );
        } else if( headless_mode_legacy_boot ) {
            rc = server_headless::run_headless_mode_legacy_boot( user_dir );
        } else if( headless_mode_selftest ) {
            rc = server_headless::run_headless_mode_selftest( user_dir, argv[0] );
        } else if( zones_measure ) {
            rc = server_headless::run_zones_measure( user_dir );
        } else if( selftest_phase2 ) {
            rc = server_headless::run_selftest_phase2( user_dir, expect_turn, expect_marker );
        } else if( zones_phase2 ) {
            rc = server_headless::run_zones_selftest_phase2( user_dir, expect_zones );
        } else if( headless_selftest ) {
            rc = server_headless::run_selftest( user_dir, argv[0] );
        } else if( zones_selftest ) {
            rc = server_headless::run_zones_selftest( user_dir, argv[0] );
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

#if defined(CATA_SERVER_DB)
    // --db: configuration from the environment ONLY (read once, before any
    // thread exists) and a fail-fast database check before the engine boots.
    server_persistence::options persist_opt;
    server_persistence::boot_info persist_info;
    if( persistence_test_hooks ) {
        const char *allow = std::getenv( "PERSTEST_ALLOW_HOOKS" );
        if( !use_db || allow == nullptr || std::strcmp( allow, "1" ) != 0 ) {
            std::fprintf( stderr, "--persistence-test-hooks is internal to --persistence-selftest "
                          "(needs --db and PERSTEST_ALLOW_HOOKS=1)\n" );
            return 2;
        }
    }
    if( use_db ) {
        if( world_slug.empty() ) {
            std::fprintf( stderr, "--db requires --world-slug SLUG (worlds.slug in the database)\n\n" );
            print_usage( argv[0] );
            return 2;
        }
        if( max_players < 1 ) {
            std::fprintf( stderr, "--db requires --players >= 1\n" );
            return 2;
        }
        const char *url = std::getenv( "DATABASE_URL" );
        if( url == nullptr || *url == '\0' ) {
            std::fprintf( stderr, "[server] --db: DATABASE_URL is not set in the environment "
                          "(engine role connection string; never on the command line)\n" );
            return 1;
        }
        std::string secret_err;
        const std::string secret = read_ticket_secret_from_env( &secret_err );
        if( secret.empty() ) {
            std::fprintf( stderr, "[server] --db: %s\n", secret_err.c_str() );
            return 1;
        }
        persist_opt.conninfo = url;
        persist_opt.secret = secret;
        persist_opt.world_slug = world_slug;
        persist_opt.save_interval_s = save_interval_s;
        persist_opt.max_players = max_players;
        persist_opt.test_hooks = persistence_test_hooks;
        persist_opt.request_stop = []() {
            request_stop( stop_test_hook );
        };
        log_line( "[server] --db: checking PostgreSQL and world '" + world_slug + "'..." );
        std::string perr;
        if( !server_persistence::preflight( persist_opt, persist_info, perr ) ) {
            std::fprintf( stderr, "[server] --db: %s\n", perr.c_str() );
            std::fflush( stderr );
            return 1;
        }
        log_line( "[server] --db: world '" + world_slug + "' = " + persist_info.world_id +
                  ", highest stored character id " + std::to_string( persist_info.max_character_id ) );
    } else if( !world_slug.empty() || save_interval_given ) {
        std::fprintf( stderr, "%s requires --db\n", !world_slug.empty() ? "--world-slug" :
                      "--save-interval-sec" );
        return 2;
    }
#endif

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
#if defined(SIGHUP)
    // POSIX: closing the terminal / SSH session sends SIGHUP.
    std::signal( SIGHUP, handle_sigint );
#endif
#if defined(_WIN32)
    // Registered after signal(), so it runs before the CRT's own handler:
    // it also covers closing the console window, logoff and shutdown.
    SetConsoleCtrlHandler( console_ctrl_handler, TRUE );
#endif

    log_line( "=== Cataclysm-DDA Co-op Server ===" );
    log_line( "Protocol version: " + std::to_string( NET_PROTOCOL_VERSION ) );
    // Lock before boot() so a second server is refused before it touches any
    // shared state (see lock_world). The engine is not booted yet, so these
    // failures return normally; nothing to save (the world may belong to
    // another running server) and no lock is held.
    std::string err;
    // lock_world() never throws (filesystem errors come back through err).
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
    if( !g_running.load() ) {
        // Stop requested while the engine was booting: do not save a world
        // that was only just booted (a new one would be written half-made)
        // and do not start the network.
        log_stop_request();
        log_line( "[server] stop requested during boot; exiting without saving" );
        finish( 0, false, nullptr );
    }

    NetServer server;
#if defined(CATA_SERVER_DB)
    // Persistence (admission gate + db writer) before NetServer::start: the
    // gate puts the server in ticket mode and sets its peer reserve.
    std::unique_ptr<server_persistence::runtime> persist;
    if( use_db ) {
        persist = std::make_unique<server_persistence::runtime>( server );
        std::string perr;
        if( !persist->start( persist_opt, persist_info, perr ) ) {
            std::fprintf( stderr, "[server] --db: %s\n", perr.c_str() );
            persist.reset();
            finish( 1, false, nullptr );
        }
    }
#endif
    server.on_connect( [&]( const NetClientInfo & c ) {
        log_line( "[event] New player slot " + std::to_string( c.id ) + " from " + c.address +
                  "  (total: waiting for handshake)" );
#if defined(CATA_SERVER_DB)
        if( persist ) {
            persist->on_connect( c );
        }
#endif
    } );
    server.on_disconnect( [&]( uint32_t id ) {
        log_line( "[event] Player " + std::to_string( id ) + " left the game" );
#if defined(CATA_SERVER_DB)
        if( persist ) {
            persist->on_disconnect( id );
        }
#endif
    } );
    server.on_message( [&]( uint32_t id, const uint8_t *data, size_t len ) {
#if defined(CATA_SERVER_DB)
        // Admission traffic, unadmitted clients and test hooks stop here.
        if( persist && persist->on_message( id, data, len ) ) {
            return;
        }
#endif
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
#if defined(CATA_SERVER_DB)
        if( persist ) {
            persist->shutdown();
        }
#endif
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
    // Last successful save. Until the first one it is the moment the server
    // became ready (a loaded world matches its save then; a NEW world has
    // nothing on disk until the first autosave or the shutdown save).
    wall_clock::time_point last_good_save = last_heartbeat;
    double window_step_ms_sum = 0.0;
    double window_step_ms_max = 0.0;
    int window_steps = 0;
    int consecutive_step_errors = 0;
    int rc = 0;
    bool save_on_exit = true;

    while( g_running.load() ) {
        server.poll( 0 );
#if defined(CATA_SERVER_DB)
        if( persist ) {
            // Admission results (avatars built/loaded/removed), writer events.
            persist->pump();
        }
#endif

        wall_clock::time_point now = wall_clock::now();
        if( clock.due( now ) ) {
            const wall_clock::time_point step_start = wall_clock::now();
            bool ok = false;
            std::string step_err;
#if defined(CATA_SERVER_DB)
            if( persist ) {
                persist->before_step();
            }
#endif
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
#if defined(CATA_SERVER_DB)
            if( persist ) {
                // Also after a step that threw (deaths, periodic batch save).
                persist->after_step();
            }
#endif
            if( ok ) {
                consecutive_step_errors = 0;
                window_step_ms_sum += step_ms;
                window_step_ms_max = std::max( window_step_ms_max, step_ms );
                ++window_steps;
            } else {
                log_line( "[server] step error: " + step_err );
                if( ++consecutive_step_errors >= max_consecutive_step_errors ) {
                    // Do NOT save: the engine state may be inconsistent, and
                    // writing it over the last good save is worse than losing
                    // at most one autosave interval.
                    log_line( "[server] " + std::to_string( consecutive_step_errors ) +
                              " consecutive step errors; shutting down WITHOUT saving "
                              "(the last good save is kept)" );
                    rc = 1;
                    save_on_exit = false;
                    break;
                }
            }

            now = wall_clock::now();
            if( autosave_minutes > 0 && now - last_autosave >= autosave_period ) {
                last_autosave = now;
                std::string save_err;
                std::vector<int> lost_zones;
                const wall_clock::time_point save_start = wall_clock::now();
                const bool saved = server_headless::save_world( save_err, &lost_zones );
                const wall_clock::time_point save_end = wall_clock::now();
                const long long save_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              save_end - save_start ).count();
                if( saved ) {
                    last_good_save = save_end;
                    log_line( "[server] autosave OK turn=" +
                              std::to_string( to_turn<int>( calendar::turn ) ) + " ms=" +
                              std::to_string( save_ms ) );
                    if( !lost_zones.empty() ) {
                        // Disk OK; the lost zones were freed by save_all().
                        std::fprintf( stderr, "[server] autosave: zones lost after the save: %s\n",
                                      save_err.c_str() );
                    }
                } else {
                    std::fprintf( stderr, "[server] autosave failed: %s (ms=%lld)\n",
                                  save_err.c_str(), save_ms );
                    std::fflush( stderr );
                }
            }
        }

        now = wall_clock::now();
        if( now - last_heartbeat >= heartbeat_period ) {
            last_heartbeat = now;
            const long long save_age_s = std::chrono::duration_cast<std::chrono::seconds>(
                                             now - last_good_save ).count();
            char line[256];
            std::snprintf( line, sizeof( line ),
                           "[server] turn=%d clients=%d monsters=%d npcs=%d avg_step_ms=%.1f "
                           "max_step_ms=%.1f last_save_age_s=%lld",
                           to_turn<int>( calendar::turn ), server.client_count(),
                           server_headless::bubble_monster_count(),
                           server_headless::bubble_npc_count(),
                           window_steps > 0 ? window_step_ms_sum / window_steps : 0.0,
                           window_step_ms_max, save_age_s );
            log_line( line );
#if defined(CATA_SERVER_DB)
            if( persist ) {
                log_line( persist->heartbeat() );
            }
#endif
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

    if( !g_running.load() ) {
        log_stop_request();
    }
    log_line( "[server] shutting down..." );
#if defined(CATA_SERVER_DB)
    if( persist ) {
        // Final saves of every connected character, stop admitting, drain
        // the writer (bounded) and log what was lost; then the single exit.
        persist->shutdown();
    }
#endif
    finish( rc, save_on_exit, &server );
}
