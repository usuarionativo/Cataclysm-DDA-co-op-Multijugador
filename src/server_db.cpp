#include "server_db.h"
#include "server_headless.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <thread>
#include <utility>

#include <libpq-fe.h>

// ---------------------------------------------------------------------------
// --db-selftest
// ---------------------------------------------------------------------------

namespace
{

const char *const db_tag = "[db-selftest]";
constexpr int db_steps = 9;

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
        db_watchdog() {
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
                                 "se aborta el proceso\nRESULT: FAIL\n", db_tag, step_.load(),
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                std::this_thread::sleep_for( std::chrono::milliseconds( 100 ) );
            }
        }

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

    // 9. ensure_connected(): the backend is terminated from a SECOND
    //    connection of the same role (allowed for one's own role); ping then
    //    fails, ensure_connected() reconnects (new backend), and a second
    //    break right away is throttled until the interval allows a retry.
    step = 9;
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

} // namespace

std::string db_result::value( size_t r, size_t c, const std::string &fallback ) const
{
    if( r >= rows.size() || c >= rows[r].size() || !rows[r][c] ) {
        return fallback;
    }
    return *rows[r][c];
}

server_db::server_db( pg_conn *conn, std::string secret ) : conn_( conn ),
    secret_( std::move( secret ) )
{
}

server_db::~server_db()
{
    if( conn_ != nullptr ) {
        PQfinish( conn_ );
    }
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
        const std::string timeout = std::to_string( connect_timeout_s );
        const std::string options = "-c statement_timeout=" + std::to_string( statement_timeout_ms );
        const char *const keys[] = { "dbname", "connect_timeout", "application_name", "options", nullptr };
        const char *const vals[] = { conninfo.c_str(), timeout.c_str(), application_name,
                                     options.c_str(), nullptr
                                   };
        PGconn *conn = PQconnectdbParams( keys, vals, 1 );
        if( conn == nullptr ) {
            err = "libpq no pudo reservar la conexión";
            return nullptr;
        }
        if( PQstatus( conn ) != CONNECTION_OK ) {
            err = clean_libpq_message( PQerrorMessage( conn ), secret );
            PQfinish( conn );
            return nullptr;
        }
        return std::unique_ptr<server_db>( new server_db( conn, std::move( secret ) ) );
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
        // Text parameters, types inferred by the server, text results.
        pg_result_ptr res( PQexecParams( conn_, sql.c_str(), static_cast<int>( values.size() ),
                                         nullptr, values.empty() ? nullptr : values.data(),
                                         nullptr, nullptr, 0 ) );
        if( res.get() == nullptr ) {
            out.error = clean_error( PQerrorMessage( conn_ ) );
            return out;
        }
        const ExecStatusType status = PQresultStatus( res.get() );
        if( status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK ) {
            const char *state = PQresultErrorField( res.get(), PG_DIAG_SQLSTATE );
            out.sqlstate = state == nullptr ? std::string() : std::string( state );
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
    if( conn_ == nullptr ) {
        err = "sin conexión con la base de datos";
        return false;
    }
    PQreset( conn_ );
    if( PQstatus( conn_ ) != CONNECTION_OK ) {
        err = "reconexión fallida: " + clean_error( PQerrorMessage( conn_ ) );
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
