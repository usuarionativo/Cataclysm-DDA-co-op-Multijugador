// --persistence-selftest (I3, Task 10): the dedicated server with --db as a
// REAL child process (it boots the engine headless), driven over ENet with
// NetTicketClient, against the real tables of cdda_test (engine role). Only
// compiled into cataclysm-server with -DDB=ON (SERVER_DB_SOURCES).
//
// The selftest process itself does NOT boot the engine: it launches its own
// executable twice as a server (`--world PersistTest --db --world-slug ...
// --persistence-test-hooks`), one after the other:
//   phase A (child 1, --create-world, --save-interval-sec 30): create
//     characters, mutate one, force a batch save, mutate again WITHOUT saving
//     and TERMINATE the process (TerminateProcess / SIGKILL: no shutdown code
//     runs); the stale world lock is then removed as an operator would.
//   phase B (child 2, same world, --save-interval-sec 5): the same account is
//     restored as it was at the last batch save; ids, denials of bad rows,
//     disconnect save, replacement, periodic save and hash skip, version
//     conflict, database outage, active activity, death and the shutdown
//     saves (graceful stop through the test hook).
// The test hooks (NET_MSG_PERSIST_TEST) are processed only because the child
// gets --persistence-test-hooks AND PERSTEST_ALLOW_HOOKS=1 in its
// environment (set here).
//
// Launched by infra/engine-persistence.sh (make -C infra engine-persistence),
// which creates throwaway accounts as the owner and passes ONLY in the
// environment:
//   PERSTEST_ACCOUNT_IDS   8 account ids, comma-separated
//   PERSTEST_WORLD_ID      id of the world in cdda_test
//   PERSTEST_WORLD_SLUG    its slug (valle-muerto)
//   PERSTEST_TOKEN         16 hex of this run
//   TICKET_SECRET          a TEST secret generated per run by the wrapper
// The selftest deletes nothing: the wrapper removes characters, audit rows
// and accounts and verifies the audit rows (the engine role cannot read
// audit_log).

#include "server_persistence.h"

#include "net_protocol_ticket.h"
#include "net_ticket_client.h"
#include "server_characters.h"
#include "server_db.h"
#include "server_ticket.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include "platform_win.h"
#else
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace server_persistence
{
namespace
{

const char *const ps_tag = "[persistence-selftest]";
const char *const world_name = "PersistTest";

void ps_line( const std::string &line )
{
    std::printf( "%s %s\n", ps_tag, line.c_str() );
    std::fflush( stdout );
}

long long ps_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

void ps_sleep_ms( int ms )
{
    std::this_thread::sleep_for( std::chrono::milliseconds( ms ) );
}

int64_t wall_now()
{
    return static_cast<int64_t>( std::time( nullptr ) );
}

// A step that hangs ends the process with RESULT: FAIL (and kills the child).
class ps_watchdog
{
    public:
        ps_watchdog() {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~ps_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        ps_watchdog( const ps_watchdog & ) = delete;
        ps_watchdog &operator=( const ps_watchdog & ) = delete;

        void arm( int step, int seconds ) {
            step_.store( step );
            budget_s_.store( seconds );
            deadline_ms_.store( ps_now_ms() + seconds * 1000LL );
        }
        void disarm() {
            deadline_ms_.store( 0 );
        }
        // Called before _Exit by the watchdog (kills the child server).
        std::function<void()> on_fire;

    private:
        void run() {
            while( !stop_.load() ) {
                const long long deadline = deadline_ms_.load();
                if( deadline != 0 && ps_now_ms() > deadline ) {
                    if( on_fire ) {
                        on_fire();
                    }
                    std::printf( "%s FAIL step %d: WATCHDOG: el paso no terminó en %d s (colgado); "
                                 "se aborta el proceso\nRESULT: FAIL\n", ps_tag, step_.load(),
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                ps_sleep_ms( 100 );
            }
        }

        std::atomic<bool> stop_{ false };
        std::atomic<int> step_{ 0 };
        std::atomic<int> budget_s_{ 0 };
        std::atomic<long long> deadline_ms_{ 0 };
        std::thread thread_;
};

std::string env_or_empty( const char *name )
{
    const char *v = std::getenv( name );
    return v == nullptr ? std::string() : std::string( v );
}

std::vector<std::string> split_on( const std::string &s, char sep )
{
    std::vector<std::string> out;
    size_t from = 0;
    while( from <= s.size() ) {
        const size_t at = s.find( sep, from );
        out.push_back( s.substr( from, at == std::string::npos ? std::string::npos : at - from ) );
        if( at == std::string::npos ) {
            break;
        }
        from = at + 1;
    }
    return out;
}

// All signed integers in `s`, in order ("[12, -3, 0]" -> 12 -3 0).
std::vector<long long> ints_in( const std::string &s )
{
    std::vector<long long> out;
    size_t i = 0;
    while( i < s.size() ) {
        if( ( s[i] >= '0' && s[i] <= '9' ) || ( s[i] == '-' && i + 1 < s.size() && s[i + 1] >= '0' &&
                s[i + 1] <= '9' ) ) {
            size_t j = i + 1;
            while( j < s.size() && s[j] >= '0' && s[j] <= '9' ) {
                ++j;
            }
            out.push_back( std::strtoll( s.substr( i, j - i ).c_str(), nullptr, 10 ) );
            i = j;
        } else {
            ++i;
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Child server process
// ---------------------------------------------------------------------------

class child_process
{
    public:
        child_process() = default;
        ~child_process() {
            kill_hard();
        }
        child_process( const child_process & ) = delete;
        child_process &operator=( const child_process & ) = delete;

        bool spawn( const std::string &exe, const std::vector<std::string> &args,
                    const std::string &log_path, std::string &err ) {
            log_path_ = log_path;
#if defined(_WIN32)
            std::string cmd = "\"" + exe + "\"";
            for( const std::string &a : args ) {
                cmd += " \"" + a + "\"";
            }
            SECURITY_ATTRIBUTES sa;
            sa.nLength = sizeof( sa );
            sa.lpSecurityDescriptor = nullptr;
            sa.bInheritHandle = TRUE;
            HANDLE out = CreateFileA( log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr );
            if( out == INVALID_HANDLE_VALUE ) {
                err = "no se puede crear el registro del hijo " + log_path;
                return false;
            }
            STARTUPINFOA si;
            std::memset( &si, 0, sizeof( si ) );
            si.cb = sizeof( si );
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = GetStdHandle( STD_INPUT_HANDLE );
            si.hStdOutput = out;
            si.hStdError = out;
            PROCESS_INFORMATION pi;
            std::memset( &pi, 0, sizeof( pi ) );
            std::vector<char> buf( cmd.begin(), cmd.end() );
            buf.push_back( '\0' );
            const BOOL ok = CreateProcessA( nullptr, buf.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                            nullptr, &si, &pi );
            CloseHandle( out );
            if( !ok ) {
                err = "CreateProcess falló (error " + std::to_string( GetLastError() ) + ")";
                return false;
            }
            CloseHandle( pi.hThread );
            process_ = pi.hProcess;
            running_ = true;
            return true;
#else
            const pid_t pid = fork();
            if( pid < 0 ) {
                err = "fork falló";
                return false;
            }
            if( pid == 0 ) {
                const int fd = open( log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600 );
                if( fd >= 0 ) {
                    dup2( fd, 1 );
                    dup2( fd, 2 );
                    close( fd );
                }
                std::vector<char *> argv;
                argv.push_back( const_cast<char *>( exe.c_str() ) );
                for( const std::string &a : args ) {
                    argv.push_back( const_cast<char *>( a.c_str() ) );
                }
                argv.push_back( nullptr );
                execv( exe.c_str(), argv.data() );
                _exit( 127 );
            }
            pid_ = pid;
            running_ = true;
            return true;
#endif
        }

        // kill -9: no shutdown code runs in the child.
        void kill_hard() {
            if( !running_ ) {
                return;
            }
#if defined(_WIN32)
            TerminateProcess( process_, 9 );
            WaitForSingleObject( process_, 10000 );
            CloseHandle( process_ );
            process_ = nullptr;
#else
            ::kill( pid_, SIGKILL );
            int st = 0;
            waitpid( pid_, &st, 0 );
#endif
            running_ = false;
        }

        // Waits for a normal exit; true with its code, false on timeout.
        bool wait_exit( int timeout_ms, int &code ) {
            if( !running_ ) {
                code = exit_code_;
                return true;
            }
#if defined(_WIN32)
            if( WaitForSingleObject( process_, static_cast<DWORD>( timeout_ms ) ) != WAIT_OBJECT_0 ) {
                return false;
            }
            DWORD c = 0;
            GetExitCodeProcess( process_, &c );
            CloseHandle( process_ );
            process_ = nullptr;
            code = static_cast<int>( c );
#else
            const long long end = ps_now_ms() + timeout_ms;
            int st = 0;
            for( ;; ) {
                const pid_t r = waitpid( pid_, &st, WNOHANG );
                if( r == pid_ ) {
                    break;
                }
                if( ps_now_ms() > end ) {
                    return false;
                }
                ps_sleep_ms( 50 );
            }
            code = WIFEXITED( st ) ? WEXITSTATUS( st ) : 128;
#endif
            running_ = false;
            exit_code_ = code;
            return true;
        }

        bool alive() {
            if( !running_ ) {
                return false;
            }
            int code = 0;
            return !wait_exit( 0, code );
        }

        std::string log_text() const {
            std::ifstream in( log_path_, std::ios::binary );
            std::stringstream ss;
            ss << in.rdbuf();
            return ss.str();
        }

        void print_tail( int lines ) const {
            const std::vector<std::string> all = split_on( log_text(), '\n' );
            const size_t from = all.size() > static_cast<size_t>( lines ) ? all.size() - lines : 0;
            ps_line( "---- últimas líneas del servidor hijo (" + log_path_ + ") ----" );
            for( size_t i = from; i < all.size(); ++i ) {
                std::string l = all[i];
                if( !l.empty() && l.back() == '\r' ) {
                    l.pop_back();
                }
                std::printf( "    | %s\n", l.c_str() );
            }
            std::fflush( stdout );
        }

    private:
        std::string log_path_;
        bool running_ = false;
        int exit_code_ = 0;
#if defined(_WIN32)
        HANDLE process_ = nullptr;
#else
        pid_t pid_ = 0;
#endif
};

// ---------------------------------------------------------------------------
// Test context
// ---------------------------------------------------------------------------

struct reply {
    bool ok = false;
    std::string raw;
    std::map<std::string, std::string> kv;

    std::string get( const std::string &k ) const {
        const auto it = kv.find( k );
        return it == kv.end() ? std::string() : it->second;
    }
    long long num( const std::string &k, long long fallback = -999999 ) const {
        const std::string v = get( k );
        if( v.empty() ) {
            return fallback;
        }
        return std::strtoll( v.c_str(), nullptr, 10 );
    }
};

reply parse_reply( const std::string &text )
{
    reply r;
    r.raw = text;
    std::istringstream is( text );
    std::string tok;
    bool first = true;
    while( is >> tok ) {
        if( first ) {
            r.ok = tok == "ok";
            first = false;
            continue;
        }
        const size_t eq = tok.find( '=' );
        if( eq != std::string::npos ) {
            r.kv[tok.substr( 0, eq )] = tok.substr( eq + 1 );
        }
    }
    return r;
}

struct client {
    std::unique_ptr<NetTicketClient> net;
    std::string account;
    uint32_t player_id = 0;
};

struct db_row {
    bool found = false;
    std::string id;
    long long version = -1;
    std::string savegame_version; // "" = NULL
    std::vector<long long> location;
    std::string data;
    std::string status;
    long long saved_age_s = -1;
    double saved_epoch = 0.0; // saved_at as Unix seconds (server clock)
    std::string died_at;
};

class ctx
{
    public:
        std::string conninfo;
        std::string secret;
        std::string world_id;
        std::string world_slug;
        std::string token;
        std::vector<std::string> accounts;
        std::string user_dir;
        std::string exe;
        uint16_t port = 0;
        std::unique_ptr<server_db> db;
        std::unique_ptr<child_process> child;
        std::vector<client *> live;
        int tickets = 0;

        std::string ticket_for( const std::string &account ) {
            // Distinct exp per ticket: the gate keeps tickets single-use.
            const int64_t exp = wall_now() + 60 + ( ++tickets );
            const std::string payload = "{\"acc\":\"" + account + "\",\"wld\":\"" + world_id +
                                        "\",\"chr\":null,\"exp\":" + std::to_string( exp ) + "}";
            return ticket_sign_for_test( secret, payload );
        }

        // Keeps every live client serviced (ENet timeouts) while waiting.
        void pump_all( int ms ) {
            const long long end = ps_now_ms() + ms;
            do {
                for( client *c : live ) {
                    if( c->net && c->net->connected() ) {
                        c->net->pump( 5 );
                    }
                }
                ps_sleep_ms( 5 );
            } while( ps_now_ms() < end );
        }

        void forget( client &c ) {
            live.erase( std::remove( live.begin(), live.end(), &c ), live.end() );
        }

        // Connects and waits for the first ack.
        bool connect( client &c, const std::string &account, NetHandshakeTicketAck &ack,
                      std::string &err ) {
            c.net = std::make_unique<NetTicketClient>();
            c.account = account;
            c.player_id = 0;
            if( !c.net->connect( "127.0.0.1", port, ticket_for( account ), 30000, ack, err ) ) {
                return false;
            }
            if( ack.accepted == 1 ) {
                c.player_id = ack.player_id;
            }
            live.push_back( &c );
            return true;
        }

        void disconnect( client &c ) {
            if( c.net ) {
                c.net->disconnect( 2000 );
            }
            forget( c );
        }

        bool command( client &c, const std::string &text, reply &out, int timeout_ms = 15000 ) {
            out = reply();
            if( !c.net || !c.net->connected() ) {
                out.raw = "(cliente no conectado)";
                return false;
            }
            const size_t base = c.net->received().size();
            std::vector<uint8_t> pkt( sizeof( NetHeader ) + text.size() );
            NetHeader h;
            h.type = NET_MSG_PERSIST_TEST;
            h.sequence = 0;
            std::memcpy( pkt.data(), &h, sizeof( h ) );
            std::memcpy( pkt.data() + sizeof( h ), text.data(), text.size() );
            if( !c.net->send_raw( pkt.data(), pkt.size(), true ) ) {
                out.raw = "(send_raw falló)";
                return false;
            }
            const long long end = ps_now_ms() + timeout_ms;
            size_t seen = base;
            while( ps_now_ms() < end ) {
                pump_all( 10 );
                const auto &rx = c.net->received();
                if( rx.size() < seen ) {
                    seen = 0; // the client dropped its oldest half
                }
                for( size_t i = seen; i < rx.size(); ++i ) {
                    if( rx[i].size() >= sizeof( NetHeader ) &&
                        rx[i][0] == static_cast<uint8_t>( NET_MSG_PERSIST_TEST ) ) {
                        const std::string t( rx[i].begin() + sizeof( NetHeader ), rx[i].end() );
                        out = parse_reply( t );
                        return true;
                    }
                }
                seen = rx.size();
                if( !c.net->connected() ) {
                    out.raw = "(desconectado por el servidor)";
                    return false;
                }
            }
            out.raw = "(sin respuesta en " + std::to_string( timeout_ms ) + " ms)";
            return false;
        }

        bool has_packet( client &c, NetMsgType type ) const {
            if( !c.net ) {
                return false;
            }
            for( const auto &p : c.net->received() ) {
                if( !p.empty() && p[0] == static_cast<uint8_t>( type ) ) {
                    return true;
                }
            }
            return false;
        }

        // Second ack (accepted=0) or the server's disconnection, after an
        // accepted admission. Returns the reject code (none if neither came).
        NetReject wait_denied( client &c, int timeout_ms, bool &got ) {
            got = false;
            const long long end = ps_now_ms() + timeout_ms;
            while( ps_now_ms() < end ) {
                pump_all( 20 );
                for( const auto &p : c.net->received() ) {
                    if( p.size() == sizeof( NetHandshakeTicketAck ) &&
                        p[0] == static_cast<uint8_t>( NET_MSG_HANDSHAKE_TICKET_ACK ) ) {
                        NetHandshakeTicketAck a;
                        std::memcpy( &a, p.data(), sizeof( a ) );
                        if( a.accepted == 0 ) {
                            got = true;
                            return a.reject_code;
                        }
                    }
                }
                if( c.net->disconnected_by_server() ) {
                    got = true;
                    return static_cast<NetReject>( c.net->disconnect_data() );
                }
            }
            return NetReject::none;
        }

        db_row alive_row( const std::string &account ) {
            return row_where( "account_id = $1::uuid and world_id = $2::uuid and status = 'alive'",
                              account );
        }
        db_row row_by_id( const std::string &id ) {
            return row_where( "id = $1::uuid and world_id = $2::uuid", id );
        }

        db_row row_where( const std::string &where, const std::string &key ) {
            db_row r;
            const db_result q = db->query(
                                    "select id::text, version, savegame_version, coalesce((data->'location')::text, ''), "
                                    "data::text, status, coalesce(extract(epoch from now() - saved_at)::bigint, -1), "
                                    "coalesce(died_at::text, ''), coalesce(extract(epoch from saved_at)::float8, 0) "
                                    "from characters where " + where +
                                    " order by created_at desc limit 1", { key, world_id } );
            if( !q.ok || q.rows.empty() ) {
                return r;
            }
            r.found = true;
            r.id = q.value( 0, 0 );
            r.version = std::strtoll( q.value( 0, 1 ).c_str(), nullptr, 10 );
            r.savegame_version = q.value( 0, 2 );
            r.location = ints_in( q.value( 0, 3 ) );
            r.data = q.value( 0, 4 );
            r.status = q.value( 0, 5 );
            r.saved_age_s = std::strtoll( q.value( 0, 6 ).c_str(), nullptr, 10 );
            r.died_at = q.value( 0, 7 );
            r.saved_epoch = std::strtod( q.value( 0, 8 ).c_str(), nullptr );
            return r;
        }

        // Polls until pred(row) or timeout (servicing the clients meanwhile).
        template<typename F>
        bool wait_row( const std::string &account, int timeout_ms, F pred, db_row &out ) {
            const long long end = ps_now_ms() + timeout_ms;
            for( ;; ) {
                out = alive_row( account );
                if( pred( out ) ) {
                    return true;
                }
                if( ps_now_ms() > end ) {
                    return false;
                }
                pump_all( 250 );
            }
        }

        // The child logged "personaje <id> motivo <reason>" (denials, kicks).
        bool child_logged_reason( const std::string &character, const std::string &reason ) const {
            return child && child->log_text().find( "personaje " + character + " motivo " + reason ) !=
                   std::string::npos;
        }

        // Highest stored data.id of the world (same filter as the server's
        // preflight).
        long long max_stored_id() {
            const db_result q = db->query(
                                    "select coalesce(max(case when jsonb_typeof(data->'id') = 'number' and "
                                    "(data->>'id') ~ '^[0-9]{1,9}$' then (data->>'id')::int end), 0) "
                                    "from characters where world_id = $1::uuid", { world_id } );
            return q.ok ? std::strtoll( q.value( 0, 0 ).c_str(), nullptr, 10 ) : -1;
        }

        bool start_child( int n, bool create, int save_interval, std::string &err ) {
            child = std::make_unique<child_process>();
            std::vector<std::string> args = { "--world", world_name, "--user-dir", user_dir, "--port",
                                              std::to_string( port ), "--players", "6", "--autosave-minutes", "0",
                                              "--db", "--world-slug", world_slug, "--save-interval-sec",
                                              std::to_string( save_interval ), "--persistence-test-hooks"
                                            };
            if( create ) {
                args.emplace_back( "--create-world" );
            }
            const std::string log = user_dir + "persist-child-" + std::to_string( n ) + ".log";
            if( !child->spawn( exe, args, log, err ) ) {
                return false;
            }
            const long long end = ps_now_ms() + 600000;
            while( ps_now_ms() < end ) {
                if( child->log_text().find( "Server ready" ) != std::string::npos ) {
                    return true;
                }
                if( !child->alive() ) {
                    err = "el servidor hijo terminó antes de estar listo";
                    return false;
                }
                ps_sleep_ms( 500 );
            }
            err = "el servidor hijo no imprimió 'Server ready' en 600 s";
            return false;
        }
};

int ps_fail( ctx &c, int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\n", ps_tag, step, reason.c_str() );
    std::fflush( stdout );
    if( c.child ) {
        c.child->print_tail( 60 );
        c.child->kill_hard();
    }
    std::printf( "RESULT: FAIL\n" );
    std::fflush( stdout );
    return 1;
}

void ps_ok( int step, const std::string &what )
{
    ps_line( "OK step " + std::to_string( step ) + ": " + what );
}

std::string loc_text( const std::vector<long long> &l )
{
    std::string s;
    for( size_t i = 0; i < l.size(); ++i ) {
        s += ( i ? "," : "" ) + std::to_string( l[i] );
    }
    return s;
}

std::string pos_of( const reply &r )
{
    return r.get( "x" ) + "," + r.get( "y" ) + "," + r.get( "z" );
}

// Snapshot of what a denial must leave untouched.
std::string row_fingerprint( const db_row &r )
{
    return r.id + "|" + std::to_string( r.version ) + "|" + r.savegame_version + "|" + r.status +
           "|" + r.data;
}

} // namespace

int run_persistence_selftest( const std::string &user_dir, const std::string &self_exe )
{
    ps_watchdog watchdog;
    ctx c;
    watchdog.on_fire = [&c]() {
        if( c.child ) {
            c.child->kill_hard();
        }
    };

    // ---- Step 0: environment and guards.
    watchdog.arm( 0, 60 );
    c.conninfo = env_or_empty( "DATABASE_URL" );
    c.secret = env_or_empty( "TICKET_SECRET" );
    c.world_id = env_or_empty( "PERSTEST_WORLD_ID" );
    c.world_slug = env_or_empty( "PERSTEST_WORLD_SLUG" );
    c.token = env_or_empty( "PERSTEST_TOKEN" );
    c.accounts = split_on( env_or_empty( "PERSTEST_ACCOUNT_IDS" ), ',' );
    c.user_dir = user_dir;
    c.exe = self_exe;
    if( c.conninfo.empty() || c.secret.size() < ticket_min_secret_len || c.world_id.empty() ||
        c.world_slug.empty() || c.token.empty() ) {
        return ps_fail( c, 0, "faltan DATABASE_URL, TICKET_SECRET (>= 32), PERSTEST_WORLD_ID, "
                        "PERSTEST_WORLD_SLUG o PERSTEST_TOKEN (usar infra/engine-persistence.sh)" );
    }
    if( c.accounts.size() < 13 ) {
        return ps_fail( c, 0, "PERSTEST_ACCOUNT_IDS debe traer 13 cuentas" );
    }
    for( const std::string &a : c.accounts ) {
        if( !server_characters::is_canonical_uuid( a ) ) {
            return ps_fail( c, 0, "PERSTEST_ACCOUNT_IDS con un uuid no canónico" );
        }
    }
    std::string err;
    c.db = server_db::connect( c.conninfo, err );
    if( !c.db ) {
        return ps_fail( c, 0, "no se pudo conectar a la base: " + err );
    }
    {
        const db_result q = c.db->query( "select current_database(), current_user, "
                                         "(select rolsuper from pg_roles where rolname = current_user)::text" );
        if( !q.ok || q.value( 0, 0 ) != "cdda_test" || q.value( 0, 1 ) != "cdda_engine" ||
            q.value( 0, 2 ) != "false" ) {
            return ps_fail( c, 0, "solo se ejecuta contra cdda_test con el rol cdda_engine no superusuario "
                            "(base=" + q.value( 0, 0 ) + " rol=" + q.value( 0, 1 ) + ")" );
        }
    }
    {
        std::mt19937 gen( static_cast<unsigned>( ps_now_ms() ) ^ std::random_device()() );
        c.port = static_cast<uint16_t>( 21000 + gen() % 20000 );
    }
#if defined(_WIN32)
    _putenv_s( "PERSTEST_ALLOW_HOOKS", "1" );
#else
    setenv( "PERSTEST_ALLOW_HOOKS", "1", 1 );
#endif
    std::error_code ec;
    std::filesystem::create_directories( c.user_dir, ec );
    ps_ok( 0, "cdda_test como cdda_engine (no superusuario), 13 cuentas, mundo " + c.world_slug +
           ", puerto UDP " + std::to_string( c.port ) + ", user-dir " + c.user_dir );

    const std::string &acc_a = c.accounts[0];
    const std::string &acc_d = c.accounts[1];
    const std::string &acc_e = c.accounts[2];
    const std::string &acc_f = c.accounts[3];
    const std::string &acc_g = c.accounts[4];
    const std::string &acc_h = c.accounts[5];
    const std::string &acc_k = c.accounts[6];
    const std::string &acc_p = c.accounts[7];
    const std::string &acc_i = c.accounts[8];
    const std::string &acc_j = c.accounts[9];
    const std::string &acc_u = c.accounts[10];
    const std::string &acc_q = c.accounts[11];

    // ================= PHASE A =================
    // ---- Step 1: child 1 boots a NEW world with --db.
    watchdog.arm( 1, 660 );
    if( !c.start_child( 1, true, 30, err ) ) {
        return ps_fail( c, 1, "arranque del hijo 1: " + err );
    }
    ps_ok( 1, "servidor hijo 1 (mundo nuevo " + std::string( world_name ) +
           ", --db, --save-interval-sec 30) listo" );

    // ---- Step 2: D is admitted: a NEW character is created and saved at once.
    watchdog.arm( 2, 90 );
    client cd;
    NetHandshakeTicketAck ack;
    if( !c.connect( cd, acc_d, ack, err ) || ack.accepted != 1 ) {
        return ps_fail( c, 2, "admisión de D: " + ( err.empty() ? std::string( "rechazada " ) +
                        net_reject_name( ack.reject_code ) : err ) );
    }
    db_row rd;
    if( !c.wait_row( acc_d, 20000, []( const db_row & r ) {
    return r.found && !r.savegame_version.empty() && r.data != "{}" && r.version >= 1;
} , rd ) ) {
        return ps_fail( c, 2, "la fila de D no recibió el guardado inmediato de creación (version=" +
                        std::to_string( rd.version ) + " savegame_version='" + rd.savegame_version + "')" );
    }
    reply st;
    if( !c.command( cd, "status", st ) || !st.ok ) {
        return ps_fail( c, 2, "status de D: " + st.raw );
    }
    const long long id_d = st.num( "id" );
    const std::string engine_sv = st.get( "sv" );
    if( st.get( "uuid" ) != rd.id || id_d <= 0 || engine_sv.empty() ) {
        return ps_fail( c, 2, "status de D incoherente con la fila: " + st.raw );
    }
    ps_ok( 2, "D admitido sin personaje -> creado (fila " + rd.id + ", id de motor " +
           std::to_string( id_d ) + ") y guardado al crear (version " + std::to_string( rd.version ) +
           ", savegame_version " + rd.savegame_version + ")" );

    // ---- Step 3: the world is saved to disk now (its id counter knows D only).
    watchdog.arm( 3, 180 );
    if( !c.command( cd, "save_world", st, 120000 ) || !st.ok ) {
        return ps_fail( c, 3, "save_world: " + st.raw );
    }
    c.disconnect( cd );
    ps_ok( 3, "mundo guardado en disco con solo D creado; D se desconecta" );

    // ---- Step 4: A is admitted (new character) and mutated; batch save.
    watchdog.arm( 4, 120 );
    client ca;
    if( !c.connect( ca, acc_a, ack, err ) || ack.accepted != 1 ) {
        return ps_fail( c, 4, "admisión de A: " + err );
    }
    db_row ra;
    if( !c.wait_row( acc_a, 20000, []( const db_row & r ) {
    return r.found && !r.savegame_version.empty() && r.version >= 1;
} , ra ) ) {
        return ps_fail( c, 4, "la fila de A no recibió el guardado de creación" );
    }
    reply f1;
    if( !c.command( ca, "mutate", f1 ) || !f1.ok ) {
        return ps_fail( c, 4, "mutate: " + f1.raw );
    }
    const long long id_a = f1.num( "id" );
    const std::string uuid_a = f1.get( "uuid" );
    if( uuid_a != ra.id || f1.num( "ammo" ) != 23 || f1.num( "skill" ) != 3 ) {
        return ps_fail( c, 4, "el estado mutado no está aplicado: " + f1.raw );
    }
    const long long v_before = ra.version;
    if( !c.command( ca, "save_batch", st ) || !st.ok || st.num( "enqueued" ) < 1 ) {
        return ps_fail( c, 4, "save_batch: " + st.raw );
    }
    const std::string pos_f1 = pos_of( f1 );
    if( !c.wait_row( acc_a, 20000, [&]( const db_row & r ) {
    return r.found && r.version > v_before && loc_text( r.location ) == pos_f1;
    }, ra ) ) {
        return ps_fail( c, 4, "el guardado de lote no llegó a la base (location=" + loc_text(
                            ra.location ) + " esperado " + pos_f1 + ")" );
    }
    ps_ok( 4, "A admitido (id " + std::to_string( id_a ) + "), mutado (posición " + pos_f1 +
           ", brazo izq. " + f1.get( "hp_arm_l" ) + "/" + f1.get( "hpmax_arm_l" ) +
           ", 9mm x23 en mochila, supervivencia 3) y guardado por lote (version " +
           std::to_string( ra.version ) + ")" );

    // ---- Step 5: move WITHOUT forcing a save, wait for the PERIODIC batch
    // (it must come within save-interval = 30 steps of the forced one), move
    // again and kill -9 right away: the loss is only what followed the last
    // periodic batch.
    watchdog.arm( 5, 120 );
    reply f2;
    if( !c.command( ca, "move", f2 ) || !f2.ok || pos_of( f2 ) == pos_f1 ) {
        return ps_fail( c, 5, "move: " + f2.raw );
    }
    const std::string pos_f2 = pos_of( f2 );
    const double forced_epoch = ra.saved_epoch;
    db_row periodic;
    if( !c.wait_row( acc_a, 50000, [&]( const db_row & r ) {
    return loc_text( r.location ) == pos_f2;
    }, periodic ) ) {
        return ps_fail( c, 5, "ningún guardado periódico (no forzado) en 50 s tras el lote forzado" );
    }
    const double gap_s = periodic.saved_epoch - forced_epoch;
    if( gap_s <= 0.0 || gap_s > 30.0 + 5.0 ) {
        return ps_fail( c, 5, "hueco entre el lote forzado y el periódico = " + std::to_string( gap_s ) +
                        " s (esperado <= 30 + 5)" );
    }
    reply f3;
    if( !c.command( ca, "move", f3 ) || !f3.ok || pos_of( f3 ) == pos_f2 ) {
        return ps_fail( c, 5, "move: " + f3.raw );
    }
    c.child->kill_hard();
    const long long kill_ms = ps_now_ms();
    c.forget( ca );
    ca.net.reset();
    {
        const db_row after = c.alive_row( acc_a );
        if( loc_text( after.location ) != pos_f2 ) {
            return ps_fail( c, 5, "tras matar el proceso la fila no es la del último lote periódico: " +
                            loc_text( after.location ) );
        }
        if( after.saved_age_s < 0 || after.saved_age_s > 30 + 5 ) {
            return ps_fail( c, 5, "el último guardado tiene " + std::to_string( after.saved_age_s ) +
                            " s: la pérdida supera save-interval (30 s)" );
        }
        ps_ok( 5, "movido a " + pos_f2 + " sin forzar: el lote PERIÓDICO lo guardó " + std::to_string(
                   static_cast<int>( gap_s ) ) + " s después del forzado (<= 30 pasos + 5 s); movido a " +
               pos_of( f3 ) + " y proceso TERMINADO (kill -9): la fila conserva el último lote (" + pos_f2 +
               ", guardado hace " + std::to_string( after.saved_age_s ) + " s)" );
    }

    // ---- Step 6: stale lock (crash evidence) removed; fixture rows written.
    watchdog.arm( 6, 60 );
    const std::string lock = c.user_dir + "save/" + world_name + "/server.lock";
    if( !std::filesystem::exists( lock, ec ) ) {
        return ps_fail( c, 6, "no quedó el cerrojo " + lock + " (¿el hijo salió limpio?)" );
    }
    std::filesystem::remove( lock, ec );
    if( ec ) {
        return ps_fail( c, 6, "no se pudo quitar el cerrojo obsoleto: " + ec.message() );
    }
    const std::string data_a = periodic.data;
    const int sv_engine = std::atoi( engine_sv.c_str() );
    // Every fixture but the collision one gets its OWN data.id (it must be
    // denied for its own reason, not by id_collision); `reason` is what the
    // server must log for it.
    struct fixture {
        std::string account;
        std::string expr;  // SQL over $3 = A's data, $5 = this fixture's id
        long long data_id;
        std::optional<std::string> sv;
        std::string what;
        std::string reason;
        std::string id;
        std::string fp;
    };
    const std::string with_id = "jsonb_set($3::jsonb, '{id}', to_jsonb($5::int))";
    std::vector<fixture> fixtures = {
        { acc_e, with_id, id_a, std::to_string( sv_engine ), "id repetido de un avatar vivo (colisión)", "id_collision", "", "" },
        { acc_f, with_id, id_a + 600, std::to_string( sv_engine + 1000 ), "savegame_version más nueva que el motor", "newer_version", "", "" },
        { acc_g, with_id, id_a + 700, std::nullopt, "savegame_version NULL con datos", "null_version_with_data", "", "" },
        {
            // ($3 is referenced, then removed, so every statement types it.)
            acc_h, "(jsonb_build_object('id', $5::int, 'name', 'perstest-h') || "
            "(jsonb_build_object('x', $3::jsonb) - 'x'))", id_a + 500,
            std::to_string( sv_engine ), "forma inválida (sin location/body/skills)", "invalid_data", "", ""
        },
        {
            // (skills.survival = "x" is NOT enough: the skills loader uses
            // member.read(), which swallows type errors; avatar::load calls
            // get_array( "points_of_interest" ), which throws on a string.)
            acc_i, "jsonb_set(" + with_id + ", '{points_of_interest}', '\"x\"'::jsonb)", id_a + 800,
            std::to_string( sv_engine ), "tipo erróneo que el cargador rechaza (points_of_interest = \"x\")",
            "load_exception", "", ""
        },
        { acc_j, with_id, 1000000000LL, std::to_string( sv_engine ), "data.id 1000000000 (> 999999999)", "invalid_data", "", "" },
        {
            acc_u, "regexp_replace(" + with_id + "::text, '\"uid\": [0-9]+', '\"uid\": 9223372036854775807', 'g')::jsonb",
            id_a + 900, std::to_string( sv_engine ), "uid de objeto INT64_MAX (hostil)", "uid_out_of_range", "", ""
        },
    };
    for( fixture &f : fixtures ) {
        const db_result q = c.db->query( "insert into characters (account_id, world_id, name, data, "
                                         "savegame_version) values ($1::uuid, $2::uuid, 'perstest-fixture', " + f.expr +
                                         ", $4::int) returning id::text", { f.account, c.world_id, data_a, f.sv,
                                                 std::to_string( f.data_id )
                                                                           } );
        if( !q.ok || q.rows.size() != 1 ) {
            return ps_fail( c, 6, "no se pudo insertar la fila de prueba (" + f.what + "): " + q.sqlstate + " " +
                            q.error );
        }
        f.id = q.value( 0, 0 );
        f.fp = row_fingerprint( c.row_by_id( f.id ) );
    }
    ps_ok( 6, "cerrojo obsoleto del mundo retirado (prueba del cierre sucio); " + std::to_string(
               fixtures.size() ) + " filas defectuosas insertadas (colisión, versión nueva, NULL con datos, "
           "forma inválida, excepción del cargador, id > 999999999, uid INT64_MAX)" );

    // ================= PHASE B =================
    // ---- Step 7: child 2 loads the same world.
    watchdog.arm( 7, 660 );
    if( !c.start_child( 2, false, 5, err ) ) {
        return ps_fail( c, 7, "arranque del hijo 2: " + err );
    }
    ps_ok( 7, "servidor hijo 2 (mismo mundo cargado de disco, --save-interval-sec 5) listo" );

    // ---- Step 7b (I4): the BOOT-time reservation alone. Before A is
    // admitted, D (id below A's) is loaded and creates an NPC: only the
    // reservation made at startup (max stored data.id) keeps that NPC off
    // the stored ids (D's own admission only raises above D).
    watchdog.arm( 7, 90 );
    {
        const long long max_id = c.max_stored_id();
        if( !c.connect( cd, acc_d, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 7, "admisión de D en la fase B: " + err );
        }
        reply r7;
        if( !c.command( cd, "spawn_npc", r7 ) || !r7.ok ) {
            return ps_fail( c, 7, "spawn_npc de D: " + r7.raw );
        }
        if( r7.num( "npc_id" ) <= max_id ) {
            return ps_fail( c, 7, "con solo D cargado el NPC recibió el id " + r7.get( "npc_id" ) +
                            " <= id máximo almacenado " + std::to_string( max_id ) +
                            " (sin reserva al arrancar)" );
        }
        c.disconnect( cd );
        ps_ok( 7, "reserva al arrancar: con solo D cargado (id " + std::to_string( id_d ) +
               "), un NPC nuevo recibe id " + r7.get( "npc_id" ) + " > id máximo almacenado " +
               std::to_string( max_id ) );
    }

    // ---- Step 8: A restored from the row as it was at the last batch save.
    watchdog.arm( 8, 90 );
    if( !c.connect( ca, acc_a, ack, err ) || ack.accepted != 1 ) {
        return ps_fail( c, 8, "readmisión de A: " + err );
    }
    reply r8;
    if( !c.command( ca, "status", r8 ) || !r8.ok ) {
        return ps_fail( c, 8, "status de A restaurado: " + r8.raw );
    }
    {
        std::vector<std::string> bad;
        if( r8.get( "uuid" ) != uuid_a ) {
            bad.push_back( "uuid " + r8.get( "uuid" ) );
        }
        if( r8.num( "id" ) != id_a ) {
            bad.push_back( "id " + r8.get( "id" ) + " != " + std::to_string( id_a ) );
        }
        if( pos_of( r8 ) != pos_f2 ) {
            bad.push_back( "posición " + pos_of( r8 ) + " != " + pos_f2 );
        }
        if( r8.get( "source" ) != "row" ) {
            bad.push_back( "origen " + r8.get( "source" ) + " != row" );
        }
        if( r8.get( "hp_arm_l" ) != f1.get( "hp_arm_l" ) ) {
            bad.push_back( "brazo izq. " + r8.get( "hp_arm_l" ) + " != " + f1.get( "hp_arm_l" ) );
        }
        if( r8.num( "ammo" ) != 23 ) {
            bad.push_back( "9mm " + r8.get( "ammo" ) );
        }
        if( r8.get( "skill" ) != f1.get( "skill" ) || r8.get( "exercise" ) != f1.get( "exercise" ) ) {
            bad.push_back( "habilidad " + r8.get( "skill" ) + "/" + r8.get( "exercise" ) );
        }
        if( !bad.empty() ) {
            std::string all;
            for( const std::string &b : bad ) {
                all += ( all.empty() ? "" : "; " ) + b;
            }
            return ps_fail( c, 8, "estado restaurado distinto del último lote: " + all );
        }
    }
    ps_ok( 8, "A restaurado tras el kill -9: id " + std::to_string( id_a ) + ", posición " + pos_f2 +
           " del lote periódico (no la no guardada " + pos_of( f3 ) + "), brazo izq. " + r8.get( "hp_arm_l" ) +
           ", 9mm x23, supervivencia " + r8.get( "skill" ) + "/" + r8.get( "exercise" ) +
           "; pérdida = solo lo posterior al último lote (" + std::to_string( ( ps_now_ms() - kill_ms ) / 1000 ) +
           " s desde el kill)" );

    // ---- Step 9: ids of the restored characters are never reused.
    watchdog.arm( 9, 60 );
    reply r9;
    if( !c.command( ca, "spawn_npc", r9 ) || !r9.ok ) {
        return ps_fail( c, 9, "spawn_npc: " + r9.raw );
    }
    {
        const long long npc_id = r9.num( "npc_id" );
        const long long max_saved = std::max( id_a, id_d );
        if( npc_id <= max_saved ) {
            return ps_fail( c, 9, "el NPC creado tras restaurar recibió el id " + std::to_string( npc_id ) +
                            " <= id máximo guardado " + std::to_string( max_saved ) +
                            " (contadores no reservados)" );
        }
        ps_ok( 9, "NPC creado después recibe id " + std::to_string( npc_id ) + " > ids guardados (A " +
               std::to_string( id_a ) + ", D " + std::to_string( id_d ) + "); next_item_uid " + r9.get(
                   "next_item_uid" ) + " > uid máximo de A " + r9.get( "max_uid" ) );
        if( r9.num( "next_item_uid" ) <= r9.num( "max_uid" ) ) {
            return ps_fail( c, 9, "next_item_uid no supera el uid máximo de los objetos de A" );
        }
    }

    // ---- Step 10: bad rows are denied, the rows stay untouched, the server lives.
    watchdog.arm( 10, 180 );
    for( fixture &f : fixtures ) {
        client cx;
        if( !c.connect( cx, f.account, ack, err ) ) {
            return ps_fail( c, 10, f.what + ": sin respuesta de admisión: " + err );
        }
        NetReject code = ack.reject_code;
        bool got = ack.accepted == 0;
        if( ack.accepted == 1 ) {
            code = c.wait_denied( cx, 15000, got );
        }
        if( !got || code != NetReject::unavailable ) {
            return ps_fail( c, 10, f.what + ": no se negó con 'unavailable' (obtenido " + std::string(
                                got ? net_reject_name( code ) : "nada: ADMITIDO" ) + ")" );
        }
        c.disconnect( cx );
        const std::string fp = row_fingerprint( c.row_by_id( f.id ) );
        if( fp != f.fp ) {
            return ps_fail( c, 10, f.what + ": la fila CAMBIÓ tras la negación" );
        }
        if( !c.child_logged_reason( f.id, f.reason ) ) {
            return ps_fail( c, 10, f.what + ": negada pero NO por el motivo esperado '" + f.reason + "'" );
        }
        ps_ok( 10, f.what + " -> negada (unavailable) con motivo " + f.reason + ", fila intacta" );
    }
    if( !c.command( ca, "status", st ) || !st.ok ) {
        return ps_fail( c, 10, "el servidor no responde tras las negaciones: " + st.raw );
    }

    // ---- Step 11: disconnect saves.
    watchdog.arm( 11, 60 );
    reply r11;
    if( !c.command( ca, "move", r11 ) || !r11.ok ) {
        return ps_fail( c, 11, "move: " + r11.raw );
    }
    const std::string pos_m = pos_of( r11 );
    c.disconnect( ca );
    if( !c.wait_row( acc_a, 20000, [&]( const db_row & r ) {
    return loc_text( r.location ) == pos_m;
    }, ra ) ) {
        return ps_fail( c, 11, "al desconectar no se guardó: location=" + loc_text( ra.location ) +
                        " esperado " + pos_m );
    }
    ps_ok( 11, "A movido a " + pos_m + " y desconectado: la fila tiene esa posición (version " +
           std::to_string( ra.version ) + ")" );

    // ---- Step 12: reconnect + replacement (old processed before the new avatar).
    watchdog.arm( 12, 90 );
    client c1;
    if( !c.connect( c1, acc_a, ack, err ) || ack.accepted != 1 ) {
        return ps_fail( c, 12, "reconexión de A: " + err );
    }
    reply r12;
    if( !c.command( c1, "status", r12 ) || !r12.ok || pos_of( r12 ) != pos_m ||
        r12.get( "source" ) != "handoff" ) {
        return ps_fail( c, 12, "A reconectado no continúa del estado en memoria en " + pos_m + ": " +
                        r12.raw );
    }
    client c2;
    if( !c.connect( c2, acc_a, ack, err ) || ack.accepted != 1 ) {
        return ps_fail( c, 12, "la conexión nueva de A no fue admitida (" + ( err.empty() ?
                        std::string( net_reject_name( ack.reject_code ) ) : err ) + ")" );
    }
    {
        bool got = false;
        const NetReject code = c.wait_denied( c1, 10000, got );
        if( !got || code != NetReject::replaced ) {
            return ps_fail( c, 12, "la conexión vieja no recibió 'replaced' (" + std::string( got ?
                            net_reject_name( code ) : "nada" ) + ")" );
        }
        c.disconnect( c1 );
        bool denied2 = false;
        c.wait_denied( c2, 2000, denied2 );
        if( denied2 ) {
            return ps_fail( c, 12, "la conexión nueva fue NEGADA tras el reemplazo" );
        }
    }
    reply r12b;
    if( !c.command( c2, "status", r12b ) || !r12b.ok ) {
        return ps_fail( c, 12, "status de la conexión nueva: " + r12b.raw );
    }
    if( pos_of( r12b ) != pos_m || r12b.num( "avatars" ) != 2 || r12b.num( "conflicts" ) != 0 ||
        r12b.get( "uuid" ) != uuid_a || r12b.get( "source" ) != "handoff" ) {
        return ps_fail( c, 12, "tras el reemplazo: " + r12b.raw + " (esperado pos " + pos_m +
                        ", avatars=2, conflicts=0, source=handoff)" );
    }
    ps_ok( 12, "reconexión continúa en " + pos_m + " desde el estado en memoria (source=handoff); "
           "segunda conexión: la vieja recibe 'replaced', la nueva sigue con el MISMO personaje "
           "(source=handoff), un único avatar del jugador, 0 conflictos de versión" );

    // ---- Step 12b (I7): reconnect while the final save is still QUEUED
    // (database down): the unsaved position comes back from memory.
    watchdog.arm( 12, 120 );
    {
        reply mv;
        reply s0;
        if( !c.command( c2, "move", mv ) || !mv.ok ) {
            return ps_fail( c, 12, "move: " + mv.raw );
        }
        const std::string pos_n = pos_of( mv );
        if( !c.command( c2, "db_down 1", s0 ) || !s0.ok ) {
            return ps_fail( c, 12, "db_down 1: " + s0.raw );
        }
        // A job already in flight when the outage starts may still land:
        // let it finish before taking the baseline (5-step batches here).
        c.pump_all( 2500 );
        const db_row before = c.alive_row( acc_a );
        c.disconnect( c2 );
        c.pump_all( 1500 );
        if( !c.connect( c2, acc_a, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 12, "reconexión con el guardado final en cola: " + ( err.empty() ?
                            std::string( net_reject_name( ack.reject_code ) ) : err ) );
        }
        bool denied = false;
        c.wait_denied( c2, 1500, denied );
        reply r;
        if( denied || !c.command( c2, "status", r ) || !r.ok ) {
            return ps_fail( c, 12, "reconexión con el guardado final en cola NEGADA: " + r.raw );
        }
        const db_row during = c.alive_row( acc_a );
        c.command( c2, "db_down 0", s0 );
        if( pos_of( r ) != pos_n || r.get( "source" ) != "handoff" || during.version != before.version ) {
            return ps_fail( c, 12, "con la base caída la reconexión no reanudó la posición NO guardada " +
                            pos_n + ": " + r.raw + " (version fila " + std::to_string( before.version ) + " -> " +
                            std::to_string( during.version ) + ")" );
        }
        ps_ok( 12, "base caída + desconexión (guardado final en cola) + reconexión: reanuda la posición NO "
               "guardada " + pos_n + " desde memoria (source=handoff; la fila sigue en version " +
               std::to_string( before.version ) + ")" );
    }

    // ---- Step 12c: placement: the saved tile is occupied -> nearest free tile.
    watchdog.arm( 12, 120 );
    {
        reply r0;
        if( !c.command( c2, "status", r0 ) || !r0.ok ) {
            return ps_fail( c, 12, "status: " + r0.raw );
        }
        const std::vector<long long> p0 = ints_in( pos_of( r0 ) );
        c.disconnect( c2 );
        c.pump_all( 1500 );
        if( !c.connect( cd, acc_d, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 12, "admisión de D: " + err );
        }
        reply g;
        if( !c.command( cd, "goto " + std::to_string( p0[0] ) + " " + std::to_string( p0[1] ) + " " +
                        std::to_string( p0[2] ), g ) || !g.ok || pos_of( g ) != pos_of( r0 ) ) {
            return ps_fail( c, 12, "goto de D a la casilla de A: " + g.raw );
        }
        if( !c.connect( c2, acc_a, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 12, "readmisión de A con su casilla ocupada: " + err );
        }
        reply r;
        if( !c.command( c2, "status", r ) || !r.ok ) {
            return ps_fail( c, 12, "status: " + r.raw );
        }
        const std::vector<long long> p1 = ints_in( pos_of( r ) );
        const long long cheb = std::max( std::llabs( p1[0] - p0[0] ), std::llabs( p1[1] - p0[1] ) );
        if( pos_of( r ) == pos_of( r0 ) || p1[2] != p0[2] || cheb < 1 || cheb > 2 ) {
            return ps_fail( c, 12, "colocación con la casilla ocupada: A en " + pos_of( r ) + ", D en " +
                            pos_of( r0 ) );
        }
        c.disconnect( cd );
        ps_ok( 12, "colocación: con D sobre la casilla guardada " + pos_of( r0 ) + ", A aparece en la libre "
               "más cercana " + pos_of( r ) + " (distancia " + std::to_string( cheb ) + ")" );
    }

    // ---- Step 13: periodic batch save, hash skip, world clock.
    watchdog.arm( 13, 90 );
    {
        db_row before = c.alive_row( acc_a );
        db_row after;
        if( !c.wait_row( acc_a, 5 * 3 * 1000 + 10000, [&]( const db_row & r ) {
        return r.version > before.version;
    }, after ) ) {
            return ps_fail( c, 13, "ningún guardado periódico en 25 s (version " + std::to_string(
                                before.version ) + ")" );
        }
        // Two CONSECUTIVE periodic saves (nothing forced in between): their
        // gap measures the real batch period (5 steps here).
        db_row next;
        if( !c.wait_row( acc_a, 5 * 3 * 1000 + 10000, [&]( const db_row & r ) {
        return r.version > after.version;
    }, next ) ) {
            return ps_fail( c, 13, "no llegó un segundo guardado periódico" );
        }
        const double period_s = next.saved_epoch - after.saved_epoch;
        if( period_s <= 0.0 || period_s > 5.0 + 3.0 ) {
            return ps_fail( c, 13, "hueco entre dos guardados periódicos = " + std::to_string( period_s ) +
                            " s (esperado <= 5 pasos + 3 s)" );
        }
        reply h;
        if( !c.command( c2, "hash_check", h ) || !h.ok ) {
            return ps_fail( c, 13, "hash_check: " + h.raw );
        }
        if( h.num( "deterministic" ) != 1 || h.num( "second_skipped" ) < 1 ||
            h.num( "second_enqueued" ) != 0 || h.num( "clock_enqueued" ) < 1 ) {
            return ps_fail( c, 13, "hash/reloj: " + h.raw );
        }
        ps_ok( 13, "guardado periódico sin forzar (version " + std::to_string( before.version ) + " -> " +
               std::to_string( after.version ) + " -> " + std::to_string( next.version ) +
               ", hueco medido entre dos lotes periódicos " + std::to_string( period_s ).substr( 0, 4 ) +
               " s <= 5 pasos + 3 s); store() determinista y un lote repetido sin cambios "
               "no encola nada (" + h.get( "second_skipped" ) + " omitidos por hash); reloj del mundo "
               "encolado en cada lote (" + h.get( "clock_enqueued" ) + ")" );
    }

    // ---- Step 14: a version conflict never overwrites the row.
    watchdog.arm( 14, 120 );
    {
        client ck;
        if( !c.connect( ck, acc_k, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 14, "admisión de K: " + err );
        }
        db_row rk;
        if( !c.wait_row( acc_k, 20000, []( const db_row & r ) {
        return r.found && r.version >= 1 && !r.savegame_version.empty();
        }, rk ) ) {
            return ps_fail( c, 14, "K sin guardado de creación" );
        }
        const db_result q = c.db->query( "update characters set version = version + 1, data = "
                                         "jsonb_set(data, '{name}', to_jsonb('perstest-conflict-marker'::text)) where id = $1::uuid "
                                         "returning version", { rk.id } );
        if( !q.ok || q.rows.size() != 1 ) {
            return ps_fail( c, 14, "no se pudo simular el otro escritor: " + q.sqlstate + " " + q.error );
        }
        const long long v_ext = std::strtoll( q.value( 0, 0 ).c_str(), nullptr, 10 );
        reply rs;
        c.command( ck, "move", rs );
        c.command( ck, "save_batch", rs );
        bool got = false;
        const NetReject code = c.wait_denied( ck, 20000, got );
        if( !got || code != NetReject::unavailable ) {
            return ps_fail( c, 14, "tras el conflicto la conexión de K no se cerró con 'unavailable' (" +
                            std::string( got ? net_reject_name( code ) : "nada" ) + ")" );
        }
        c.disconnect( ck );
        c.pump_all( 12000 );
        const db_row after = c.row_by_id( rk.id );
        if( after.version != v_ext || after.data.find( "perstest-conflict-marker" ) == std::string::npos ) {
            return ps_fail( c, 14, "la fila del otro escritor fue SOBRESCRITA (version " + std::to_string(
                                after.version ) + ", esperado " + std::to_string( v_ext ) + ")" );
        }
        ps_ok( 14, "otro escritor sube la versión de K: el guardado da conflicto, se relee la fila, K se "
               "expulsa (unavailable) sin guardar y la fila ajena queda intacta (version " +
               std::to_string( v_ext ) + ")" );
    }

    // ---- Step 14b (C1): a readmission while the writer still holds OLD jobs
    // of that character must not re-register it: the old save would land on
    // the newer row.
    watchdog.arm( 14, 180 );
    {
        client cq;
        if( !c.connect( cq, acc_q, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 14, "admisión de Q: " + err );
        }
        db_row rq;
        if( !c.wait_row( acc_q, 20000, []( const db_row & r ) {
        return r.found && r.version >= 1 && !r.savegame_version.empty();
        }, rq ) ) {
            return ps_fail( c, 14, "Q sin guardado de creación" );
        }
        reply s0;
        if( !c.command( c2, "db_down 1", s0 ) || !s0.ok ) {
            return ps_fail( c, 14, "db_down 1: " + s0.raw );
        }
        c.command( cq, "move", s0 );
        c.command( cq, "save_batch", s0 ); // stays queued (database "down")
        const db_result q = c.db->query( "update characters set version = version + 1, data = "
                                         "jsonb_set(data, '{name}', to_jsonb('perstest-newer-row'::text)) where id = $1::uuid "
                                         "returning version", { rq.id } );
        if( !q.ok || q.rows.size() != 1 ) {
            return ps_fail( c, 14, "no se pudo escribir la fila más nueva de Q: " + q.sqlstate );
        }
        const long long v_new = std::strtoll( q.value( 0, 0 ).c_str(), nullptr, 10 );
        c.command( c2, "force_conflict " + rq.id, s0 );
        bool got = false;
        NetReject code = c.wait_denied( cq, 20000, got );
        if( !got || code != NetReject::unavailable ) {
            c.command( c2, "db_down 0", s0 );
            return ps_fail( c, 14, "Q no fue expulsado tras el conflicto (" + std::string( got ?
                            net_reject_name( code ) : "nada" ) + ")" );
        }
        c.disconnect( cq );
        // Readmission with Q's old save still queued: must be refused.
        client cq2;
        if( !c.connect( cq2, acc_q, ack, err ) ) {
            c.command( c2, "db_down 0", s0 );
            return ps_fail( c, 14, "readmisión de Q sin respuesta: " + err );
        }
        code = ack.reject_code;
        got = ack.accepted == 0;
        if( ack.accepted == 1 ) {
            code = c.wait_denied( cq2, 10000, got );
        }
        c.disconnect( cq2 );
        c.command( c2, "db_down 0", s0 );
        if( !got || code != NetReject::unavailable || !c.child_logged_reason( rq.id, "writer_busy" ) ) {
            return ps_fail( c, 14, "readmisión de Q con trabajos viejos en cola ADMITIDA (o sin motivo "
                            "writer_busy): " + std::string( got ? net_reject_name( code ) : "admitida" ) );
        }
        c.pump_all( 15000 );
        const db_row after = c.row_by_id( rq.id );
        if( after.version != v_new || after.data.find( "perstest-newer-row" ) == std::string::npos ) {
            return ps_fail( c, 14, "el guardado viejo de Q aterrizó sobre la fila más nueva (version " +
                            std::to_string( after.version ) + ", esperado " + std::to_string( v_new ) + ")" );
        }
        // Once the old job is gone the character is admitted from the row.
        const long long end = ps_now_ms() + 40000;
        reply r;
        for( ;; ) {
            client cq3;
            if( c.connect( cq3, acc_q, ack, err ) && ack.accepted == 1 ) {
                bool denied = false;
                c.wait_denied( cq3, 1500, denied );
                if( !denied && c.command( cq3, "status", r ) && r.ok ) {
                    c.disconnect( cq3 );
                    break;
                }
            }
            c.disconnect( cq3 );
            if( ps_now_ms() > end ) {
                return ps_fail( c, 14, "Q no se pudo readmitir tras drenar el escritor" );
            }
            c.pump_all( 2000 );
        }
        if( r.get( "source" ) != "row" ) {
            return ps_fail( c, 14, "Q readmitido sin cargar la fila: " + r.raw );
        }
        ps_ok( 14, "conflicto con un guardado viejo de Q en cola: la readmisión se niega (writer_busy) hasta "
               "que el escritor lo descarta; la fila más nueva queda intacta (version " + std::to_string(
                   v_new ) + ") y después Q entra cargado de la fila" );
    }

    // ---- Step 14c (I6): a permanent save failure kicks the player (no play
    // without persistence) and leaves the row as it was.
    watchdog.arm( 14, 120 );
    {
        client cp;
        if( !c.connect( cp, acc_p, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 14, "admisión de P: " + err );
        }
        db_row rp;
        if( !c.wait_row( acc_p, 20000, []( const db_row & r ) {
        return r.found && r.version >= 1 && !r.savegame_version.empty();
        }, rp ) ) {
            return ps_fail( c, 14, "P sin guardado de creación" );
        }
        reply s0;
        c.command( cp, "poison_name", s0 );
        c.command( cp, "save_batch", s0 );
        bool got = false;
        const NetReject code = c.wait_denied( cp, 20000, got );
        c.disconnect( cp );
        if( !got || code != NetReject::unavailable || !c.child_logged_reason( rp.id, "save_failed" ) ) {
            return ps_fail( c, 14, "tras un fallo permanente de guardado P no fue expulsado con "
                            "'unavailable' y motivo save_failed (" + std::string( got ? net_reject_name( code ) : "nada" ) +
                            ")" );
        }
        const db_row after = c.row_by_id( rp.id );
        if( after.version != rp.version || after.data.find( "poison" ) != std::string::npos ) {
            return ps_fail( c, 14, "la fila de P cambió tras el fallo permanente" );
        }
        ps_ok( 14, "fallo permanente de guardado (\\u0000 en el nombre -> 22P05): P expulsado (unavailable, "
               "save_failed) y la fila conserva el último guardado bueno (version " + std::to_string( rp.version ) +
               ")" );
    }

    // ---- Step 15: database outage during play.
    watchdog.arm( 15, 150 );
    {
        reply s0;
        if( !c.command( c2, "db_down 1", s0 ) || !s0.ok ) {
            return ps_fail( c, 15, "db_down 1: " + s0.raw );
        }
        c.pump_all( 2500 ); // a job in flight when the outage starts may still land
        const db_row before = c.alive_row( acc_a );
        reply mv;
        c.command( c2, "move", mv );
        const std::string pos_d = pos_of( mv );
        c.command( c2, "save_batch", s0 );
        reply t0, t1;
        c.command( c2, "status", t0 );
        c.pump_all( 6000 );
        if( !c.command( c2, "status", t1 ) || !t1.ok ) {
            return ps_fail( c, 15, "el servidor no responde con la base caída: " + t1.raw );
        }
        const db_row during = c.alive_row( acc_a );
        if( t1.num( "turn" ) - t0.num( "turn" ) < 3 ) {
            return ps_fail( c, 15, "el tick se paró con la base caída (turn " + t0.get( "turn" ) + " -> " +
                            t1.get( "turn" ) + ")" );
        }
        if( during.version != before.version ) {
            return ps_fail( c, 15, "se escribió con la base 'caída' (inyección de fallo inactiva)" );
        }
        if( !c.command( c2, "db_down 0", s0 ) || !s0.ok ) {
            return ps_fail( c, 15, "db_down 0: " + s0.raw );
        }
        db_row after;
        if( !c.wait_row( acc_a, 40000, [&]( const db_row & r ) {
        return r.version > before.version && loc_text( r.location ) == pos_d;
        }, after ) ) {
            return ps_fail( c, 15, "los guardados en cola no llegaron al volver la base" );
        }
        // A real backend loss: terminate the writer's session; it reconnects.
        const db_result kill = c.db->query( "select count(pg_terminate_backend(pid)) from pg_stat_activity "
                                            "where usename = current_user and application_name = 'cataclysm-server-writer' "
                                            "and pid <> pg_backend_pid()" );
        c.command( c2, "move", mv );
        const std::string pos_e = pos_of( mv );
        c.command( c2, "save_batch", s0 );
        db_row after2;
        if( !c.wait_row( acc_a, 30000, [&]( const db_row & r ) {
        return loc_text( r.location ) == pos_e;
        }, after2 ) ) {
            return ps_fail( c, 15, "tras terminar la sesión del escritor no se volvió a guardar" );
        }
        ps_ok( 15, "con la base caída el tick sigue (turn " + t0.get( "turn" ) + " -> " + t1.get( "turn" ) +
               ") y nada se escribe; al volver se escribe lo encolado (version " + std::to_string(
                   before.version ) + " -> " + std::to_string( after.version ) + "); sesión del escritor "
               "terminada (" + kill.value( 0, 0 ) + " backend) -> reconecta y guarda" );
    }

    // ---- Step 16: an avatar saved in the middle of an activity reloads.
    watchdog.arm( 16, 120 );
    {
        reply ra16;
        if( !c.command( c2, "activity", ra16 ) || !ra16.ok ) {
            return ps_fail( c, 16, "activity: " + ra16.raw );
        }
        // I1: references that only make sense in the saving session.
        reply rdg;
        if( !c.command( c2, "dangle", rdg ) || !rdg.ok || rdg.get( "in_vehicle" ) != "1" ||
            rdg.get( "riding" ) != "1" || rdg.get( "grab" ) != "1" ) {
            return ps_fail( c, 16, "dangle: " + rdg.raw );
        }
        const db_row before = c.alive_row( acc_a );
        c.command( c2, "save_batch", st );
        db_row saved;
        if( !c.wait_row( acc_a, 20000, [&]( const db_row & r ) {
        return r.version > before.version && r.data.find( "\"activity\"" ) != std::string::npos &&
               r.data.find( "\"in_vehicle\": true" ) != std::string::npos;
        }, saved ) ) {
            return ps_fail( c, 16, "el guardado con actividad y referencias colgantes no llegó" );
        }
        c.disconnect( c2 );
        if( !c.connect( cd, acc_d, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 16, "admisión de D: " + err );
        }
        reply pg;
        const long long end = ps_now_ms() + 30000;
        for( ;; ) {
            c.command( cd, "purge_handoff", pg );
            if( pg.ok && pg.num( "remaining_for", 1 ) == 0 ) {
                break;
            }
            if( ps_now_ms() > end ) {
                return ps_fail( c, 16, "el estado de A en memoria no se liberó: " + pg.raw );
            }
            c.pump_all( 500 );
        }
        // N4: a mount and a last target that DO resolve in this session (the
        // temporary id of a live monster), so only the sanitizer clears them;
        // N1: a REAL in-progress world mission assigned to D, referenced as
        // A's active mission: it must survive A's load and A must not keep it.
        reply mt;
        reply mm;
        if( !c.command( cd, "monster_tempid", mt ) || !mt.ok ) {
            return ps_fail( c, 16, "monster_tempid: " + mt.raw );
        }
        if( !c.command( cd, "make_mission", mm ) || !mm.ok || mm.num( "in_progress" ) != 1 ) {
            return ps_fail( c, 16, "make_mission: " + mm.raw );
        }
        const std::string tempid = mt.get( "tempid" );
        const std::string muid = mm.get( "uid" );
        {
            const db_result q = c.db->query( "update characters set version = version + 1, data = data || "
                                             "jsonb_build_object('mounted_creature', $2::int, 'last_target', $2::int, "
                                             "'last_target_type', -1, 'active_missions', jsonb_build_array($3::int), "
                                             "'active_mission', $3::int) where id = $1::uuid returning version",
            { saved.id, tempid, muid } );
            if( !q.ok || q.rows.size() != 1 ) {
                return ps_fail( c, 16, "no se pudo añadir montura/objetivo/misión colgantes: " + q.sqlstate );
            }
        }
        client c3;
        if( !c.connect( c3, acc_a, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 16, "readmisión de A con actividad guardada: " + ( err.empty() ?
                            std::string( net_reject_name( ack.reject_code ) ) : err ) );
        }
        reply r16;
        if( !c.command( c3, "status", r16 ) || !r16.ok || r16.get( "source" ) != "row" ) {
            return ps_fail( c, 16, "A no se cargó de la fila: " + r16.raw );
        }
        {
            std::string dirty;
            for( const char *k : {
                     "in_vehicle", "controlling", "grab", "riding", "mounted", "last_target", "backlog", "destination"
                 } ) {
                if( r16.num( k, 1 ) != 0 ) {
                    dirty += std::string( " " ) + k + "=" + r16.get( k );
                }
            }
            if( r16.get( "activity" ) != "none" ) {
                dirty += " activity=" + r16.get( "activity" ) + " (objetivo no resoluble y no cancelada)";
            }
            if( r16.num( "missions", 1 ) != 0 || r16.get( "active_mission" ) != "-1" ) {
                dirty += " missions=" + r16.get( "missions" ) + " active_mission=" + r16.get( "active_mission" ) +
                         " (misión de otro personaje)";
            }
            reply me;
            if( !c.command( cd, "mission_exists " + muid, me ) || me.num( "exists" ) != 1 ||
                me.num( "in_progress" ) != 1 || me.num( "assigned" ) != id_d ) {
                dirty += " la misión " + muid + " de D ya NO existe en el mundo tras cargar a A (" + me.raw + ")";
            }
            if( !dirty.empty() ) {
                return ps_fail( c, 16, "tras cargar quedan referencias colgantes:" + dirty );
            }
            reply t0;
            reply t1;
            c.command( c3, "status", t0 );
            c.pump_all( 4000 );
            if( !c.command( c3, "status", t1 ) || !t1.ok || t1.num( "turn" ) - t0.num( "turn" ) < 3 ||
                t1.get( "uuid" ) != t0.get( "uuid" ) ) {
                return ps_fail( c, 16, "el avatar saneado no sigue varios turnos: " + t1.raw );
            }
        }
        ps_ok( 16, "A guardado durante una actividad (" + ra16.get( "activity" ) + ", objetivo dentro de un "
               "contenedor) con vehículo/control/agarre, montura y objetivo QUE RESUELVEN (monstruo vivo) y una misión en curso de D, recargado DESDE LA FILA "
               "sin error y saneado: actividad cancelada (objetivo no resoluble), in_vehicle, controlling, "
               "grab, riding, mounted, last_target, backlog y destination a 0, A sin la misión de D y la misión sigue en el mundo (en curso, asignada a D); sigue varios turnos" );

        // ---- Step 17: death is persistent; the next admission creates a new character.
        watchdog.arm( 17, 120 );
        const db_row alive = c.alive_row( acc_a );
        reply rk;
        c.command( c3, "kill", rk );
        bool got = false;
        c.wait_denied( c3, 15000, got );
        if( !got || !c.has_packet( c3, NET_MSG_CHARACTER_DIED ) ) {
            return ps_fail( c, 17, "el cliente no recibió el aviso de muerte y el cierre" );
        }
        c.disconnect( c3 );
        db_row dead;
        const long long dend = ps_now_ms() + 20000;
        for( ;; ) {
            dead = c.row_by_id( alive.id );
            if( dead.status == "dead" ) {
                break;
            }
            if( ps_now_ms() > dend ) {
                return ps_fail( c, 17, "la fila no pasó a 'dead' (status " + dead.status + ")" );
            }
            c.pump_all( 250 );
        }
        c.pump_all( 12000 );
        const db_row later = c.row_by_id( alive.id );
        if( later.version != dead.version || later.died_at.empty() ) {
            return ps_fail( c, 17, "se escribió algo después de la muerte (version " + std::to_string(
                                dead.version ) + " -> " + std::to_string( later.version ) + ")" );
        }
        client c4;
        if( !c.connect( c4, acc_a, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 17, "admisión tras la muerte: " + err );
        }
        db_row fresh;
        if( !c.wait_row( acc_a, 20000, [&]( const db_row & r ) {
        return r.found && r.id != alive.id && r.version >= 1;
        }, fresh ) ) {
            return ps_fail( c, 17, "tras la muerte no se creó un personaje NUEVO" );
        }
        reply r17;
        if( !c.command( c4, "status", r17 ) || r17.get( "uuid" ) != fresh.id ) {
            return ps_fail( c, 17, "el avatar nuevo no es la fila nueva: " + r17.raw );
        }
        ps_ok( 17, "muerte: aviso al cliente + cierre, fila 'dead' (version " + std::to_string(
                   dead.version ) + ", died_at puesto) sin escrituras posteriores; la siguiente admisión crea "
               "un personaje NUEVO (" + fresh.id + ")" );
        c.disconnect( c4 );
    }

    // ---- Step 17b: two admissions of one account applied in the SAME tick
    // (the tick was busy): the replaced one builds nothing.
    watchdog.arm( 17, 120 );
    {
        const std::string &acc_s = c.accounts[12];
        c.pump_all( 3000 ); // step 17's last departure first: stable baseline
        reply g0;
        if( !c.command( cd, "gate_stats", g0 ) || !g0.ok ) {
            return ps_fail( c, 17, "17b gate_stats: " + g0.raw );
        }
        const long long base_enqueued = g0.num( "enqueued" );
        const long long base_avatars = g0.num( "avatars" );
        reply h;
        if( !c.command( cd, "hold_admissions 20", h ) || !h.ok ) {
            return ps_fail( c, 17, "17b hold_admissions: " + h.raw );
        }
        client p1;
        client p2;
        client *const probes[2] = { &p1, &p2 };
        for( int n = 0; n < 2; ++n ) {
            client &p = *probes[n];
            p.net = std::make_unique<NetTicketClient>();
            p.account = acc_s;
            if( !p.net->open( "127.0.0.1", c.port, 10000, err ) ||
                !p.net->send_ticket( c.ticket_for( acc_s ) ) ) {
                return ps_fail( c, 17, "17b sonda " + std::to_string( n + 1 ) + ": " + err );
            }
            c.live.push_back( &p );
            // The worker finished this request before the next one is sent:
            // both results wait, in order, for the same tick.
            const long long end = ps_now_ms() + 10000;
            for( ;; ) {
                reply gs;
                if( c.command( cd, "gate_stats", gs ) && gs.ok &&
                    gs.num( "enqueued" ) >= base_enqueued + n + 1 && gs.num( "queued" ) == 0 &&
                    gs.num( "in_flight" ) == 0 ) {
                    break;
                }
                if( ps_now_ms() > end ) {
                    return ps_fail( c, 17, "17b: el trabajador no terminó la sonda: " + gs.raw );
                }
                c.pump_all( 100 );
            }
        }
        if( !c.command( cd, "hold_admissions 0", h ) || !h.ok ) {
            return ps_fail( c, 17, "17b liberar: " + h.raw );
        }
        bool got = false;
        // p1 may see its accepted ack first: wait_denied returns the refusal.
        const NetReject old_code = c.wait_denied( p1, 15000, got );
        if( !got || old_code != NetReject::replaced ) {
            return ps_fail( c, 17, "17b: la sonda vieja no recibió 'replaced'" );
        }
        c.pump_all( 3000 );
        const db_row row_s = c.alive_row( acc_s );
        reply g1;
        c.command( cd, "gate_stats", g1 );
        reply st2;
        if( !c.command( p2, "status", st2 ) || !st2.ok ) {
            return ps_fail( c, 17, "17b: la conexión MÁS NUEVA no está jugando: " + st2.raw +
                            " (avatares " + std::to_string( base_avatars ) + " -> " + g1.get( "avatars" ) + ")" );
        }
        if( !g1.ok || g1.num( "avatars" ) != base_avatars + 1 || st2.get( "uuid" ) != row_s.id ) {
            return ps_fail( c, 17, "17b: se esperaba exactamente un avatar de la cuenta (" + std::to_string(
                                base_avatars ) + " + 1): " + g1.raw + " " + st2.raw );
        }
        c.disconnect( p1 );
        c.disconnect( p2 );
        c.pump_all( 3000 );
        client p3;
        if( !c.connect( p3, acc_s, ack, err ) || ack.accepted != 1 ) {
            return ps_fail( c, 17, "17b: reconexión: " + err );
        }
        c.pump_all( 2000 );
        reply st3;
        reply g2;
        c.command( cd, "gate_stats", g2 );
        if( !c.command( p3, "status", st3 ) || !st3.ok || st3.get( "uuid" ) != row_s.id ||
            g2.num( "avatars" ) != base_avatars + 1 ||
            c.child_logged_reason( row_s.id, "already_in_game" ) ) {
            return ps_fail( c, 17, "17b: la reconexión posterior no quedó jugando: " + st3.raw + " " + g2.raw );
        }
        if( c.child->log_text().find( "admisión obsoleta" ) == std::string::npos ) {
            return ps_fail( c, 17, "17b: las dos admisiones no llegaron en el mismo tick" );
        }
        ps_ok( 17, "(17b) dos admisiones de la misma cuenta en un solo tick: la reemplazada no construye "
               "nada, queda exactamente un avatar (el de la conexión más nueva) y la reconexión posterior "
               "entra" );
        c.disconnect( p3 );
    }

    // ---- Step 18: graceful stop saves everyone and loses nothing.
    watchdog.arm( 18, 180 );
    {
        reply mv;
        if( !c.command( cd, "move", mv ) || !mv.ok ) {
            return ps_fail( c, 18, "move de D: " + mv.raw );
        }
        const std::string pos_s = pos_of( mv );
        reply s;
        c.command( cd, "stop", s );
        int code = -1;
        const long long end = ps_now_ms() + 120000;
        bool exited = false;
        while( ps_now_ms() < end ) {
            c.pump_all( 200 );
            if( c.child->wait_exit( 0, code ) ) {
                exited = true;
                break;
            }
        }
        c.forget( cd );
        if( !exited ) {
            return ps_fail( c, 18, "el servidor no terminó tras la parada ordenada" );
        }
        const std::string log = c.child->log_text();
        const db_row rdd = c.alive_row( acc_d );
        if( code != 0 || loc_text( rdd.location ) != pos_s || log.find( "lost=0" ) == std::string::npos ) {
            return ps_fail( c, 18, "parada: código " + std::to_string( code ) + ", fila de D en " + loc_text(
                                rdd.location ) + " (esperado " + pos_s + "), 'lost=0' en el registro: " +
                            ( log.find( "lost=0" ) == std::string::npos ? "no" : "sí" ) );
        }
        ps_ok( 18, "parada ordenada (como SIGTERM): D guardado en " + pos_s + ", escritor detenido con lost=0, "
               "código de salida 0" );
    }

    watchdog.disarm();
    // Minimums: created D, A, K, Q, P, A-after-death; loaded A (8, 12 x2,
    // 12b, 12c, 16, Q readmission) and D (7b, 12c, 16); 7 fixtures + the Q
    // writer_busy denial; conflicts K and Q; P save_failed.
    ps_line( "AUDIT-EXPECT-MIN character_created=6 character_loaded=9 character_disconnect=3 "
             "character_replaced=1 character_load_denied=8 character_conflict=2 character_death=1 "
             "character_save_failed=1 character_shutdown_save=1" );
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace server_persistence
