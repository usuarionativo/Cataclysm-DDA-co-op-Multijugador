#include "server_db.h"
#include "server_headless.h"

#include "server_characters.h"
#include "server_db_writer.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <libpq-fe.h>

// ---------------------------------------------------------------------------
// Socket portability shim (server_db's deadlines and the selftests' toy
// servers): Winsock select() on Windows (WSAPoll does not report a failed
// non-blocking connect), poll() elsewhere.
// ---------------------------------------------------------------------------

namespace
{

using steady_clock = std::chrono::steady_clock;

#if defined(_WIN32)
using sock_t = SOCKET;
const sock_t bad_sock = INVALID_SOCKET;
#else
using sock_t = int;
const sock_t bad_sock = -1;
#endif

void sock_close( sock_t s )
{
    if( s != bad_sock ) {
#if defined(_WIN32)
        closesocket( s );
#else
        ::close( s );
#endif
    }
}

// libpq's PQsocket() value as a socket (-1 = none).
sock_t pq_sock( int raw )
{
    return raw < 0 ? bad_sock : static_cast<sock_t>( raw );
}

// Waits until `s` is readable (`rd`) and/or writable (`wr`) or has an error
// or hang-up condition (reported as ready: the caller's next libpq call sees
// it), until `deadline`. 1 = ready, 0 = the deadline passed, -1 = no socket
// or the wait itself failed.
int wait_socket( sock_t s, bool rd, bool wr, steady_clock::time_point deadline )
{
    if( s == bad_sock ) {
        return -1;
    }
    for( ;; ) {
        const steady_clock::time_point now = steady_clock::now();
        if( now >= deadline ) {
            return 0;
        }
        // Rounded up (never a busy loop of 0 ms waits), at most 1 s per
        // wait (a signal or a clock step only costs one more round).
        long long ms = std::chrono::ceil<std::chrono::milliseconds>( deadline - now ).count();
        ms = std::max( 1LL, std::min( ms, 1000LL ) );
#if defined(_WIN32)
        // One socket per set, filled by hand (Winsock's FD_SET macro uses
        // C-style casts). A failed non-blocking connect is reported in the
        // exception set.
        fd_set rset;
        fd_set wset;
        fd_set eset;
        rset.fd_count = 1;
        rset.fd_array[0] = s;
        wset.fd_count = 1;
        wset.fd_array[0] = s;
        eset.fd_count = 1;
        eset.fd_array[0] = s;
        timeval tv;
        tv.tv_sec = static_cast<long>( ms / 1000 );
        tv.tv_usec = static_cast<long>( ( ms % 1000 ) * 1000 );
        const int n = select( 0, rd ? &rset : nullptr, wr ? &wset : nullptr, &eset, &tv );
        if( n == SOCKET_ERROR ) {
            return -1;
        }
#else
        pollfd p{};
        p.fd = s;
        p.events = static_cast<short>( ( rd ? POLLIN : 0 ) | ( wr ? POLLOUT : 0 ) );
        const int n = poll( &p, 1, static_cast<int>( ms ) );
        if( n < 0 ) {
            if( errno == EINTR ) {
                continue;
            }
            return -1;
        }
        if( n > 0 && ( p.revents & POLLNVAL ) != 0 ) {
            return -1;
        }
#endif
        if( n > 0 ) {
            return 1;
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// --db-selftest
// ---------------------------------------------------------------------------

namespace
{

const char *const db_tag = "[db-selftest]";
constexpr int db_steps = 10;

// A TCP listener on 127.0.0.1 (ephemeral port) that never accepts nor
// answers: the kernel completes the TCP handshake for connections waiting in
// the backlog, so a client gets a connected socket and then silence, like a
// paused or hung server. No PostgreSQL involved.
class silent_listener
{
    public:
        silent_listener() {
#if defined(_WIN32)
            WSADATA wsa;
            wsa_ok_ = WSAStartup( MAKEWORD( 2, 2 ), &wsa ) == 0;
            if( !wsa_ok_ ) {
                return;
            }
#endif
            fd_ = socket( AF_INET, SOCK_STREAM, 0 );
            if( !valid() ) {
                return;
            }
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl( 0x7f000001u );
            addr.sin_port = 0;
            sockaddr_in bound{};
#if defined(_WIN32)
            int len = sizeof( bound );
#else
            socklen_t len = sizeof( bound );
#endif
            if( bind( fd_, reinterpret_cast<sockaddr *>( &addr ), sizeof( addr ) ) != 0 ||
                listen( fd_, 4 ) != 0 ||
                getsockname( fd_, reinterpret_cast<sockaddr *>( &bound ), &len ) != 0 ) {
                close_fd();
                return;
            }
            port_ = ntohs( bound.sin_port );
        }
        ~silent_listener() {
            close_fd();
#if defined(_WIN32)
            if( wsa_ok_ ) {
                WSACleanup();
            }
#endif
        }
        silent_listener( const silent_listener & ) = delete;
        silent_listener &operator=( const silent_listener & ) = delete;

        // 0 if the listener could not be set up.
        int port() const {
            return port_;
        }

    private:
#if defined(_WIN32)
        using fd_type = SOCKET;
        static constexpr fd_type no_fd = ~static_cast<SOCKET>( 0 );
        bool wsa_ok_ = false;
#else
        using fd_type = int;
        static constexpr fd_type no_fd = -1;
#endif
        bool valid() const {
            return fd_ != no_fd;
        }
        void close_fd() {
            if( valid() ) {
#if defined(_WIN32)
                closesocket( fd_ );
#else
                ::close( fd_ );
#endif
                fd_ = no_fd;
            }
        }

        fd_type fd_ = no_fd;
        int port_ = 0;
};

void db_line( const std::string &line )
{
    std::printf( "%s %s\n", db_tag, line.c_str() );
    std::fflush( stdout );
}

long long db_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

// Same pattern as the other selftests' watchdog: a step that hangs (a server
// that accepts the TCP connection and never answers) ends the process.
class db_watchdog
{
    public:
        explicit db_watchdog( const char *tag = db_tag ) : tag_( tag ) {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~db_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        db_watchdog( const db_watchdog & ) = delete;
        db_watchdog &operator=( const db_watchdog & ) = delete;

        void arm( int step, int seconds ) {
            step_.store( step );
            budget_s_.store( seconds );
            deadline_ms_.store( db_now_ms() + seconds * 1000LL );
        }
        void disarm() {
            deadline_ms_.store( 0 );
        }

    private:
        void run() {
            while( !stop_.load() ) {
                const long long deadline = deadline_ms_.load();
                if( deadline != 0 && db_now_ms() > deadline ) {
                    std::printf( "%s FAIL step %d: WATCHDOG: el paso no terminó en %d s (colgado); "
                                 "se aborta el proceso\nRESULT: FAIL\n", tag_, step_.load(),
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
            }
        }

        const char *tag_;
        std::atomic<bool> stop_{ false };
        std::atomic<int> step_{ 0 };
        std::atomic<int> budget_s_{ 0 };
        std::atomic<long long> deadline_ms_{ 0 };
        std::thread thread_;
};

int db_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\n", db_tag, step, reason.c_str() );
    std::printf( "RESULT: FAIL\n" );
    std::fflush( stdout );
    return 1;
}

void db_ok( int step, const std::string &what )
{
    db_line( "step " + std::to_string( step ) + "/" + std::to_string( db_steps ) + " OK " + what );
}

// Summary of a failed query for a FAIL line (SQLSTATE + message; no DSN).
std::string describe( const db_result &r )
{
    return "sqlstate=" + ( r.sqlstate.empty() ? std::string( "-" ) : r.sqlstate ) + " error=" +
           r.error;
}

// The password of a connection string (PQconninfoParse), empty if none or if
// the string does not parse. Only used to prove it never leaks.
std::string conninfo_password( const std::string &conninfo )
{
    std::string pw;
    char *errmsg = nullptr;
    PQconninfoOption *opts = PQconninfoParse( conninfo.c_str(), &errmsg );
    if( errmsg != nullptr ) {
        PQfreemem( errmsg );
    }
    if( opts == nullptr ) {
        return pw;
    }
    for( PQconninfoOption *o = opts; o->keyword != nullptr; ++o ) {
        if( std::string( o->keyword ) == "password" && o->val != nullptr ) {
            pw = o->val;
        }
    }
    PQconninfoFree( opts );
    return pw;
}

// The same connection string as "key='value'" pairs, with host and port
// replaced (the credentials and database are kept). Empty if it does not
// parse.
std::string conninfo_with_host_port( const std::string &conninfo, const std::string &host,
                                     const std::string &port )
{
    char *errmsg = nullptr;
    PQconninfoOption *opts = PQconninfoParse( conninfo.c_str(), &errmsg );
    if( errmsg != nullptr ) {
        PQfreemem( errmsg );
    }
    if( opts == nullptr ) {
        return std::string();
    }
    const auto quote = []( const std::string & v ) {
        std::string q = "'";
        for( const char ch : v ) {
            if( ch == '\\' || ch == '\'' ) {
                q += '\\';
            }
            q += ch;
        }
        return q + "'";
    };
    std::string out;
    for( PQconninfoOption *o = opts; o->keyword != nullptr; ++o ) {
        const std::string key = o->keyword;
        if( o->val == nullptr || key == "host" || key == "hostaddr" || key == "port" ) {
            continue;
        }
        out += key + "=" + quote( o->val ) + " ";
    }
    PQconninfoFree( opts );
    return out + "host=" + quote( host ) + " port=" + quote( port );
}

bool contains( const std::string &haystack, const std::string &needle )
{
    return !needle.empty() && haystack.find( needle ) != std::string::npos;
}

int run_db_selftest_impl( int &step )
{
    db_watchdog watchdog;
    const char *env = std::getenv( "DATABASE_URL" );
    if( env == nullptr || *env == '\0' ) {
        return db_fail( 0, "falta la variable de entorno DATABASE_URL (la cadena de conexión del rol "
                        "del motor; ver docs/infra.md: infra/engine-env.sh la exporta sin mostrarla)" );
    }
    const std::string url = env;
    const std::string password = conninfo_password( url );
    db_line( "libpq " + server_db::libpq_version() + "; DATABASE_URL presente (no se muestra)" );

    // 1. Connect and run a query.
    step = 1;
    watchdog.arm( step, 20 );
    std::string err;
    long long t0 = db_now_ms();
    std::unique_ptr<server_db> db = server_db::connect( url, err );
    if( !db ) {
        return db_fail( step, "no conecta: " + err );
    }
    if( contains( err, password ) ) {
        return db_fail( step, "el mensaje de conexión contiene la contraseña" );
    }
    if( !db->ping( err ) ) {
        return db_fail( step, "select 1 falló: " + err );
    }
    db_ok( step, "conectado y select 1 = 1 (" + std::to_string( db_now_ms() - t0 ) + " ms)" );

    // 2. The engine role, with the session settings server_db applies.
    step = 2;
    watchdog.arm( step, 20 );
    db_result r = db->query( "select current_user::text, current_database()::text, "
                             "current_setting('application_name'), "
                             "current_setting('statement_timeout')" );
    if( !r.ok || r.rows.size() != 1 ) {
        return db_fail( step, "consulta de sesión: " + describe( r ) );
    }
    if( r.value( 0, 0 ) != "cdda_engine" ) {
        return db_fail( step, "current_user es '" + r.value( 0, 0 ) +
                        "', se esperaba 'cdda_engine' (DATABASE_URL debe usar el rol del motor)" );
    }
    if( r.value( 0, 2 ) != server_db::application_name ) {
        return db_fail( step, "application_name es '" + r.value( 0, 2 ) + "'" );
    }
    if( r.value( 0, 3 ) != "5s" ) {
        return db_fail( step, "statement_timeout es '" + r.value( 0, 3 ) + "', se esperaba '5s'" );
    }
    db_ok( step, "current_user=" + r.value( 0, 0 ) + " base=" + r.value( 0, 1 ) +
           " application_name=" + r.value( 0, 2 ) + " statement_timeout=" + r.value( 0, 3 ) );

    // 3. Not a superuser (nor able to create roles/databases or bypass RLS).
    step = 3;
    watchdog.arm( step, 20 );
    r = db->query( "select rolsuper::text, rolcreaterole::text, rolcreatedb::text, "
                   "rolbypassrls::text from pg_roles where rolname = current_user" );
    if( !r.ok || r.rows.size() != 1 ) {
        return db_fail( step, "consulta de pg_roles: " + describe( r ) );
    }
    if( r.value( 0, 0 ) != "false" || r.value( 0, 1 ) != "false" || r.value( 0, 2 ) != "false" ||
        r.value( 0, 3 ) != "false" ) {
        return db_fail( step, "el rol tiene privilegios de administración: rolsuper=" +
                        r.value( 0, 0 ) + " rolcreaterole=" + r.value( 0, 1 ) + " rolcreatedb=" +
                        r.value( 0, 2 ) + " rolbypassrls=" + r.value( 0, 3 ) );
    }
    db_ok( step, "rolsuper=false rolcreaterole=false rolcreatedb=false rolbypassrls=false" );

    // 4. `sessions` is denied (refresh tokens are the gateway's business).
    step = 4;
    watchdog.arm( step, 20 );
    r = db->query( "select count(*) from sessions" );
    if( r.ok || r.sqlstate != "42501" ) {
        return db_fail( step, "leer sessions debía fallar con 42501: ok=" +
                        std::string( r.ok ? "true" : "false" ) + " " + describe( r ) );
    }
    if( !db->ping( err ) ) {
        return db_fail( step, "la conexión no sobrevivió al error de permisos: " + err );
    }
    db_ok( step, "select from sessions -> 42501 (" + r.error + "); la conexión sigue viva" );

    // 5. accounts: (id, banned) readable, password_hash denied.
    step = 5;
    watchdog.arm( step, 20 );
    r = db->query( "select id::text, banned::text from accounts limit 1" );
    if( !r.ok ) {
        return db_fail( step, "select id, banned from accounts debía funcionar: " + describe( r ) );
    }
    const size_t account_rows = r.rows.size();
    r = db->query( "select password_hash from accounts limit 1" );
    if( r.ok || r.sqlstate != "42501" ) {
        return db_fail( step, "select password_hash debía fallar con 42501: ok=" +
                        std::string( r.ok ? "true" : "false" ) + " " + describe( r ) );
    }
    db_ok( step, "accounts(id, banned) legible (" + std::to_string( account_rows ) +
           " filas, limit 1); password_hash -> 42501" );

    // 6. A value with an apostrophe goes as a PARAMETER: returned verbatim,
    //    nothing executed, accounts still there.
    step = 6;
    watchdog.arm( step, 20 );
    const std::string evil = "x'; drop table accounts; --";
    r = db->query( "select $1::text, length($1::text)", { evil } );
    if( !r.ok || r.rows.size() != 1 || r.value( 0, 0 ) != evil ||
        r.value( 0, 1 ) != std::to_string( evil.size() ) ) {
        return db_fail( step, "el parámetro con apóstrofo no volvió igual: " + describe( r ) +
                        " valor='" + r.value( 0, 0 ) + "'" );
    }
    r = db->query( "select $1::text is null", { std::nullopt } );
    if( !r.ok || r.value( 0, 0 ) != "t" ) {
        return db_fail( step, "un parámetro nullopt debía llegar como NULL: " + describe( r ) +
                        " valor='" + r.value( 0, 0 ) + "'" );
    }
    r = db->query( "select count(id) from accounts" );
    if( !r.ok ) {
        return db_fail( step, "accounts ya no se puede leer tras la prueba: " + describe( r ) );
    }
    db_ok( step, "select $1::text devolvió el texto con apóstrofo intacto; NULL como parámetro; "
           "accounts intacta" );

    // 7. The statement timeout cancels a long query (57014) and the
    //    connection stays usable.
    step = 7;
    watchdog.arm( step, 30 );
    t0 = db_now_ms();
    r = db->query( "select pg_sleep($1::double precision)", { std::string( "8" ) } );
    const long long slept_ms = db_now_ms() - t0;
    if( r.ok || r.sqlstate != "57014" ) {
        return db_fail( step, "pg_sleep(8) debía cancelarse con 57014: ok=" +
                        std::string( r.ok ? "true" : "false" ) + " " + describe( r ) );
    }
    if( slept_ms < server_db::statement_timeout_ms - 500 || slept_ms > 7500 ) {
        return db_fail( step, "la cancelación tardó " + std::to_string( slept_ms ) +
                        " ms (esperado ~" + std::to_string( server_db::statement_timeout_ms ) + ")" );
    }
    if( !db->ping( err ) ) {
        return db_fail( step, "la conexión no sobrevivió a la cancelación: " + err );
    }
    db_ok( step, "pg_sleep(8) cancelado con 57014 a los " + std::to_string( slept_ms ) +
           " ms; la conexión sigue viva" );

    // 8. Failure path: a closed port fails fast, without the DSN or the
    //    password in the message; an unparsable string carrying the password
    //    does not echo it either.
    step = 8;
    watchdog.arm( step, 30 );
    const std::string closed = conninfo_with_host_port( url, "127.0.0.1", "1" );
    if( closed.empty() ) {
        return db_fail( step, "no se pudo derivar la cadena de prueba del puerto cerrado" );
    }
    err.clear();
    t0 = db_now_ms();
    std::unique_ptr<server_db> dead = server_db::connect( closed, err );
    const long long dead_ms = db_now_ms() - t0;
    if( dead ) {
        return db_fail( step, "conectar a 127.0.0.1:1 debía fallar" );
    }
    if( err.empty() ) {
        return db_fail( step, "el fallo de conexión no trae mensaje" );
    }
    if( dead_ms >= 10000 ) {
        return db_fail( step, "el fallo tardó " + std::to_string( dead_ms ) + " ms (>= 10 s)" );
    }
    if( contains( err, password ) || contains( err, url ) || contains( err, closed ) ) {
        return db_fail( step, "el mensaje de error contiene la cadena de conexión o la contraseña" );
    }
    const std::string closed_err = err;
    // libpq's own message for a bad %-escape quotes the whole token, here
    // the password: server_db must not pass it through.
    const std::string bad_secret = ( password.empty() ? std::string( "pw" ) : password ) + "%zz";
    const std::string bad = "postgresql://cdda_engine:" + bad_secret + "@127.0.0.1/x";
    err.clear();
    std::unique_ptr<server_db> bad_db = server_db::connect( bad, err );
    if( bad_db || err.empty() ) {
        return db_fail( step, "una cadena con un escape % inválido debía fallar con mensaje" );
    }
    if( contains( err, bad_secret ) || contains( err, password ) || contains( err, bad ) ) {
        return db_fail( step, "el error de una cadena inválida repite la contraseña o la cadena" );
    }
    db_ok( step, "puerto cerrado -> error en " + std::to_string( dead_ms ) + " ms sin DSN ni "
           "contraseña (\"" + closed_err + "\"); cadena inválida -> \"" + err + "\"" );

    // 9. Client-side bounds. (a) The keepalive / timeout / encoding keys are
    //    in the list connect() passes to libpq AND libpq really uses them on
    //    the live connection; the server sees client_encoding UTF8. (b) A
    //    server that accepts TCP and never answers: connect() gives up after
    //    connect_timeout_s instead of hanging.
    step = 9;
    watchdog.arm( step, 20 );
    {
        std::vector<std::pair<std::string, std::string>> want = {
            { "connect_timeout", std::to_string( server_db::connect_timeout_s ) },
            { "client_encoding", "UTF8" },
            { "keepalives", "1" },
            { "keepalives_idle", "5" },
            { "keepalives_interval", "2" },
            { "keepalives_count", "3" },
        };
#if defined(__linux__)
        want.emplace_back( "tcp_user_timeout", "10000" );
#endif
        const std::vector<std::pair<std::string, std::string>> fixed =
            server_db::fixed_connection_options();
        std::string seen;
        for( const std::pair<std::string, std::string> &w : want ) {
            bool listed = false;
            for( const std::pair<std::string, std::string> &f : fixed ) {
                listed = listed || ( f.first == w.first && f.second == w.second );
            }
            const std::string effective = db->effective_option( w.first );
            if( !listed || effective != w.second ) {
                return db_fail( step, "la clave " + w.first + "=" + w.second +
                                " no llega a libpq (en la lista: " + ( listed ? "sí" : "no" ) +
                                ", efectiva: '" + effective + "')" );
            }
            seen += " " + w.first + "=" + effective;
        }
        r = db->query( "select current_setting('client_encoding')" );
        if( !r.ok || r.value( 0, 0 ) != "UTF8" ) {
            return db_fail( step, "client_encoding del servidor: " + describe( r ) + " valor='" +
                            r.value( 0, 0 ) + "'" );
        }
        silent_listener silent;
        if( silent.port() == 0 ) {
            return db_fail( step, "no se pudo abrir el servidor TCP mudo en 127.0.0.1" );
        }
        const std::string mute = "host=127.0.0.1 port=" + std::to_string( silent.port() ) +
                                 " dbname=x user=cdda_engine sslmode=disable gssencmode=disable";
        err.clear();
        t0 = db_now_ms();
        std::unique_ptr<server_db> hung = server_db::connect( mute, err );
        const long long hung_ms = db_now_ms() - t0;
        if( hung ) {
            return db_fail( step, "conectar a un servidor mudo debía fallar" );
        }
        if( err.empty() || hung_ms >= 7000 ||
            hung_ms < ( server_db::connect_timeout_s - 1 ) * 1000LL ) {
            return db_fail( step, "servidor mudo: connect volvió en " + std::to_string( hung_ms ) +
                            " ms (esperado ~" + std::to_string( server_db::connect_timeout_s ) +
                            " s, < 7 s) con \"" + err + "\"" );
        }
        db_ok( step, "claves efectivas en libpq:" + seen + "; servidor client_encoding=UTF8; "
               "servidor TCP mudo (puerto " + std::to_string( silent.port() ) + ") -> connect "
               "abandona en " + std::to_string( hung_ms ) + " ms (\"" + err + "\")" );
    }

    // 10. ensure_connected(): the backend is terminated from a SECOND
    //    connection of the same role (allowed for one's own role); ping then
    //    fails, ensure_connected() reconnects (new backend), and a second
    //    break right away is throttled until the interval allows a retry.
    step = 10;
    watchdog.arm( step, 40 );
    std::unique_ptr<server_db> killer = server_db::connect( url, err );
    if( !killer ) {
        return db_fail( step, "segunda conexión: " + err );
    }
    const int pid1 = db->backend_pid();
    r = killer->query( "select pg_terminate_backend($1::int)", { std::to_string( pid1 ) } );
    if( !r.ok || r.value( 0, 0 ) != "t" ) {
        return db_fail( step, "pg_terminate_backend del primer backend: " + describe( r ) );
    }
    // The server closes the session asynchronously: ping until it fails.
    bool broke = false;
    for( int i = 0; i < 50 && !broke; ++i ) {
        broke = !db->ping( err );
        if( !broke ) {
            std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        }
    }
    if( !broke || db->connected() ) {
        return db_fail( step, "ping debía fallar tras terminar el backend (broke=" +
                        std::string( broke ? "true" : "false" ) + ")" );
    }
    if( !db->ensure_connected( err ) ) {
        return db_fail( step, "ensure_connected no reconectó: " + err );
    }
    const int pid2 = db->backend_pid();
    if( !db->ping( err ) || pid2 == 0 || pid2 == pid1 || db->reconnect_count() != 1 ) {
        return db_fail( step, "tras reconectar: ping=" + err + " pid1=" + std::to_string( pid1 ) +
                        " pid2=" + std::to_string( pid2 ) + " reconexiones=" +
                        std::to_string( db->reconnect_count() ) );
    }
    r = db->query( "select current_setting('statement_timeout')" );
    if( !r.ok || r.value( 0, 0 ) != "5s" ) {
        return db_fail( step, "la sesión reconectada perdió statement_timeout: " + describe( r ) );
    }
    // Second break within the interval: throttled, no attempt.
    r = killer->query( "select pg_terminate_backend($1::int)", { std::to_string( pid2 ) } );
    if( !r.ok || r.value( 0, 0 ) != "t" ) {
        return db_fail( step, "pg_terminate_backend del segundo backend: " + describe( r ) );
    }
    broke = false;
    for( int i = 0; i < 50 && !broke; ++i ) {
        broke = !db->ping( err );
        if( !broke ) {
            std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
        }
    }
    if( !broke ) {
        return db_fail( step, "ping debía fallar tras terminar el segundo backend" );
    }
    db->set_reconnect_interval( std::chrono::milliseconds( 60000 ) );
    const long long th0 = db_now_ms();
    if( db->ensure_connected( err ) ) {
        return db_fail( step, "ensure_connected debía negarse (intervalo mínimo) y reconectó" );
    }
    const long long throttled_ms = db_now_ms() - th0;
    if( throttled_ms > 200 || db->reconnect_count() != 1 ) {
        return db_fail( step, "la negación por intervalo tardó " + std::to_string( throttled_ms ) +
                        " ms o intentó reconectar (reconexiones=" +
                        std::to_string( db->reconnect_count() ) + ")" );
    }
    const std::string throttle_err = err;
    db->set_reconnect_interval( std::chrono::milliseconds( 0 ) );
    if( !db->ensure_connected( err ) || !db->ping( err ) || db->reconnect_count() != 2 ) {
        return db_fail( step, "tras el intervalo debía reconectar: " + err );
    }
    db_ok( step, "backend " + std::to_string( pid1 ) + " terminado -> ping falla -> "
           "ensure_connected reconecta (backend " + std::to_string( pid2 ) +
           ", statement_timeout conservado); segunda caída dentro del intervalo -> \"" +
           throttle_err + "\" en " + std::to_string( throttled_ms ) + " ms; luego reconecta" );

    watchdog.disarm();
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace

namespace server_headless
{

int run_db_selftest( const std::string &/*user_dir*/ )
{
    int step = 0;
    try {
        return run_db_selftest_impl( step );
    } catch( const std::exception &e ) {
        return db_fail( step, std::string( "excepción: " ) + e.what() );
    } catch( ... ) {
        return db_fail( step, "excepción desconocida" );
    }
}

} // namespace server_headless

// ---------------------------------------------------------------------------
// --db-deadline-selftest
// ---------------------------------------------------------------------------

namespace
{

const char *const dl_tag = "[db-deadline-selftest]";
constexpr int dl_steps = 10;

void dl_line( const std::string &line )
{
    std::printf( "%s %s\n", dl_tag, line.c_str() );
    std::fflush( stdout );
}

int dl_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\n", dl_tag, step, reason.c_str() );
    std::printf( "RESULT: FAIL\n" );
    std::fflush( stdout );
    return 1;
}

void dl_ok( int step, const std::string &what )
{
    dl_line( "step " + std::to_string( step ) + "/" + std::to_string( dl_steps ) + " OK " + what );
}

// Open descriptors (Linux: /proc/self/fd) or handles (Windows) of this
// process; -1 if unknown.
int open_handle_count()
{
#if defined(_WIN32)
    DWORD n = 0;
    return GetProcessHandleCount( GetCurrentProcess(), &n ) ? static_cast<int>( n ) : -1;
#elif defined(__linux__)
    DIR *d = opendir( "/proc/self/fd" );
    if( d == nullptr ) {
        return -1;
    }
    int n = 0;
    while( readdir( d ) != nullptr ) {
        ++n;
    }
    closedir( d );
    return n - 3;   // ".", ".." and the directory's own descriptor
#else
    return -1;
#endif
}

// Threads of this process (Linux: /proc/self/task); -1 if unknown.
int thread_count()
{
#if defined(__linux__)
    DIR *d = opendir( "/proc/self/task" );
    if( d == nullptr ) {
        return -1;
    }
    int n = 0;
    while( readdir( d ) != nullptr ) {
        ++n;
    }
    closedir( d );
    return n - 2;
#else
    return -1;
#endif
}

void put_be32( std::string &out, uint32_t v )
{
    out += static_cast<char>( ( v >> 24 ) & 0xff );
    out += static_cast<char>( ( v >> 16 ) & 0xff );
    out += static_cast<char>( ( v >> 8 ) & 0xff );
    out += static_cast<char>( v & 0xff );
}

void put_be16( std::string &out, uint16_t v )
{
    out += static_cast<char>( ( v >> 8 ) & 0xff );
    out += static_cast<char>( v & 0xff );
}

uint32_t get_be32( const char *p )
{
    const unsigned char *u = reinterpret_cast<const unsigned char *>( p );
    return ( static_cast<uint32_t>( u[0] ) << 24 ) | ( static_cast<uint32_t>( u[1] ) << 16 ) |
           ( static_cast<uint32_t>( u[2] ) << 8 ) | static_cast<uint32_t>( u[3] );
}

// One backend message: type + length (itself included) + body.
std::string pg_msg( char type, const std::string &body )
{
    std::string m( 1, type );
    put_be32( m, static_cast<uint32_t>( body.size() + 4 ) );
    return m + body;
}

std::string cstr( const char *s )
{
    return std::string( s ) + '\0';
}

// AuthenticationOk, a few ParameterStatus, BackendKeyData, ReadyForQuery.
std::string toy_startup_reply()
{
    std::string auth;
    put_be32( auth, 0 );
    std::string key;
    put_be32( key, 4242 );
    put_be32( key, 77 );
    return pg_msg( 'R', auth ) +
           pg_msg( 'S', cstr( "server_version" ) + cstr( "16.0" ) ) +
           pg_msg( 'S', cstr( "client_encoding" ) + cstr( "UTF8" ) ) +
           pg_msg( 'S', cstr( "standard_conforming_strings" ) + cstr( "on" ) ) +
           pg_msg( 'S', cstr( "integer_datetimes" ) + cstr( "on" ) ) +
           pg_msg( 'S', cstr( "DateStyle" ) + cstr( "ISO, MDY" ) ) +
           pg_msg( 'K', key ) + pg_msg( 'Z', "I" );
}

// Answer to Parse/Bind/Describe(portal)/Execute/Sync: one text column "x"
// with one row "1".
std::string toy_query_reply()
{
    std::string desc;
    put_be16( desc, 1 );
    desc += cstr( "x" );
    put_be32( desc, 0 );                      // table oid
    put_be16( desc, 0 );                      // column number
    put_be32( desc, 25 );                     // text
    put_be16( desc, static_cast<uint16_t>( -1 ) );
    put_be32( desc, static_cast<uint32_t>( -1 ) );
    put_be16( desc, 0 );                      // text format
    std::string row;
    put_be16( row, 1 );
    put_be32( row, 1 );
    row += "1";
    return pg_msg( '1', "" ) + pg_msg( '2', "" ) + pg_msg( 'T', desc ) + pg_msg( 'D', row ) +
           pg_msg( 'C', cstr( "SELECT 1" ) ) + pg_msg( 'Z', "I" );
}

// A toy PostgreSQL server on 127.0.0.1 (ephemeral port): enough of protocol
// 3.0 for libpq to connect (trust authentication) and run a query, with
// modes that freeze it at chosen points. One thread per connection; the
// destructor closes everything and joins every thread.
class toy_pg_server
{
    public:
        enum class startup_mode { normal, silent, partial };
        enum class reply_mode { ok, silent, partial, silent_noread };

        toy_pg_server() {
#if defined(_WIN32)
            WSADATA wsa;
            wsa_ok_ = WSAStartup( MAKEWORD( 2, 2 ), &wsa ) == 0;
            if( !wsa_ok_ ) {
                return;
            }
#endif
            listen_ = socket( AF_INET, SOCK_STREAM, 0 );
            if( listen_ == bad_sock ) {
                return;
            }
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl( 0x7f000001u );
            addr.sin_port = 0;
            sockaddr_in bound{};
#if defined(_WIN32)
            int len = sizeof( bound );
#else
            socklen_t len = sizeof( bound );
#endif
            if( bind( listen_, reinterpret_cast<sockaddr *>( &addr ), sizeof( addr ) ) != 0 ||
                listen( listen_, 16 ) != 0 ||
                getsockname( listen_, reinterpret_cast<sockaddr *>( &bound ), &len ) != 0 ) {
                sock_close( listen_ );
                listen_ = bad_sock;
                return;
            }
            port_ = ntohs( bound.sin_port );
            acceptor_ = std::thread( [this]() {
                accept_loop();
            } );
        }
        ~toy_pg_server() {
            stop_.store( true );
            if( acceptor_.joinable() ) {
                acceptor_.join();
            }
            std::vector<std::thread> conns;
            {
                std::lock_guard<std::mutex> lk( m_ );
                conns.swap( conns_ );
            }
            for( std::thread &t : conns ) {
                if( t.joinable() ) {
                    t.join();
                }
            }
            sock_close( listen_ );
#if defined(_WIN32)
            if( wsa_ok_ ) {
                WSACleanup();
            }
#endif
        }
        toy_pg_server( const toy_pg_server & ) = delete;
        toy_pg_server &operator=( const toy_pg_server & ) = delete;

        // 0 if the server could not be set up.
        int port() const {
            return port_;
        }
        std::string conninfo() const {
            return "host=127.0.0.1 port=" + std::to_string( port_ ) +
                   " dbname=toy user=toy sslmode=disable gssencmode=disable";
        }
        void set_startup( startup_mode m ) {
            startup_.store( static_cast<int>( m ) );
        }
        void set_reply( reply_mode m, int delay_ms = 0 ) {
            delay_ms_.store( delay_ms );
            reply_.store( static_cast<int>( m ) );
        }
        int accepted() const {
            return accepted_.load();
        }
        int syncs() const {
            return syncs_.load();
        }
        int eofs() const {
            return eofs_.load();
        }
        int open_connections() const {
            return open_.load();
        }
        // True once at least `n` connections were closed by the client.
        bool wait_eofs( int n, int timeout_ms ) const {
            const steady_clock::time_point until = steady_clock::now() +
                                                   std::chrono::milliseconds( timeout_ms );
            while( eofs_.load() < n && steady_clock::now() < until ) {
                std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
            }
            return eofs_.load() >= n;
        }

    private:
        void accept_loop() {
            while( !stop_.load() ) {
                if( wait_socket( listen_, true, false, steady_clock::now() +
                                 std::chrono::milliseconds( 100 ) ) != 1 ) {
                    continue;
                }
                const sock_t c = accept( listen_, nullptr, nullptr );
                if( c == bad_sock ) {
                    continue;
                }
                accepted_.fetch_add( 1 );
                std::lock_guard<std::mutex> lk( m_ );
                conns_.emplace_back( [this, c]() {
                    serve( c );
                } );
            }
        }

        // Reads exactly `n` bytes; false on EOF (sets `eof`), error or stop.
        bool read_exact( sock_t s, char *buf, size_t n, bool &eof ) {
            size_t got = 0;
            while( got < n ) {
                if( stop_.load() ) {
                    return false;
                }
                const int w = wait_socket( s, true, false, steady_clock::now() +
                                           std::chrono::milliseconds( 100 ) );
                if( w < 0 ) {
                    return false;
                }
                if( w == 0 ) {
                    continue;
                }
                const size_t want = std::min<size_t>( n - got, 65536 );
                const int r = recv( s, buf + got, static_cast<int>( want ), 0 );
                if( r == 0 ) {
                    eof = true;
                    return false;
                }
                if( r < 0 ) {
                    return false;
                }
                got += static_cast<size_t>( r );
            }
            return true;
        }
        void send_all( sock_t s, const std::string &bytes ) {
            size_t sent = 0;
            while( sent < bytes.size() && !stop_.load() ) {
                const int r = send( s, bytes.data() + sent, static_cast<int>( bytes.size() - sent ), 0 );
                if( r <= 0 ) {
                    return;
                }
                sent += static_cast<size_t>( r );
            }
        }
        // Reads and discards until the client closes (or stop).
        void drain_until_eof( sock_t s, bool &eof ) {
            char buf[4096];
            while( !stop_.load() ) {
                const int w = wait_socket( s, true, false, steady_clock::now() +
                                           std::chrono::milliseconds( 100 ) );
                if( w < 0 ) {
                    return;
                }
                if( w == 0 ) {
                    continue;
                }
                const int r = recv( s, buf, sizeof( buf ), 0 );
                if( r == 0 ) {
                    eof = true;
                    return;
                }
                if( r < 0 ) {
                    return;
                }
            }
        }
        void serve( sock_t c ) {
            open_.fetch_add( 1 );
            bool eof = false;
            serve_inner( c, eof );
            if( eof ) {
                eofs_.fetch_add( 1 );
            }
            sock_close( c );
            open_.fetch_sub( 1 );
        }
        void serve_inner( sock_t c, bool &eof ) {
            const startup_mode sm = static_cast<startup_mode>( startup_.load() );
            if( sm == startup_mode::silent ) {
                drain_until_eof( c, eof );
                return;
            }
            char hdr[5];
            if( !read_exact( c, hdr, 4, eof ) ) {
                return;
            }
            const uint32_t slen = get_be32( hdr );
            if( slen < 8 || slen > 10000 ) {
                return;
            }
            std::string startup( slen - 4, '\0' );
            if( !read_exact( c, &startup[0], startup.size(), eof ) ) {
                return;
            }
            if( sm == startup_mode::partial ) {
                // The first 3 bytes of AuthenticationOk, then silence.
                send_all( c, toy_startup_reply().substr( 0, 3 ) );
                drain_until_eof( c, eof );
                return;
            }
            send_all( c, toy_startup_reply() );
            for( ;; ) {
                if( static_cast<reply_mode>( reply_.load() ) == reply_mode::silent_noread ) {
                    // Never reads again: the client's send buffer fills up.
                    while( !stop_.load() ) {
                        std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
                    }
                    return;
                }
                if( !read_exact( c, hdr, 5, eof ) ) {
                    return;
                }
                const uint32_t len = get_be32( hdr + 1 );
                if( len < 4 || len > ( 64u << 20 ) ) {
                    return;
                }
                std::string body( len - 4, '\0' );
                if( len > 4 && !read_exact( c, &body[0], body.size(), eof ) ) {
                    return;
                }
                if( hdr[0] == 'X' ) {
                    drain_until_eof( c, eof );
                    return;
                }
                if( hdr[0] != 'S' ) {
                    continue;
                }
                syncs_.fetch_add( 1 );
                const reply_mode rm = static_cast<reply_mode>( reply_.load() );
                if( rm == reply_mode::ok ) {
                    const steady_clock::time_point until = steady_clock::now() +
                                                           std::chrono::milliseconds( delay_ms_.load() );
                    while( steady_clock::now() < until && !stop_.load() ) {
                        std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
                    }
                    send_all( c, toy_query_reply() );
                } else if( rm == reply_mode::partial ) {
                    // ParseComplete, BindComplete and 5 bytes of the
                    // RowDescription, then silence.
                    send_all( c, toy_query_reply().substr( 0, 15 ) );
                    drain_until_eof( c, eof );
                    return;
                }
                // silent: never answers, keeps reading.
            }
        }

#if defined(_WIN32)
        bool wsa_ok_ = false;
#endif
        sock_t listen_ = bad_sock;
        int port_ = 0;
        std::atomic<bool> stop_{ false };
        std::atomic<int> startup_{ static_cast<int>( startup_mode::normal ) };
        std::atomic<int> reply_{ static_cast<int>( reply_mode::ok ) };
        std::atomic<int> delay_ms_{ 0 };
        std::atomic<int> accepted_{ 0 };
        std::atomic<int> syncs_{ 0 };
        std::atomic<int> eofs_{ 0 };
        std::atomic<int> open_{ 0 };
        std::mutex m_;
        std::vector<std::thread> conns_;
        std::thread acceptor_;
};

using toy_startup = toy_pg_server::startup_mode;
using toy_reply = toy_pg_server::reply_mode;

std::string ms_text( long long ms )
{
    return std::to_string( ms ) + " ms";
}

// Checks a failure produced by an expired deadline: no SQLSTATE, transient,
// connection closed, elapsed within [lo, hi]. Empty string = fine.
std::string check_deadline_failure( const db_result &r, const server_db &db, long long elapsed,
                                    long long lo, long long hi )
{
    if( r.ok ) {
        return "la consulta debía fallar y devolvió ok";
    }
    if( !r.sqlstate.empty() ) {
        return "el fallo trae SQLSTATE " + r.sqlstate + " (debía venir vacío)";
    }
    if( server_characters::classify( r ) != server_characters::error_class::transient ) {
        return "classify no lo trata como transitorio";
    }
    if( db.connected() || db.backend_pid() != 0 ) {
        return "la conexión sigue abierta tras vencer el plazo";
    }
    if( elapsed < lo || elapsed > hi ) {
        return "volvió en " + ms_text( elapsed ) + " (esperado entre " + ms_text( lo ) + " y " +
               ms_text( hi ) + "): " + r.error;
    }
    return std::string();
}

int run_db_deadline_selftest_impl( int &step )
{
    db_watchdog watchdog( dl_tag );
    dl_line( "libpq " + server_db::libpq_version() + "; sin base de datos: servidores de juguete en "
             "127.0.0.1" );
    const long long slack = 2000;
    std::string err;

    // 1. Positive control: the toy server speaks enough protocol; a query
    //    answered after 1 s with a 1.5 s deadline still succeeds.
    step = 1;
    watchdog.arm( step, 30 );
    toy_pg_server toy;
    if( toy.port() == 0 ) {
        return dl_fail( step, "no se pudo abrir el servidor de juguete en 127.0.0.1" );
    }
    long long t0 = db_now_ms();
    std::unique_ptr<server_db> db = server_db::connect( toy.conninfo(), err );
    const long long conn_ms = db_now_ms() - t0;
    if( !db ) {
        return dl_fail( step, "no conecta con el servidor de juguete: " + err );
    }
    if( db->query_deadline() != std::chrono::milliseconds( server_db::default_query_deadline_ms ) ) {
        return dl_fail( step, "plazo por defecto " + std::to_string( db->query_deadline().count() ) +
                        " ms (esperado " + std::to_string( server_db::default_query_deadline_ms ) + ")" );
    }
    db_result r = db->query( "select 1" );
    if( !r.ok || r.value( 0, 0 ) != "1" ) {
        return dl_fail( step, "select 1 contra el juguete: " + describe( r ) );
    }
    db->set_query_deadline( std::chrono::milliseconds( 1500 ) );
    toy.set_reply( toy_reply::ok, 1000 );
    t0 = db_now_ms();
    r = db->query( "select $1::text", { std::string( "lento" ) } );
    const long long slow_ms = db_now_ms() - t0;
    if( !r.ok || r.value( 0, 0 ) != "1" || slow_ms < 900 || slow_ms > 1500 + slack ||
        !db->connected() || db->deadline_expirations() != 0 ) {
        return dl_fail( step, "respuesta lenta dentro del plazo debía funcionar: " + describe( r ) +
                        " en " + ms_text( slow_ms ) + " expiraciones=" +
                        std::to_string( db->deadline_expirations() ) );
    }
    dl_ok( step, "conexión al juguete en " + ms_text( conn_ms ) + "; select 1 = 1; plazo por defecto " +
           std::to_string( server_db::default_query_deadline_ms ) + " ms; respuesta a los " +
           ms_text( slow_ms ) + " con plazo 1500 ms -> ok, la conexión sigue" );

    // 2. A server that never answers, with the DEFAULT deadline: the query
    //    returns after ~8 s (not before), without SQLSTATE, transient, and
    //    the connection is closed and not reused.
    step = 2;
    watchdog.arm( step, 30 );
    toy.set_reply( toy_reply::ok );
    db = server_db::connect( toy.conninfo(), err );
    if( !db ) {
        return dl_fail( step, "no conecta: " + err );
    }
    const int eofs_before = toy.eofs();
    toy.set_reply( toy_reply::silent );
    const int syncs_before = toy.syncs();
    t0 = db_now_ms();
    r = db->query( "select $1::text", { std::string( "mudo" ) } );
    const long long silent_ms = db_now_ms() - t0;
    std::string why = check_deadline_failure( r, *db, silent_ms,
                      server_db::default_query_deadline_ms - 100,
                      server_db::default_query_deadline_ms + slack );
    if( !why.empty() ) {
        return dl_fail( step, "servidor mudo con el plazo por defecto: " + why );
    }
    if( db->deadline_expirations() != 1 || toy.syncs() != syncs_before + 1 ) {
        return dl_fail( step, "expiraciones=" + std::to_string( db->deadline_expirations() ) +
                        " syncs recibidos=" + std::to_string( toy.syncs() - syncs_before ) +
                        " (esperado 1 y 1: la consulta llegó entera)" );
    }
    if( !toy.wait_eofs( eofs_before + 1, 2000 ) ) {
        return dl_fail( step, "el servidor no vio el cierre de la conexión abandonada (socket abierto)" );
    }
    const std::string deadline_err = r.error;
    const int accepted_before = toy.accepted();
    t0 = db_now_ms();
    r = db->query( "select 1" );
    const long long reuse_ms = db_now_ms() - t0;
    if( r.ok || reuse_ms > 200 || toy.syncs() != syncs_before + 1 || toy.accepted() != accepted_before ) {
        return dl_fail( step, "tras vencer el plazo la conexión no debe reutilizarse: ok=" +
                        std::string( r.ok ? "true" : "false" ) + " en " + ms_text( reuse_ms ) +
                        " syncs nuevos=" + std::to_string( toy.syncs() - syncs_before - 1 ) );
    }
    dl_ok( step, "servidor mudo -> la consulta vuelve a los " + ms_text( silent_ms ) + " (plazo " +
           std::to_string( server_db::default_query_deadline_ms ) + " ms), sin SQLSTATE, transitoria, "
           "conexión cerrada (el servidor vio el cierre) y no reutilizada (\"" + deadline_err + "\")" );

    // 3. Next call reconnects, respecting the ensure_connected throttle.
    step = 3;
    watchdog.arm( step, 30 );
    toy.set_reply( toy_reply::ok );
    db->set_query_deadline( std::chrono::milliseconds( 1500 ) );
    int acc0 = toy.accepted();
    if( !db->ensure_connected( err ) || !db->ping( err ) || db->reconnect_count() != 1 ||
        toy.accepted() != acc0 + 1 ) {
        return dl_fail( step, "ensure_connected debía reconectar (conexión nueva) tras el plazo: " + err +
                        " reconexiones=" + std::to_string( db->reconnect_count() ) );
    }
    toy.set_reply( toy_reply::silent );
    t0 = db_now_ms();
    r = db->query( "select 1" );
    const long long second_ms = db_now_ms() - t0;
    why = check_deadline_failure( r, *db, second_ms, 1400, 1500 + slack );
    if( !why.empty() ) {
        return dl_fail( step, "segundo vencimiento (1500 ms): " + why );
    }
    db->set_reconnect_interval( std::chrono::milliseconds( 60000 ) );
    acc0 = toy.accepted();
    t0 = db_now_ms();
    const bool throttled_up = db->ensure_connected( err );
    const long long throttle_ms = db_now_ms() - t0;
    if( throttled_up || throttle_ms > 200 || toy.accepted() != acc0 ||
        err.find( "aplazada" ) == std::string::npos ) {
        return dl_fail( step, "dentro del intervalo debía negarse sin conectar: up=" +
                        std::string( throttled_up ? "true" : "false" ) + " en " + ms_text( throttle_ms ) +
                        " (\"" + err + "\")" );
    }
    const std::string throttle_err = err;
    toy.set_reply( toy_reply::ok );
    db->set_reconnect_interval( std::chrono::milliseconds( 0 ) );
    if( !db->ensure_connected( err ) || !db->ping( err ) || toy.accepted() != acc0 + 1 ||
        db->reconnect_count() != 2 ) {
        return dl_fail( step, "con intervalo 0 debía reconectar: " + err );
    }
    dl_ok( step, "ensure_connected abre una conexión nueva y la consulta va; segundo vencimiento a los " +
           ms_text( second_ms ) + "; dentro del intervalo -> \"" + throttle_err + "\" en " +
           ms_text( throttle_ms ) + " sin conectar; con intervalo 0 reconecta" );

    // 4. Partial answer: ParseComplete, BindComplete and part of the
    //    RowDescription, then silence.
    step = 4;
    watchdog.arm( step, 30 );
    int eofs0 = toy.eofs();
    toy.set_reply( toy_reply::partial );
    t0 = db_now_ms();
    r = db->query( "select 1" );
    const long long partial_ms = db_now_ms() - t0;
    why = check_deadline_failure( r, *db, partial_ms, 1400, 1500 + slack );
    if( !why.empty() ) {
        return dl_fail( step, "respuesta a medias: " + why );
    }
    if( !toy.wait_eofs( eofs0 + 1, 2000 ) ) {
        return dl_fail( step, "el servidor no vio el cierre tras la respuesta a medias" );
    }
    dl_ok( step, "respuesta a medias (15 bytes) y silencio -> vence a los " + ms_text( partial_ms ) +
           ", conexión cerrada" );

    // 5. Write side: a server that stops reading; a 32 MiB parameter fills
    //    the socket buffers and PQflush cannot finish.
    step = 5;
    watchdog.arm( step, 30 );
    toy.set_reply( toy_reply::ok );
    if( !db->ensure_connected( err ) ) {
        return dl_fail( step, "reconexión: " + err );
    }
    const int syncs0 = toy.syncs();
    toy.set_reply( toy_reply::silent_noread );
    {
        const std::string big( 32u << 20, 'x' );
        t0 = db_now_ms();
        r = db->query( "select length($1::text)", { big } );
    }
    const long long write_ms = db_now_ms() - t0;
    why = check_deadline_failure( r, *db, write_ms, 1400, 1500 + slack );
    if( !why.empty() ) {
        return dl_fail( step, "envío bloqueado: " + why );
    }
    if( toy.syncs() != syncs0 ) {
        return dl_fail( step, "el servidor recibió el Sync: el envío no estaba bloqueado" );
    }
    dl_ok( step, "servidor que no lee + parámetro de 32 MiB -> el envío se abandona a los " +
           ms_text( write_ms ) + " (sin Sync en el servidor: la sentencia no puede ejecutarse)" );

    // 6. connect() is bounded as a whole: a listener that never accepts, a
    //    server that accepts and never answers the startup, and one that
    //    sends 3 bytes of AuthenticationOk and goes silent.
    step = 6;
    watchdog.arm( step, 40 );
    std::string bounds;
    {
        silent_listener silent;
        if( silent.port() == 0 ) {
            return dl_fail( step, "no se pudo abrir el servidor TCP mudo" );
        }
        const std::string mute = "host=127.0.0.1 port=" + std::to_string( silent.port() ) +
                                 " dbname=x user=toy sslmode=disable gssencmode=disable";
        const std::vector<std::pair<std::string, std::string>> cases = {
            { "backlog sin accept", mute },
            { "acepta y calla", "" },
            { "AuthenticationOk a medias", "" },
        };
        for( size_t i = 0; i < cases.size(); ++i ) {
            toy.set_startup( i == 2 ? toy_startup::partial : toy_startup::silent );
            const std::string ci = i == 0 ? cases[i].second : toy.conninfo();
            err.clear();
            t0 = db_now_ms();
            std::unique_ptr<server_db> hung = server_db::connect( ci, err );
            const long long ms = db_now_ms() - t0;
            if( hung || err.empty() || ms < ( server_db::connect_timeout_s - 1 ) * 1000LL ||
                ms > server_db::connect_timeout_s * 1000LL + slack ) {
                return dl_fail( step, cases[i].first + ": connect volvió en " + ms_text( ms ) +
                                " con \"" + err + "\" (esperado fallo a los ~" +
                                std::to_string( server_db::connect_timeout_s ) + " s)" );
            }
            bounds += " " + cases[i].first + "=" + ms_text( ms );
        }
        toy.set_startup( toy_startup::normal );
    }
    dl_ok( step, "connect acotado:" + bounds + " (\"" + err + "\")" );

    // 7. The reconnection is bounded too.
    step = 7;
    watchdog.arm( step, 40 );
    toy.set_reply( toy_reply::silent );
    r = db->query( "select 1" );
    if( r.ok || db->connected() ) {
        return dl_fail( step, "preparación: la consulta debía vencer" );
    }
    toy.set_startup( toy_startup::silent );
    t0 = db_now_ms();
    const bool reset_up = db->ensure_connected( err );
    const long long reset_ms = db_now_ms() - t0;
    if( reset_up || reset_ms < ( server_db::connect_timeout_s - 1 ) * 1000LL ||
        reset_ms > server_db::connect_timeout_s * 1000LL + slack ||
        err.find( "reconexión fallida" ) == std::string::npos ) {
        return dl_fail( step, "reconexión contra un servidor que calla: up=" +
                        std::string( reset_up ? "true" : "false" ) + " en " + ms_text( reset_ms ) +
                        " (\"" + err + "\")" );
    }
    const std::string reset_err = err;
    toy.set_startup( toy_startup::normal );
    toy.set_reply( toy_reply::ok );
    if( !db->ensure_connected( err ) || !db->ping( err ) ) {
        return dl_fail( step, "tras la reconexión fallida debía volver a conectar: " + err );
    }
    db.reset();
    dl_ok( step, "reconexión contra un servidor que calla -> falla a los " + ms_text( reset_ms ) +
           " (\"" + reset_err + "\"); después reconecta" );

    // 8. No leaks: 5 rounds of connect, abandoned query, reconnection and a
    //    good query leave the process with the same descriptors/handles and
    //    threads (measured with no toy server alive, after a warm-up round
    //    that absorbs one-time allocations).
    step = 8;
    watchdog.arm( step, 60 );
    const auto round = []( toy_pg_server & t, std::string & e ) -> bool {
        t.set_reply( toy_reply::ok );
        std::unique_ptr<server_db> d = server_db::connect( t.conninfo(), e );
        if( !d ) {
            return false;
        }
        d->set_query_deadline( std::chrono::milliseconds( 300 ) );
        d->set_reconnect_interval( std::chrono::milliseconds( 0 ) );
        t.set_reply( toy_reply::silent );
        if( d->query( "select 1" ).ok || d->connected() ) {
            e = "la consulta no venció";
            return false;
        }
        t.set_reply( toy_reply::ok );
        if( !d->ensure_connected( e ) || !d->ping( e ) ) {
            return false;
        }
        return true;
    };
    {
        toy_pg_server warm;
        if( !round( warm, err ) ) {
            return dl_fail( step, "ronda de calentamiento: " + err );
        }
    }
    const int fds0 = open_handle_count();
    const int threads0 = thread_count();
    {
        toy_pg_server leak;
        for( int i = 0; i < 5; ++i ) {
            if( !round( leak, err ) ) {
                return dl_fail( step, "ronda " + std::to_string( i + 1 ) + ": " + err );
            }
        }
    }
    // toy (step 1) is still alive but idle: its connections were all closed.
    const int fds1 = open_handle_count();
    const int threads1 = thread_count();
    if( fds1 != fds0 || threads1 != threads0 ) {
        return dl_fail( step, "fuga: descriptores/handles " + std::to_string( fds0 ) + " -> " +
                        std::to_string( fds1 ) + ", hilos " + std::to_string( threads0 ) + " -> " +
                        std::to_string( threads1 ) );
    }
    dl_ok( step, "5 rondas (conectar, consulta abandonada, reconectar, consulta) sin fugas: "
           "descriptores/handles " + std::to_string( fds0 ) + " -> " + std::to_string( fds1 ) + ", hilos " +
           std::to_string( threads0 ) + " -> " + std::to_string( threads1 ) + " (-1 = no medible aquí)" );

    // 9. The REAL db_writer (default deadline) against a server that
    //    freezes: it detects it (transient warning) within the deadline,
    //    recovers when the server answers again and writes the queued job;
    //    stop(true, 1 s) with the server frozen and a job in flight returns
    //    within T + deadline.
    step = 9;
    watchdog.arm( step, 60 );
    {
        toy_pg_server wt;
        std::mutex lines_m;
        std::vector<std::pair<long long, std::string>> lines;
        db_writer_options o;
        o.application_name = "deadline-selftest";
        o.retry_min = std::chrono::milliseconds( 200 );
        o.retry_max = std::chrono::milliseconds( 1000 );
        o.warn_interval = std::chrono::milliseconds( 0 );
        o.log = [&lines_m, &lines]( const std::string & l ) {
            std::lock_guard<std::mutex> lk( lines_m );
            lines.emplace_back( db_now_ms(), l );
        };
        const auto find_line = [&lines_m, &lines]( const std::string & needle, long long after ) {
            std::lock_guard<std::mutex> lk( lines_m );
            for( const std::pair<long long, std::string> &l : lines ) {
                if( l.first >= after && l.second.find( needle ) != std::string::npos ) {
                    return l.first;
                }
            }
            return 0LL;
        };
        const auto wait_until = []( const std::function<bool()> &pred, int timeout_ms ) {
            const long long until = db_now_ms() + timeout_ms;
            while( !pred() && db_now_ms() < until ) {
                std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
            }
            return pred();
        };
        const std::string world_id = "00000000-0000-4000-8000-00000000d1d1";
        db_writer w;
        if( !w.start( wt.conninfo(), o, err ) ) {
            return dl_fail( step, "db_writer::start: " + err );
        }
        w.enqueue_clock( world_id, 1 );
        if( !wait_until( [&w]() {
        return w.stats().completed >= 1;
    }, 5000 ) ) {
            w.stop( false, 0 );
            return dl_fail( step, "el escritor no escribió el primer reloj contra el juguete" );
        }
        wt.set_reply( toy_reply::silent );
        const long long frozen_at = db_now_ms();
        w.enqueue_clock( world_id, 2 );
        long long detected = 0;
        wait_until( [&]() {
            detected = find_line( "plazo de consulta vencido", frozen_at );
            return detected != 0;
        }, server_db::default_query_deadline_ms + 4000 );
        const long long detect_ms = detected == 0 ? -1 : detected - frozen_at;
        if( detected == 0 || detect_ms < server_db::default_query_deadline_ms - 100 ||
            detect_ms > server_db::default_query_deadline_ms + slack ) {
            w.stop( false, 0 );
            return dl_fail( step, "el escritor no detectó el servidor congelado a tiempo (aviso a los " +
                            ms_text( detect_ms ) + ")" );
        }
        const long long thawed_at = db_now_ms();
        wt.set_reply( toy_reply::ok );
        if( !wait_until( [&w]() {
        return w.stats().completed >= 2;
    }, server_db::default_query_deadline_ms + 4000 ) ) {
            w.stop( false, 0 );
            return dl_fail( step, "el reloj en cola no se escribió tras descongelar" );
        }
        const long long recover_ms = db_now_ms() - thawed_at;
        bool recovered = false;
        for( const db_event &e : w.poll_events() ) {
            recovered = recovered || e.kind == db_event_kind::recovered;
        }
        if( !recovered ) {
            w.stop( false, 0 );
            return dl_fail( step, "falta el evento recovered tras descongelar" );
        }
        // Frozen again with a job in flight, then a graceful stop.
        wt.set_reply( toy_reply::silent );
        w.enqueue_clock( world_id, 3 );
        if( !wait_until( [&w]() {
        return w.stats().in_flight;
    }, 3000 ) ) {
            w.stop( false, 0 );
            return dl_fail( step, "el tercer reloj no llegó a estar en curso" );
        }
        const int stop_t = 1000;
        const db_writer_stop_result sr = w.stop( true, stop_t );
        if( sr.elapsed_ms > stop_t + server_db::default_query_deadline_ms + slack || sr.lost != 1 ) {
            return dl_fail( step, "stop(true, 1000) con el servidor congelado: " + ms_text( sr.elapsed_ms ) +
                            " lost=" + std::to_string( sr.lost ) + " (esperado <= " +
                            ms_text( stop_t + server_db::default_query_deadline_ms + slack ) + " y lost=1)" );
        }
        dl_ok( step, "db_writer real: congelado -> aviso transitorio a los " + ms_text( detect_ms ) +
               "; descongelado -> reloj en cola escrito a los " + ms_text( recover_ms ) + " (evento recovered); "
               "congelado con un trabajo en curso -> stop(true, 1000) vuelve en " + ms_text( sr.elapsed_ms ) +
               " con lost=1" );
    }

    // 10. Optional, only with DEADLINE_LIVE=1 and DATABASE_URL (driven by
    //     infra/engine-deadline-freeze.sh, which freezes the real PostgreSQL
    //     with docker pause): the program prints FREEZE-NOW / UNFREEZE-NOW
    //     and gives the script 3 s after each (a late freeze makes the query
    //     succeed: a FAIL, never a false PASS).
    const char *live = std::getenv( "DEADLINE_LIVE" );
    const char *url = std::getenv( "DATABASE_URL" );
    if( live != nullptr && std::string( live ) == "1" && url != nullptr && *url != '\0' ) {
        step = 10;
        watchdog.arm( step, 60 );
        std::unique_ptr<server_db> real = server_db::connect( url, err );
        if( !real || !real->ping( err ) ) {
            return dl_fail( step, "no conecta con DATABASE_URL: " + err );
        }
        real->set_reconnect_interval( std::chrono::milliseconds( 0 ) );
        dl_line( "FREEZE-NOW" );
        std::this_thread::sleep_for( std::chrono::milliseconds( 3000 ) );
        t0 = db_now_ms();
        r = real->query( "select 1" );
        const long long live_ms = db_now_ms() - t0;
        why = check_deadline_failure( r, *real, live_ms, server_db::default_query_deadline_ms - 100,
                                      server_db::default_query_deadline_ms + slack );
        if( !why.empty() ) {
            return dl_fail( step, "PostgreSQL congelado: " + why );
        }
        t0 = db_now_ms();
        const bool up_frozen = real->ensure_connected( err );
        const long long reconnect_frozen_ms = db_now_ms() - t0;
        if( up_frozen || reconnect_frozen_ms > server_db::connect_timeout_s * 1000LL + slack ) {
            return dl_fail( step, "reconexión con PostgreSQL congelado: up=" +
                            std::string( up_frozen ? "true" : "false" ) + " en " +
                            ms_text( reconnect_frozen_ms ) + " (\"" + err + "\")" );
        }
        const std::string frozen_err = err;
        dl_line( "UNFREEZE-NOW" );
        std::this_thread::sleep_for( std::chrono::milliseconds( 3000 ) );
        t0 = db_now_ms();
        bool back = false;
        while( !back && db_now_ms() - t0 < 30000 ) {
            back = real->ensure_connected( err ) && real->ping( err );
            if( !back ) {
                std::this_thread::sleep_for( std::chrono::milliseconds( 250 ) );
            }
        }
        if( !back ) {
            return dl_fail( step, "tras descongelar no reconecta: " + err );
        }
        dl_ok( step, "PostgreSQL real congelado: select 1 vuelve a los " + ms_text( live_ms ) +
               " sin SQLSTATE; reconexión congelada falla a los " + ms_text( reconnect_frozen_ms ) + " (\"" +
               frozen_err + "\"); al descongelar reconecta en " + ms_text( db_now_ms() - t0 ) );
    } else {
        dl_line( "step 10 (PostgreSQL real congelado) omitido: solo con DEADLINE_LIVE=1 y DATABASE_URL" );
    }

    watchdog.disarm();
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace

int run_db_deadline_selftest()
{
    int step = 0;
    try {
        return run_db_deadline_selftest_impl( step );
    } catch( const std::exception &e ) {
        return dl_fail( step, std::string( "excepción: " ) + e.what() );
    } catch( ... ) {
        return dl_fail( step, "excepción desconocida" );
    }
}

// ---------------------------------------------------------------------------
// server_db
// ---------------------------------------------------------------------------

namespace
{

// Owns a PGresult and clears it on every path.
class pg_result_ptr
{
    public:
        explicit pg_result_ptr( PGresult *res ) : res_( res ) {}
        ~pg_result_ptr() {
            if( res_ != nullptr ) {
                PQclear( res_ );
            }
        }
        pg_result_ptr( const pg_result_ptr & ) = delete;
        pg_result_ptr &operator=( const pg_result_ptr & ) = delete;
        PGresult *get() const {
            return res_;
        }

    private:
        PGresult *res_;
};

// First line of a libpq message without trailing blanks, with every
// occurrence of `secret` replaced.
std::string clean_libpq_message( const char *msg, const std::string &secret )
{
    std::string m = msg == nullptr ? std::string() : std::string( msg );
    if( !secret.empty() ) {
        for( size_t at = m.find( secret ); at != std::string::npos; at = m.find( secret, at ) ) {
            m.replace( at, secret.size(), "***" );
            at += 3;
        }
    }
    const size_t eol = m.find_first_of( "\r\n" );
    if( eol != std::string::npos ) {
        m.erase( eol );
    }
    while( !m.empty() && ( m.back() == ' ' || m.back() == '\t' ) ) {
        m.pop_back();
    }
    return m.empty() ? std::string( "error desconocido de libpq" ) : m;
}

void notice_receiver( void * /*arg*/, const PGresult *res )
{
    const char *severity = PQresultErrorField( res, PG_DIAG_SEVERITY_NONLOCALIZED );
    const char *state = PQresultErrorField( res, PG_DIAG_SQLSTATE );
    std::fprintf( stderr, "[server_db] aviso de PostgreSQL: %s %s (texto omitido)\n",
                  severity != nullptr ? severity : "NOTICE", state != nullptr ? state : "-----" );
    std::fflush( stderr );
}

// Opens a connection with `conninfo` + `fixed` (PQconnectStartParams,
// expand_dbname = 1) and drives PQconnectPoll on the socket until it is up
// or `budget` has passed IN TOTAL (all hosts together: libpq's own
// connect_timeout only applies to PQconnectdb and is per host). The new
// connection is put in non-blocking mode, so neither a query's flush nor
// PQfinish's Terminate message can ever wait on a full socket. nullptr with
// `err` (scrubbed) on failure.
PGconn *open_bounded( const std::string &conninfo,
                      const std::vector<std::pair<std::string, std::string>> &fixed,
                      std::chrono::milliseconds budget, const std::string &secret, std::string &err )
{
    std::vector<const char *> keys;
    std::vector<const char *> vals;
    keys.push_back( "dbname" );
    vals.push_back( conninfo.c_str() );
    for( const std::pair<std::string, std::string> &kv : fixed ) {
        keys.push_back( kv.first.c_str() );
        vals.push_back( kv.second.c_str() );
    }
    keys.push_back( nullptr );
    vals.push_back( nullptr );
    const steady_clock::time_point deadline = steady_clock::now() + budget;
    // Name resolution (getaddrinfo) happens inside these calls and is the
    // only part not bounded here (the OS resolver's own timeouts).
    PGconn *conn = PQconnectStartParams( keys.data(), vals.data(), 1 );
    if( conn == nullptr ) {
        err = "libpq no pudo reservar la conexión";
        return nullptr;
    }
    // Per the libpq docs: start as if PQconnectPoll had asked for WRITING.
    PostgresPollingStatusType st = PQstatus( conn ) == CONNECTION_BAD ? PGRES_POLLING_FAILED :
                                   PGRES_POLLING_WRITING;
    while( st != PGRES_POLLING_OK && st != PGRES_POLLING_FAILED ) {
        // The socket may change between calls (next address or host).
        const int w = wait_socket( pq_sock( PQsocket( conn ) ), st == PGRES_POLLING_READING,
                                   st == PGRES_POLLING_WRITING, deadline );
        if( w == 0 ) {
            err = "plazo de conexión vencido: el servidor no completó el inicio de sesión en " +
                  std::to_string( budget.count() ) + " ms";
            PQfinish( conn );   // still starting up: no Terminate is sent
            return nullptr;
        }
        if( w < 0 ) {
            err = "conexión: fallo al esperar en el socket";
            PQfinish( conn );
            return nullptr;
        }
        st = PQconnectPoll( conn );
    }
    if( st == PGRES_POLLING_FAILED || PQstatus( conn ) != CONNECTION_OK ) {
        err = clean_libpq_message( PQerrorMessage( conn ), secret );
        PQfinish( conn );
        return nullptr;
    }
    if( PQsetnonblocking( conn, 1 ) != 0 ) {
        err = "no se pudo poner la conexión en modo no bloqueante: " +
              clean_libpq_message( PQerrorMessage( conn ), secret );
        PQfinish( conn );
        return nullptr;
    }
    // Server NOTICE/WARNING messages: one line with severity and SQLSTATE
    // only (their text may carry data), never libpq's default dump.
    PQsetNoticeReceiver( conn, notice_receiver, nullptr );
    return conn;
}

std::chrono::milliseconds connect_budget()
{
    return std::chrono::milliseconds( server_db::connect_timeout_s * 1000LL );
}

} // namespace

std::vector<std::pair<std::string, std::string>> server_db::fixed_connection_options()
{
    std::vector<std::pair<std::string, std::string>> o = {
        { "connect_timeout", std::to_string( connect_timeout_s ) },
        { "application_name", application_name },
        { "options", "-c statement_timeout=" + std::to_string( statement_timeout_ms ) },
        { "client_encoding", "UTF8" },
        // A server that goes silent mid-session (docker pause, suspended VM,
        // network hole) would otherwise leave recv() waiting for the OS
        // keepalive default (~2 h on Windows): probe after 5 s idle, every
        // 2 s, give up after 3 lost probes.
        { "keepalives", "1" },
        { "keepalives_idle", std::to_string( keepalives_idle_s ) },
        { "keepalives_interval", std::to_string( keepalives_interval_s ) },
        { "keepalives_count", std::to_string( keepalives_count ) },
    };
#if defined(__linux__)
    // Linux only (libpq ignores it elsewhere): unacknowledged data also
    // ends the connection after this many ms.
    o.emplace_back( "tcp_user_timeout", "10000" );
#endif
    return o;
}

std::string server_db::effective_option( const std::string &key ) const
{
    if( conn_ == nullptr || key == "password" ) {
        return std::string();
    }
    std::string v;
    PQconninfoOption *opts = PQconninfo( conn_ );
    if( opts == nullptr ) {
        return v;
    }
    for( PQconninfoOption *o = opts; o->keyword != nullptr; ++o ) {
        if( key == o->keyword && o->val != nullptr ) {
            v = o->val;
        }
    }
    PQconninfoFree( opts );
    return v;
}

std::string db_result::value( size_t r, size_t c, const std::string &fallback ) const
{
    if( r >= rows.size() || c >= rows[r].size() || !rows[r][c] ) {
        return fallback;
    }
    return *rows[r][c];
}

server_db::server_db( pg_conn *conn, std::string conninfo, std::string secret ) : conn_( conn ),
    conninfo_( std::move( conninfo ) ), secret_( std::move( secret ) )
{
}

server_db::~server_db()
{
    drop_connection();
    std::fill( conninfo_.begin(), conninfo_.end(), '\0' );
    std::fill( secret_.begin(), secret_.end(), '\0' );
}

void server_db::drop_connection()
{
    if( conn_ != nullptr ) {
        PQfinish( conn_ );
        conn_ = nullptr;
    }
}

std::chrono::milliseconds server_db::query_deadline() const
{
    return query_deadline_;
}

void server_db::set_query_deadline( std::chrono::milliseconds deadline )
{
    query_deadline_ = deadline < std::chrono::milliseconds( 1 ) ? std::chrono::milliseconds( 1 ) :
                      deadline;
}

int server_db::deadline_expirations() const
{
    return deadline_expirations_;
}

std::unique_ptr<server_db> server_db::connect( const std::string &conninfo, std::string &err )
{
    err.clear();
    try {
        // Parse first: libpq's parse errors quote pieces of the string (a
        // password included), so they are never passed through.
        std::string secret;
        char *parse_err = nullptr;
        PQconninfoOption *opts = PQconninfoParse( conninfo.c_str(), &parse_err );
        if( parse_err != nullptr ) {
            PQfreemem( parse_err );
        }
        if( opts == nullptr ) {
            err = "cadena de conexión inválida (no se muestra)";
            return nullptr;
        }
        for( PQconninfoOption *o = opts; o->keyword != nullptr; ++o ) {
            if( std::string( o->keyword ) == "password" && o->val != nullptr ) {
                secret = o->val;
            }
        }
        PQconninfoFree( opts );

        // expand_dbname = 1: the first "dbname" value is expanded as the
        // connection string; the keys after it override the same keys in it.
        PGconn *conn = open_bounded( conninfo, fixed_connection_options(), connect_budget(), secret,
                                     err );
        if( conn == nullptr ) {
            return nullptr;
        }
        try {
            return std::unique_ptr<server_db>( new server_db( conn, conninfo, std::move( secret ) ) );
        } catch( ... ) {
            PQfinish( conn );
            throw;
        }
    } catch( const std::exception &e ) {
        err = std::string( "excepción al conectar: " ) + e.what();
        return nullptr;
    }
}

std::string server_db::clean_error( const char *msg ) const
{
    return clean_libpq_message( msg, secret_ );
}

bool server_db::ping( std::string &err )
{
    const db_result r = query( "select 1" );
    if( !r.ok ) {
        err = r.error;
        return false;
    }
    if( r.rows.size() != 1 || r.value( 0, 0 ) != "1" ) {
        err = "select 1 no devolvió 1";
        return false;
    }
    return true;
}

db_result server_db::query( const std::string &sql,
                            const std::vector<std::optional<std::string>> &params )
{
    db_result out;
    // Between the send and the last PGresult the connection is mid-protocol:
    // any way out other than a complete drain closes it (never reused).
    bool in_flight = false;
    try {
        if( conn_ == nullptr || PQstatus( conn_ ) != CONNECTION_OK ) {
            out.error = "sin conexión con la base de datos";
            return out;
        }
        std::vector<const char *> values;
        values.reserve( params.size() );
        for( const std::optional<std::string> &p : params ) {
            values.push_back( p ? p->c_str() : nullptr );
        }
        const steady_clock::time_point deadline = steady_clock::now() + query_deadline_;
        // A client-side failure: no SQLSTATE (transient for classify), the
        // connection is closed.
        const auto client_failure = [&]( const std::string & msg ) {
            out = db_result();
            out.error = msg;
            drop_connection();
            in_flight = false;
            return out;
        };
        const auto expired = [&]( const char *phase ) {
            ++deadline_expirations_;
            return client_failure( "plazo de consulta vencido: la base de datos no respondió en " +
                                   std::to_string( query_deadline_.count() ) + " ms (" + phase +
                                   "); conexión cerrada" );
        };
        // Text parameters, types inferred by the server, text results. The
        // connection is non-blocking: this only queues (and tries to send).
        in_flight = true;
        if( PQsendQueryParams( conn_, sql.c_str(), static_cast<int>( values.size() ), nullptr,
                               values.empty() ? nullptr : values.data(), nullptr, nullptr, 0 ) == 0 ) {
            return client_failure( clean_error( PQerrorMessage( conn_ ) ) );
        }
        const sock_t sock = pq_sock( PQsocket( conn_ ) );
        // 1. Send everything. While the output is stuck the server may be
        //    writing to us (a notice, an early error): read too, or both
        //    sides could wait on each other (libpq docs, PQflush).
        for( ;; ) {
            const int f = PQflush( conn_ );
            if( f == 0 ) {
                break;
            }
            if( f < 0 ) {
                return client_failure( clean_error( PQerrorMessage( conn_ ) ) );
            }
            const int w = wait_socket( sock, true, true, deadline );
            if( w == 0 ) {
                return expired( "envío" );
            }
            if( w < 0 || PQconsumeInput( conn_ ) == 0 ) {
                return client_failure( clean_error( PQerrorMessage( conn_ ) ) );
            }
        }
        // 2. Read every result until PQgetResult() returns NULL. A single
        //    statement gives one; keep the first error, else the last one.
        PGresult *kept = nullptr;
        const auto keep = [&kept]( PGresult * r ) {
            const bool kept_is_error = kept != nullptr && PQresultStatus( kept ) != PGRES_TUPLES_OK &&
                                       PQresultStatus( kept ) != PGRES_COMMAND_OK;
            if( kept_is_error ) {
                PQclear( r );
            } else {
                if( kept != nullptr ) {
                    PQclear( kept );
                }
                kept = r;
            }
        };
        for( ;; ) {
            while( PQisBusy( conn_ ) ) {
                const int w = wait_socket( sock, true, false, deadline );
                if( w == 0 ) {
                    if( kept != nullptr ) {
                        PQclear( kept );
                    }
                    return expired( "respuesta" );
                }
                if( w < 0 || PQconsumeInput( conn_ ) == 0 ) {
                    if( kept != nullptr ) {
                        PQclear( kept );
                    }
                    return client_failure( clean_error( PQerrorMessage( conn_ ) ) );
                }
            }
            PGresult *next = PQgetResult( conn_ );
            if( next == nullptr ) {
                break;
            }
            const ExecStatusType st = PQresultStatus( next );
            if( st == PGRES_COPY_IN || st == PGRES_COPY_OUT || st == PGRES_COPY_BOTH ) {
                PQclear( next );
                if( kept != nullptr ) {
                    PQclear( kept );
                }
                return client_failure( "COPY no está admitido en server_db::query" );
            }
            keep( next );
        }
        in_flight = false;
        pg_result_ptr res( kept );
        if( res.get() == nullptr ) {
            return client_failure( clean_error( PQerrorMessage( conn_ ) ) );
        }
        // E.g. a FATAL from the server (57P01) that ended the session: the
        // error is returned as is and the dead connection is closed.
        if( PQstatus( conn_ ) != CONNECTION_OK ) {
            drop_connection();
        }
        const ExecStatusType status = PQresultStatus( res.get() );
        if( status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK ) {
            const char *state = PQresultErrorField( res.get(), PG_DIAG_SQLSTATE );
            out.sqlstate = state == nullptr ? std::string() : std::string( state );
            const char *constraint = PQresultErrorField( res.get(), PG_DIAG_CONSTRAINT_NAME );
            out.constraint = constraint == nullptr ? std::string() : std::string( constraint );
            const char *primary = PQresultErrorField( res.get(), PG_DIAG_MESSAGE_PRIMARY );
            out.error = clean_error( primary != nullptr ? primary :
                                     PQresultErrorMessage( res.get() ) );
            return out;
        }
        const int ncols = PQnfields( res.get() );
        const int nrows = PQntuples( res.get() );
        out.columns.reserve( ncols );
        for( int c = 0; c < ncols; ++c ) {
            out.columns.emplace_back( PQfname( res.get(), c ) );
        }
        out.rows.reserve( nrows );
        for( int r = 0; r < nrows; ++r ) {
            std::vector<std::optional<std::string>> row;
            row.reserve( ncols );
            for( int c = 0; c < ncols; ++c ) {
                if( PQgetisnull( res.get(), r, c ) ) {
                    row.emplace_back( std::nullopt );
                } else {
                    row.emplace_back( std::string( PQgetvalue( res.get(), r, c ),
                                                   PQgetlength( res.get(), r, c ) ) );
                }
            }
            out.rows.push_back( std::move( row ) );
        }
        const char *tuples = PQcmdTuples( res.get() );
        if( tuples != nullptr && *tuples != '\0' ) {
            out.affected = std::strtoll( tuples, nullptr, 10 );
        }
        out.ok = true;
    } catch( const std::exception &e ) {
        out = db_result();
        out.error = std::string( "excepción en la consulta: " ) + e.what();
        if( in_flight ) {
            drop_connection();
        }
    }
    return out;
}

bool server_db::ensure_connected( std::string &err )
{
    if( connected() ) {
        return true;
    }
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if( attempted_reconnect_ && now - last_reconnect_attempt_ < reconnect_interval_ ) {
        const long long wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      reconnect_interval_ - ( now - last_reconnect_attempt_ ) ).count();
        err = "reconexión aplazada: el último intento fue hace menos de " +
              std::to_string( reconnect_interval_.count() ) + " ms (faltan " +
              std::to_string( wait_ms ) + " ms)";
        return false;
    }
    attempted_reconnect_ = true;
    last_reconnect_attempt_ = now;
    if( conninfo_.empty() ) {
        err = "sin conexión con la base de datos";
        return false;
    }
    try {
        // Not PQreset: its blocking reconnection is only bounded per host by
        // libpq's own clock, and the connection may already be closed (an
        // expired deadline). A new connection, bounded as a whole.
        drop_connection();
        std::string why;
        PGconn *conn = open_bounded( conninfo_, fixed_connection_options(), connect_budget(), secret_,
                                     why );
        if( conn == nullptr ) {
            err = "reconexión fallida: " + why;
            return false;
        }
        conn_ = conn;
    } catch( const std::exception &e ) {
        err = std::string( "reconexión fallida: excepción: " ) + e.what();
        return false;
    }
    ++reconnects_;
    return true;
}

bool server_db::connected() const
{
    return conn_ != nullptr && PQstatus( conn_ ) == CONNECTION_OK;
}

int server_db::backend_pid() const
{
    return connected() ? PQbackendPID( conn_ ) : 0;
}

int server_db::reconnect_count() const
{
    return reconnects_;
}

std::chrono::milliseconds server_db::reconnect_interval() const
{
    return reconnect_interval_;
}

void server_db::set_reconnect_interval( std::chrono::milliseconds interval )
{
    reconnect_interval_ = interval < std::chrono::milliseconds( 0 ) ?
                          std::chrono::milliseconds( 0 ) : interval;
}

std::string server_db::libpq_version()
{
    const int v = PQlibVersion();
    return std::to_string( v / 10000 ) + "." + std::to_string( v % 100 );
}
