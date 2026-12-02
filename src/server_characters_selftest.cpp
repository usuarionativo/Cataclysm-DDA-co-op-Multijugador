// --characters-selftest (I3, Task 8b): the character repository and the
// asynchronous writer against the REAL characters table of cdda_test with the
// engine role. Only compiled into cataclysm-server with -DDB=ON
// (SERVER_DB_SOURCES). Does not boot the engine.
//
// Launched by infra/engine-characters.sh (make -C infra engine-characters),
// which creates the throwaway accounts as the owner and passes, ONLY in the
// child's environment:
//   CHARTEST_ACCOUNT_IDS        4 normal account ids, comma-separated
//   CHARTEST_BANNED_ACCOUNT_ID  1 banned account id
//   CHARTEST_WORLD_ID           id of valle-muerto in cdda_test
//   CHARTEST_TOKEN              16 hex: audit actor "chartest-<token>" and
//                               application_name of the writers
// The selftest deletes nothing: the wrapper removes the characters, the
// accounts and the audit rows, restores world_clock, and verifies the audit
// rows this program reports in its "AUDIT-EXPECT" line (the engine role has
// no SELECT on audit_log).

#include "server_characters.h"
#include "server_db.h"
#include "server_db_writer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <libpq-fe.h>

namespace
{

const char *const ct_tag = "[characters-selftest]";
constexpr int ct_sgv = 39;      // savegame_version written by the tests
constexpr int ct_sgv2 = 40;

void ct_line( const std::string &line )
{
    std::printf( "%s %s\n", ct_tag, line.c_str() );
    std::fflush( stdout );
}

long long ct_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

void ct_sleep_ms( int ms )
{
    std::this_thread::sleep_for( std::chrono::milliseconds( ms ) );
}

// A step that hangs ends the process with RESULT: FAIL (same pattern as the
// other selftests).
class ct_watchdog
{
    public:
        ct_watchdog() {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~ct_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        ct_watchdog( const ct_watchdog & ) = delete;
        ct_watchdog &operator=( const ct_watchdog & ) = delete;

        void arm( int step, int seconds ) {
            step_.store( step );
            budget_s_.store( seconds );
            deadline_ms_.store( ct_now_ms() + seconds * 1000LL );
        }
        void disarm() {
            deadline_ms_.store( 0 );
        }

    private:
        void run() {
            while( !stop_.load() ) {
                const long long deadline = deadline_ms_.load();
                if( deadline != 0 && ct_now_ms() > deadline ) {
                    std::printf( "%s FAIL step %d: WATCHDOG: el paso no terminó en %d s (colgado); "
                                 "se aborta el proceso\nRESULT: FAIL\n", ct_tag, step_.load(),
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                ct_sleep_ms( 100 );
            }
        }

        std::atomic<bool> stop_{ false };
        std::atomic<int> step_{ 0 };
        std::atomic<int> budget_s_{ 0 };
        std::atomic<long long> deadline_ms_{ 0 };
        std::thread thread_;
};

int ct_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\nRESULT: FAIL\n", ct_tag, step, reason.c_str() );
    std::fflush( stdout );
    return 1;
}

void ct_ok( int step, const std::string &what )
{
    ct_line( "OK step " + std::to_string( step ) + ": " + what );
}

std::string env_or_empty( const char *name )
{
    const char *v = std::getenv( name );
    return v == nullptr ? std::string() : std::string( v );
}

std::string describe( const db_result &r )
{
    if( r.ok ) {
        return "ok (" + std::to_string( r.rows.size() ) + " filas)";
    }
    return "SQLSTATE " + ( r.sqlstate.empty() ? std::string( "(vacío)" ) : r.sqlstate ) + ": " +
           r.error;
}

std::string describe( const server_characters::repo_result &r )
{
    std::string s = server_characters::repo_status_name( r.status );
    if( !r.ok() ) {
        s += " (SQLSTATE " + ( r.sqlstate.empty() ? std::string( "vacío" ) : r.sqlstate ) + ": " +
             r.error + ")";
    }
    return s;
}

std::vector<std::string> split_commas( const std::string &s )
{
    std::vector<std::string> out;
    size_t from = 0;
    while( from <= s.size() ) {
        const size_t at = s.find( ',', from );
        out.push_back( s.substr( from, at == std::string::npos ? std::string::npos : at - from ) );
        if( at == std::string::npos ) {
            break;
        }
        from = at + 1;
    }
    return out;
}

std::string random_uuid()
{
    std::random_device rd;
    std::mt19937_64 gen( ( static_cast<uint64_t>( rd() ) << 32 ) ^ rd() ^
                         static_cast<uint64_t>( ct_now_ms() ) );
    const char *hex = "0123456789abcdef";
    std::string s;
    for( int i = 0; i < 32; ++i ) {
        if( i == 8 || i == 12 || i == 16 || i == 20 ) {
            s += '-';
        }
        int v = static_cast<int>( gen() & 0xf );
        if( i == 12 ) {
            v = 4;
        } else if( i == 16 ) {
            v = 8 | ( v & 3 );
        }
        s += hex[v];
    }
    return s;
}

// Same connection string as key='value' pairs with host and port replaced
// (credentials and database kept). Empty if it does not parse.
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

// One characters row as the tests compare it.
struct ct_row {
    bool found = false;
    std::string status;
    int version = -1;
    std::string data;
    std::string sgv;
    std::string pos;            // "x,y,z"
    std::string saved_at;
    bool died = false;
    std::string death_cause;
    std::string account_id;
};

ct_row read_row( server_db &db, const std::string &id )
{
    ct_row row;
    const db_result r = db.query(
                            "select status, version::text, data::text, coalesce(savegame_version::text, ''), "
                            "coalesce(pos_x::text, '') || ',' || coalesce(pos_y::text, '') || ',' || "
                            "coalesce(pos_z::text, ''), coalesce(saved_at::text, ''), (died_at is not null)::text, "
                            "coalesce(death_cause, ''), account_id::text from characters where id = $1::uuid", { id } );
    if( !r.ok || r.rows.size() != 1 ) {
        return row;
    }
    row.found = true;
    row.status = r.value( 0, 0 );
    row.version = std::atoi( r.value( 0, 1 ).c_str() );
    row.data = r.value( 0, 2 );
    row.sgv = r.value( 0, 3 );
    row.pos = r.value( 0, 4 );
    row.saved_at = r.value( 0, 5 );
    row.died = r.value( 0, 6 ) == "true";
    row.death_cause = r.value( 0, 7 );
    row.account_id = r.value( 0, 8 );
    return row;
}

std::string row_text( const ct_row &w )
{
    if( !w.found ) {
        return "(fila no encontrada)";
    }
    return "status=" + w.status + " version=" + std::to_string( w.version ) + " pos=" + w.pos +
           " savegame_version=" + w.sgv + " died=" + ( w.died ? "t" : "f" ) + " data=" + w.data;
}

// Semantic jsonb equality decided by PostgreSQL.
bool data_is( server_db &db, const std::string &id, const std::string &json )
{
    const db_result r = db.query( "select (data = $2::jsonb)::text from characters where id = $1::uuid",
    { id, json } );
    return r.ok && r.value( 0, 0 ) == "true";
}

// (alive, total) characters of an account in the world; (-1, -1) on error.
std::pair<int, int> count_chars( server_db &db, const std::string &acc, const std::string &world )
{
    const db_result r = db.query(
                            "select (count(*) filter (where status = 'alive'))::text, count(*)::text "
                            "from characters where account_id = $1::uuid and world_id = $2::uuid", { acc, world } );
    if( !r.ok || r.rows.size() != 1 ) {
        return { -1, -1 };
    }
    return { std::atoi( r.value( 0, 0 ).c_str() ), std::atoi( r.value( 0, 1 ).c_str() ) };
}

long long read_clock( server_db &db, const std::string &world )
{
    const db_result r = db.query( "select current_turn::text from world_clock where world_id = $1::uuid",
    { world } );
    if( !r.ok || r.rows.size() != 1 ) {
        return -1;
    }
    return std::atoll( r.value( 0, 0 ).c_str() );
}

// Thread-safe log sink for a writer (counts its warning lines).
class ct_log_sink
{
    public:
        void add( const std::string &line ) {
            std::lock_guard<std::mutex> lk( m_ );
            lines_.push_back( line );
        }
        std::vector<std::string> lines() const {
            std::lock_guard<std::mutex> lk( m_ );
            return lines_;
        }
    private:
        mutable std::mutex m_;
        std::vector<std::string> lines_;
};

// Waits until the writer has nothing queued nor in flight; false on timeout.
bool wait_idle( db_writer &w, int timeout_ms )
{
    const long long until = ct_now_ms() + timeout_ms;
    while( ct_now_ms() < until ) {
        const db_writer_stats s = w.stats();
        if( s.queued == 0 && !s.in_flight ) {
            return true;
        }
        ct_sleep_ms( 20 );
    }
    return false;
}

std::string stats_text( const db_writer_stats &s )
{
    return "queued=" + std::to_string( s.queued ) + " completed=" + std::to_string( s.completed ) +
           " coalesced=" + std::to_string( s.coalesced ) + " dropped_overflow=" +
           std::to_string( s.dropped_overflow ) + " retries=" + std::to_string( s.retries ) +
           " permanent=" + std::to_string( s.permanent_failures ) + " conflicts=" +
           std::to_string( s.conflicts ) + " skipped=" + std::to_string( s.skipped ) + " lost=" +
           std::to_string( s.lost_on_stop ) + " last=" + s.last_error_class + "/" + s.last_sqlstate;
}

std::string events_text( const std::vector<db_event> &ev )
{
    std::string s;
    for( const db_event &e : ev ) {
        s += std::string( s.empty() ? "" : "; " ) + db_event_kind_name( e.kind ) + "(" + e.job + " " +
             e.character_id + " " + e.sqlstate + ")";
    }
    return s.empty() ? std::string( "(ninguno)" ) : s;
}

int run_impl( int &step )
{
    using namespace server_characters;
    ct_watchdog watchdog;
    std::string err;

    // ---------------------------------------------------------------- 0
    step = 0;
    watchdog.arm( step, 30 );
    const std::string url = env_or_empty( "DATABASE_URL" );
    const std::vector<std::string> accs = split_commas( env_or_empty( "CHARTEST_ACCOUNT_IDS" ) );
    const std::string banned = env_or_empty( "CHARTEST_BANNED_ACCOUNT_ID" );
    const std::string world = env_or_empty( "CHARTEST_WORLD_ID" );
    const std::string token = env_or_empty( "CHARTEST_TOKEN" );
    if( url.empty() ) {
        return ct_fail( step, "falta DATABASE_URL (lanzar con make -C infra engine-characters, que pasa "
                        "por infra/engine-env.sh)" );
    }
    bool fixtures_ok = accs.size() == 4 && is_canonical_uuid( banned ) && is_canonical_uuid( world ) &&
                       token.size() == 16 &&
                       token.find_first_not_of( "0123456789abcdef" ) == std::string::npos;
    for( const std::string &a : accs ) {
        fixtures_ok = fixtures_ok && is_canonical_uuid( a ) && a != banned;
    }
    if( !fixtures_ok ) {
        return ct_fail( step, "CHARTEST_ACCOUNT_IDS (4 uuid), CHARTEST_BANNED_ACCOUNT_ID, CHARTEST_WORLD_ID "
                        "o CHARTEST_TOKEN ausentes o inválidos (los crea infra/engine-characters.sh)" );
    }
    std::unique_ptr<server_db> db = server_db::connect( url, err );
    if( !db ) {
        return ct_fail( step, "no conecta con la base: " + err );
    }
    {
        const db_result r = db->query( "select current_user::text, current_database()::text, "
                                       "(select rolsuper from pg_roles where rolname = current_user)::text" );
        if( !r.ok || r.rows.size() != 1 ) {
            return ct_fail( step, "consulta de sesión: " + describe( r ) );
        }
        if( r.value( 0, 0 ) != "cdda_engine" || r.value( 0, 2 ) != "false" ) {
            return ct_fail( step, "el rol es '" + r.value( 0, 0 ) + "' (superusuario=" + r.value( 0, 2 ) +
                            "): se exige cdda_engine sin superusuario" );
        }
        if( r.value( 0, 1 ) != "cdda_test" ) {
            return ct_fail( step, "la base es '" + r.value( 0, 1 ) +
                            "': este autotest solo corre en cdda_test" );
        }
    }
    const std::string actor = "chartest-" + token;
    std::vector<std::string> audit_expect;
    ct_ok( step, "conectado como cdda_engine (no superusuario) a cdda_test; 4 cuentas + 1 baneada y "
           "el mundo recibidos" );

    // ---------------------------------------------------------------- 1
    step = 1;
    watchdog.arm( step, 30 );
    const std::string data1 = "{\"name\":\"Chartest Uno\",\"skills\":{\"melee\":3},"
                              "\"note\":\"\xc3\xb1" "and\xc3\xba\",\"n\":[1,2.5,-3]}";
    stored_character c1;
    bool created = false;
    repo_result rr = create_character( *db, accs[0], world, "Chartest Uno", data1, 10, -20, 0, ct_sgv,
                                       c1, created );
    if( !rr.ok() || !created || !is_canonical_uuid( c1.id ) || c1.version != 0 ) {
        return ct_fail( step, "create_character: " + describe( rr ) + " created=" +
                        ( created ? "true" : "false" ) + " id='" + c1.id + "' version=" +
                        std::to_string( c1.version ) );
    }
    stored_character a1;
    rr = alive_character( *db, accs[0], world, a1 );
    if( !rr.ok() ) {
        return ct_fail( step, "alive_character tras crear: " + describe( rr ) );
    }
    if( a1.id != c1.id || a1.name != "Chartest Uno" || a1.status != "alive" || a1.version != 0 ||
        a1.savegame_version != std::optional<int>( ct_sgv ) || !a1.pos_known || a1.x != 10 ||
        a1.y != -20 || a1.z != 0 ) {
        return ct_fail( step, "alive_character no coincide: id=" + a1.id + " name=" + a1.name +
                        " status=" + a1.status + " version=" + std::to_string( a1.version ) +
                        " sgv=" + ( a1.savegame_version ? std::to_string( *a1.savegame_version ) : "NULL" ) +
                        " pos=" + std::to_string( a1.x ) + "," + std::to_string( a1.y ) + "," +
                        std::to_string( a1.z ) );
    }
    if( !data_is( *db, c1.id, data1 ) || !data_is( *db, c1.id, a1.data ) ) {
        return ct_fail( step, "data releída no es semánticamente igual a la escrita: " + a1.data );
    }
    {
        const ct_row w = read_row( *db, c1.id );
        if( w.saved_at.empty() || w.account_id != accs[0] ) {
            return ct_fail( step, "saved_at vacío o cuenta errónea: " + row_text( w ) );
        }
    }
    stored_character none;
    rr = alive_character( *db, accs[3], world, none );
    if( rr.status != repo_status::not_found ) {
        return ct_fail( step, "alive_character de una cuenta sin personaje debía dar not_found: " +
                        describe( rr ) );
    }
    ct_ok( step, "create_character -> id " + c1.id + " version 0 created=true; alive_character igual "
           "(nombre, data semántica con UTF-8, pos 10,-20,0, savegame_version 39, status alive); otra cuenta "
           "-> not_found" );

    // ---------------------------------------------------------------- 2
    step = 2;
    watchdog.arm( step, 120 );
    {
        std::unique_ptr<server_db> dba = server_db::connect( url, err );
        std::unique_ptr<server_db> dbb = dba ? server_db::connect( url, err ) : nullptr;
        if( !dba || !dbb ) {
            return ct_fail( step, "conexiones de los dos hilos: " + err );
        }
        int prev_total = count_chars( *db, accs[1], world ).second;
        if( prev_total < 0 ) {
            return ct_fail( step, "recuento inicial de personajes de la cuenta de la carrera" );
        }
        for( int round = 1; round <= 20; ++round ) {
            std::atomic<int> ready{ 0 };
            std::atomic<bool> go{ false };
            repo_result res[2];
            stored_character out[2];
            bool made[2] = { false, false };
            const std::string data = "{\"race\":" + std::to_string( round ) + "}";
            const auto racer = [&]( int k, server_db * mine ) {
                ready.fetch_add( 1 );
                while( !go.load() ) {
                    std::this_thread::yield();
                }
                res[k] = create_character( *mine, accs[1], world, "Chartest Carrera", data, 1, 2, 0, ct_sgv,
                                           out[k], made[k] );
            };
            std::thread ta( racer, 0, dba.get() );
            std::thread tb( racer, 1, dbb.get() );
            const long long until = ct_now_ms() + 10000;
            while( ready.load() < 2 && ct_now_ms() < until ) {
                std::this_thread::yield();
            }
            go.store( true );
            ta.join();
            tb.join();
            const std::pair<int, int> cnt = count_chars( *db, accs[1], world );
            const std::string what = "ronda " + std::to_string( round ) + ": A=" + describe( res[0] ) +
                                     " id=" + out[0].id + " created=" + ( made[0] ? "t" : "f" ) + "; B=" +
                                     describe( res[1] ) + " id=" + out[1].id + " created=" +
                                     ( made[1] ? "t" : "f" ) + "; vivos=" + std::to_string( cnt.first ) +
                                     " total=" + std::to_string( cnt.second );
            if( !res[0].ok() || !res[1].ok() ) {
                return ct_fail( step, "un llamador de la carrera falló: " + what );
            }
            if( out[0].id != out[1].id || !is_canonical_uuid( out[0].id ) ) {
                return ct_fail( step, "los dos llamadores recibieron ids distintos: " + what );
            }
            if( made[0] == made[1] ) {
                return ct_fail( step, "debía haber exactamente un created=true: " + what );
            }
            if( cnt.first != 1 || cnt.second != prev_total + 1 ) {
                return ct_fail( step, "debía haber exactamente una fila nueva y un vivo: " + what );
            }
            prev_total = cnt.second;
            int nv = 0;
            rr = mark_dead( *db, out[0].id, out[0].version, "chartest carrera", nv );
            if( !rr.ok() ) {
                return ct_fail( step, "mark_dead para liberar la cuenta: " + describe( rr ) + " (" + what + ")" );
            }
        }
    }
    ct_ok( step, "20 rondas de create_character simultáneo (dos hilos, cada uno con su server_db, misma "
           "cuenta y mundo): cada ronda una sola fila nueva y un solo vivo, ambos llamadores con el mismo id, "
           "exactamente un created=true (el perdedor relee el existente tras 23505 "
           "characters_one_alive_uidx); la cuenta se reutiliza marcando muerto el personaje de cada ronda" );

    // ---------------------------------------------------------------- 3
    step = 3;
    watchdog.arm( step, 30 );
    {
        const ct_row before = read_row( *db, c1.id );
        const std::string data2 = "{\"name\":\"Chartest Uno\",\"hp\":77,\"inv\":[\"a\",\"b\"]}";
        int nv = -1;
        rr = save_character( *db, c1.id, 0, data2, 11, -21, 1, ct_sgv2, nv );
        const ct_row after = read_row( *db, c1.id );
        if( !rr.ok() || nv != 1 ) {
            return ct_fail( step, "save_character con la versión correcta: " + describe( rr ) +
                            " new_version=" + std::to_string( nv ) );
        }
        if( after.version != 1 || after.pos != "11,-21,1" || after.sgv != "40" ||
            !data_is( *db, c1.id, data2 ) || after.saved_at.empty() || after.saved_at == before.saved_at ) {
            return ct_fail( step, "la fila no refleja el guardado: " + row_text( after ) + " saved_at antes=" +
                            before.saved_at + " después=" + after.saved_at );
        }
        const std::string data3 = "{\"stale\":true}";
        nv = -1;
        rr = save_character( *db, c1.id, 0, data3, 99, 99, 9, ct_sgv, nv );
        const ct_row stale = read_row( *db, c1.id );
        if( rr.status != repo_status::conflict ) {
            return ct_fail( step, "guardar con versión VIEJA debía dar conflict: " + describe( rr ) +
                            "; fila: " + row_text( stale ) );
        }
        if( stale.version != 1 || stale.pos != "11,-21,1" || stale.sgv != "40" ||
            !data_is( *db, c1.id, data2 ) || stale.saved_at != after.saved_at ) {
            return ct_fail( step, "el guardado con versión vieja cambió la fila: " + row_text( stale ) );
        }
        rr = save_character( *db, random_uuid(), 0, data3, 0, 0, 0, ct_sgv, nv );
        if( rr.status != repo_status::conflict ) {
            return ct_fail( step, "guardar un id inexistente debía dar conflict: " + describe( rr ) );
        }
        rr = save_character( *db, "NOT-A-UUID", 0, data3, 0, 0, 0, ct_sgv, nv );
        if( rr.status != repo_status::permanent_error ) {
            return ct_fail( step, "un id no canónico debía dar permanent_error: " + describe( rr ) );
        }
        // A dead character: the save uses its CURRENT version, so only the
        // status='alive' guard can refuse it.
        stored_character cd;
        rr = create_character( *db, accs[2], world, "Chartest Muerto", "{\"dead\":0}", 5, 5, 0, ct_sgv, cd,
                               created );
        if( !rr.ok() || !created ) {
            return ct_fail( step, "crear el personaje que va a morir: " + describe( rr ) );
        }
        rr = mark_dead( *db, cd.id, cd.version, "chartest", nv );
        if( !rr.ok() || nv != cd.version + 1 ) {
            return ct_fail( step, "mark_dead del personaje de control: " + describe( rr ) );
        }
        rr = save_character( *db, cd.id, nv, "{\"dead\":1}", 6, 6, 0, ct_sgv, nv );
        const ct_row dead = read_row( *db, cd.id );
        if( rr.status != repo_status::conflict ) {
            return ct_fail( step, "guardar un personaje MUERTO (con su versión actual) debía dar conflict: " +
                            describe( rr ) + "; fila: " + row_text( dead ) );
        }
        if( dead.status != "dead" || dead.version != 1 || !data_is( *db, cd.id, "{\"dead\":0}" ) ||
            dead.pos != "5,5,0" ) {
            return ct_fail( step, "el guardado tardío cambió al muerto: " + row_text( dead ) );
        }
    }
    ct_ok( step, "versión correcta -> version 1, saved_at nuevo, data/pos/savegame_version 40 escritos; versión "
           "vieja -> conflict y fila intacta; id inexistente -> conflict; id no canónico -> permanent_error; "
           "guardado tardío de un personaje muerto con su versión actual -> conflict y fila intacta" );

    // ---------------------------------------------------------------- 4
    step = 4;
    watchdog.arm( step, 30 );
    std::string c1b_id;
    {
        const std::string data2 = "{\"name\":\"Chartest Uno\",\"hp\":77,\"inv\":[\"a\",\"b\"]}";
        int nv = -1;
        rr = mark_dead( *db, c1.id, 0, "stale", nv );
        if( rr.status != repo_status::conflict || read_row( *db, c1.id ).status != "alive" ) {
            return ct_fail( step, "mark_dead con versión vieja debía dar conflict y dejarlo vivo: " +
                            describe( rr ) );
        }
        rr = mark_dead( *db, c1.id, 1, "zombie\nbite\x01", nv );
        if( !rr.ok() || nv != 2 ) {
            return ct_fail( step, "mark_dead con la versión correcta: " + describe( rr ) + " new_version=" +
                            std::to_string( nv ) );
        }
        stored_character gone;
        rr = alive_character( *db, accs[0], world, gone );
        if( rr.status != repo_status::not_found ) {
            return ct_fail( step, "alive_character tras morir debía dar not_found: " + describe( rr ) +
                            " id=" + gone.id );
        }
        const ct_row dead = read_row( *db, c1.id );
        if( dead.status != "dead" || dead.version != 2 || !dead.died || dead.death_cause != "zombie bite " ||
            !data_is( *db, c1.id, data2 ) || dead.pos != "11,-21,1" ) {
            return ct_fail( step, "la fila muerta no es la esperada (causa saneada 'zombie bite '): " +
                            row_text( dead ) + " causa='" + dead.death_cause + "'" );
        }
        rr = mark_dead( *db, c1.id, 2, "again", nv );
        if( rr.status != repo_status::conflict ) {
            return ct_fail( step, "marcar muerto dos veces debía dar conflict: " + describe( rr ) );
        }
        stored_character c1b;
        rr = create_character( *db, accs[0], world, "Chartest Dos", "{\"second\":true}", 0, 0, 0, ct_sgv, c1b,
                               created );
        if( !rr.ok() || !created || c1b.id == c1.id || c1b.version != 0 ) {
            return ct_fail( step, "crear otro personaje tras morir: " + describe( rr ) + " id=" + c1b.id +
                            " created=" + ( created ? "t" : "f" ) );
        }
        stored_character again;
        rr = alive_character( *db, accs[0], world, again );
        if( !rr.ok() || again.id != c1b.id ) {
            return ct_fail( step, "alive_character debía devolver el nuevo: " + describe( rr ) );
        }
        c1b_id = c1b.id;
    }
    ct_ok( step, "mark_dead con versión vieja -> conflict; con la correcta -> status dead, died_at y "
           "death_cause (saneada) puestos, data intacta, version 2; alive_character -> not_found; segundo "
           "mark_dead -> conflict; se crea un personaje NUEVO (otro id) para la misma cuenta y mundo" );

    // ---------------------------------------------------------------- 5
    step = 5;
    watchdog.arm( step, 30 );
    {
        std::string e;
        const account_state s_ok = check_account( *db, accs[0], e );
        const account_state s_ban = check_account( *db, banned, e );
        const account_state s_missing = check_account( *db, random_uuid(), e );
        const account_state s_bad = check_account( *db, "ABC", e );
        if( s_ok != account_state::ok || s_ban != account_state::banned ||
            s_missing != account_state::missing || s_bad != account_state::missing ) {
            return ct_fail( step, std::string( "check_account: normal=" ) + account_state_name( s_ok ) +
                            " baneada=" + account_state_name( s_ban ) + " inexistente=" +
                            account_state_name( s_missing ) + " no-uuid=" + account_state_name( s_bad ) );
        }
        std::string wid;
        if( !world_id_by_slug( *db, "valle-muerto", wid, e ) || wid != world ) {
            return ct_fail( step, "world_id_by_slug(valle-muerto): '" + wid + "' " + e );
        }
        if( world_id_by_slug( *db, "no-existe-" + token, wid, e ) ||
            world_id_by_slug( *db, "Bad_Slug", wid, e ) ) {
            return ct_fail( step, "world_id_by_slug debía fallar con un slug inexistente o inválido" );
        }
    }
    ct_ok( step, "check_account: normal -> ok, baneada -> banned, uuid aleatorio -> missing, 'ABC' -> missing; "
           "world_id_by_slug(valle-muerto) = CHARTEST_WORLD_ID, inexistente/inválido -> false (unavailable: "
           "paso 8)" );

    // ---------------------------------------------------------------- 6
    step = 6;
    watchdog.arm( step, 60 );
    stored_character c2;
    stored_character c3;
    {
        rr = create_character( *db, accs[2], world, "Chartest Tres", "{\"c2\":0}", 3, 3, 0, ct_sgv, c2,
                               created );
        if( !rr.ok() || !created ) {
            return ct_fail( step, "crear c2: " + describe( rr ) );
        }
        const std::string bad = "{\"t\":\"a\\u0000b\"}";
        rr = create_character( *db, accs[3], world, "Chartest Cuatro", "{\"c3\":0}", 7, 7, 0, ct_sgv, c3,
                               created );
        if( !rr.ok() || !created ) {
            return ct_fail( step, "crear c3: " + describe( rr ) );
        }

        // (a) Through the writer FIRST (if class 22 were retried, the queue
        // would get stuck here and the step fails by its bounded wait): the
        // bad job is dropped with an event; the next jobs still run.
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w6-" + token;
        o.log = []( const std::string & line ) {
            ct_line( "(log del escritor) " + line );
        };
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( c2.id, 0 );
        w.register_character( c3.id, 0 );
        const bool q1 = w.enqueue_save( c2.id, bad, 4, 4, 0, ct_sgv );
        const bool q2 = w.enqueue_save( c3.id, "{\"c3\":1}", 8, 8, 0, ct_sgv );
        const bool q3 = w.enqueue_audit( world, actor, "chartest.s6.after", "{\"step\":6}" );
        if( !q1 || !q2 || !q3 ) {
            w.stop( false, 0 );
            return ct_fail( step, "el escritor rechazó un encolado" );
        }
        const bool idle = wait_idle( w, 15000 );
        const db_writer_stats st = w.stats();
        const std::vector<db_event> ev = w.poll_events();
        if( !idle ) {
            w.stop( false, 0 );
            return ct_fail( step, "TIMEOUT (15 s): la cola del escritor no avanzó tras el trabajo con error "
                            "permanente (¿atascada reintentando?): " + stats_text( st ) + " eventos: " +
                            events_text( ev ) );
        }
        bool perm_event = false;
        for( const db_event &e : ev ) {
            perm_event = perm_event || ( e.kind == db_event_kind::permanent_failure && e.character_id == c2.id &&
                                         e.sqlstate == "22P05" && e.job == "save" );
        }
        if( !perm_event || st.permanent_failures != 1 || st.completed != 2 || ev.size() != 1 ) {
            w.stop( false, 0 );
            return ct_fail( step, "se esperaba 1 evento permanent_failure (save c2 22P05) y 2 trabajos "
                            "completados: " + stats_text( st ) + " eventos: " + events_text( ev ) );
        }
        if( read_row( *db, c3.id ).version != 1 || !data_is( *db, c3.id, "{\"c3\":1}" ) ||
            read_row( *db, c2.id ).version != 0 || !data_is( *db, c2.id, "{\"c2\":0}" ) ||
            w.expected_version( c2.id ) != std::optional<int>( 0 ) ||
            w.expected_version( c3.id ) != std::optional<int>( 1 ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "filas tras el escritor: c2 " + row_text( read_row( *db, c2.id ) ) + " | c3 " +
                            row_text( read_row( *db, c3.id ) ) );
        }
        // The character is not blocked by a permanent failure.
        w.enqueue_save( c2.id, "{\"c2\":1}", 4, 4, 0, ct_sgv );
        const db_writer_stop_result sr = w.stop( true, 5000 );
        if( sr.lost != 0 || read_row( *db, c2.id ).version != 1 || !data_is( *db, c2.id, "{\"c2\":1}" ) ) {
            return ct_fail( step, "tras el fallo permanente c2 debía poder guardarse: lost=" +
                            std::to_string( sr.lost ) + " " + row_text( read_row( *db, c2.id ) ) );
        }
        audit_expect.emplace_back( "chartest.s6.after" );

        // (b) The repository directly.
        int nv = -1;
        rr = save_character( *db, c2.id, 1, bad, 4, 4, 0, ct_sgv, nv );
        if( rr.status != repo_status::permanent_error || rr.sqlstate != "22P05" ) {
            return ct_fail( step, "data con \\u0000 debía dar permanent_error 22P05: " + describe( rr ) );
        }
        db_result fake;
        fake.sqlstate = rr.sqlstate;
        if( classify( fake ) != error_class::permanent ) {
            return ct_fail( step, "classify(22P05) no es permanent" );
        }
        if( read_row( *db, c2.id ).version != 1 || !data_is( *db, c2.id, "{\"c2\":1}" ) ) {
            return ct_fail( step, "el guardado rechazado cambió la fila: " + row_text( read_row( *db, c2.id ) ) );
        }
        std::string nul_data = "{\"t\":\"a";
        nul_data += '\0';
        nul_data += "b\"}";
        rr = save_character( *db, c2.id, 1, nul_data, 4, 4, 0, ct_sgv, nv );
        if( rr.status != repo_status::permanent_error || !rr.sqlstate.empty() ) {
            return ct_fail( step, "un byte NUL crudo debía rechazarse antes de enviar (permanent_error sin "
                            "SQLSTATE): " + describe( rr ) );
        }
        rr = save_character( *db, c2.id, 1, "{\"c2\":2}", 4, 4, 0, ct_sgv, nv );
        if( !rr.ok() || nv != 2 ) {
            return ct_fail( step, "control positivo: el guardado válido de c2 falló: " + describe( rr ) );
        }
    }
    ct_ok( step, "escritor: el save con \\u0000 se descarta con un evento permanent_failure (22P05) y los "
           "siguientes (save de c3, auditoría, otro save de c2) se escriben; repositorio: save con \\u0000 -> "
           "permanent_error 22P05 (permanente) y fila intacta; NUL crudo -> rechazado antes de enviar; control "
           "positivo -> version 2" );

    // ---------------------------------------------------------------- 7
    step = 7;
    watchdog.arm( step, 30 );
    long long t0 = -1;
    {
        db_result r = db->query( "insert into characters (account_id, world_id, name, status) "
                                 "values ($1::uuid, $2::uuid, 'chartest-x', 'alive')", { accs[3], world } );
        if( r.ok || r.sqlstate != "42501" ) {
            return ct_fail( step, "un INSERT que nombra status debía dar 42501 (control de los permisos por "
                            "columna): " + describe( r ) );
        }
        r = db->query( "update characters set name = 'x' where id = $1::uuid", { c3.id } );
        if( r.ok || r.sqlstate != "42501" ) {
            return ct_fail( step, "un UPDATE de name debía dar 42501: " + describe( r ) );
        }
        r = db->query( "select count(*) from audit_log" );
        if( r.ok || r.sqlstate != "42501" ) {
            return ct_fail( step, "leer audit_log debía dar 42501 (el envoltorio verifica las filas): " +
                            describe( r ) );
        }
        t0 = read_clock( *db, world );
        if( t0 < 0 ) {
            return ct_fail( step, "no se pudo leer world_clock del mundo" );
        }
        bool applied = false;
        rr = update_clock( *db, world, t0 + 1000, applied );
        if( !rr.ok() || !applied || read_clock( *db, world ) != t0 + 1000 ) {
            return ct_fail( step, "update_clock hacia delante: " + describe( rr ) + " applied=" +
                            ( applied ? "t" : "f" ) + " turno=" + std::to_string( read_clock( *db, world ) ) );
        }
        rr = update_clock( *db, world, t0 + 500, applied );
        if( !rr.ok() || applied || read_clock( *db, world ) != t0 + 1000 ) {
            return ct_fail( step, "update_clock hacia atrás debía ser ok/applied=false sin mover el reloj: " +
                            describe( rr ) + " applied=" + ( applied ? "t" : "f" ) + " turno=" +
                            std::to_string( read_clock( *db, world ) ) );
        }
        rr = update_clock( *db, world, t0 + 1000, applied );
        if( !rr.ok() || !applied ) {
            return ct_fail( step, "update_clock con el mismo turno: " + describe( rr ) );
        }
        rr = update_clock( *db, random_uuid(), 5, applied );
        if( rr.status != repo_status::permanent_error ) {
            return ct_fail( step, "update_clock de un mundo sin fila de reloj debía dar permanent_error: " +
                            describe( rr ) );
        }
        rr = update_clock( *db, world, -1, applied );
        if( rr.status != repo_status::permanent_error ) {
            return ct_fail( step, "update_clock con turno negativo debía dar permanent_error: " + describe( rr ) );
        }
        rr = append_audit( *db, world, actor, "chartest.s7", "{\"step\":7,\"txt\":\"o'k\"}" );
        if( !rr.ok() ) {
            return ct_fail( step, "append_audit: " + describe( rr ) );
        }
        audit_expect.emplace_back( "chartest.s7" );
        rr = append_audit( *db, world, actor, "Bad Event", "{}" );
        if( rr.status != repo_status::permanent_error ) {
            return ct_fail( step, "append_audit con event_type inválido debía dar permanent_error: " +
                            describe( rr ) );
        }
        rr = append_audit( *db, world, actor, "chartest.bad-json", "not json" );
        if( rr.status != repo_status::permanent_error || rr.sqlstate != "22P02" ) {
            return ct_fail( step, "append_audit con payload no JSON debía dar permanent_error 22P02: " +
                            describe( rr ) );
        }
    }
    ct_ok( step, "permisos reales: create_character (solo las 9 columnas) sin 42501 y un INSERT que nombra "
           "status -> 42501; UPDATE de name -> 42501; update_clock (UPDATE simple) avanza " +
           std::to_string( t0 ) + " -> " + std::to_string( t0 + 1000 ) +
           ", hacia atrás no retrocede (applied=false), mundo sin fila -> permanent_error; append_audit ok "
           "(la fila la verifica el envoltorio: audit_log no es legible, 42501), event_type inválido y "
           "payload no JSON (22P02) -> permanent_error" );

    // ---------------------------------------------------------------- 8
    step = 8;
    watchdog.arm( step, 90 );
    {
        const std::string closed = conninfo_with_host_port( url, "127.0.0.1", "1" );
        if( closed.empty() ) {
            return ct_fail( step, "no se pudo derivar la cadena del puerto cerrado" );
        }
        ct_log_sink sink;
        db_writer w;
        db_writer_options o;
        o.max_queue = 100;
        // Backoff of at least 1 s: right after the burst the worker is
        // connecting or sleeping, never holding a job, so the snapshot of the
        // queue below is stable on any OS (a refused connection is instant on
        // Linux, ~2 s on Windows).
        o.retry_min = std::chrono::milliseconds( 1000 );
        o.retry_max = std::chrono::milliseconds( 2000 );
        o.application_name = "chartest-w8-" + token;
        o.log = [&sink]( const std::string & line ) {
            sink.add( line );
        };
        long long ts = ct_now_ms();
        if( !w.start( closed, o, err ) ) {
            return ct_fail( step, "db_writer::start (puerto cerrado): " + err );
        }
        const long long start_ms = ct_now_ms() - ts;
        const std::string ids[3] = { c1b_id, c2.id, c3.id };
        for( const std::string &id : ids ) {
            w.register_character( id, 100 );
        }
        std::string newest[3];
        ts = ct_now_ms();
        long long slowest_us = 0;
        for( int k = 1; k <= 2000; ++k ) {
            const int c = k % 3;
            newest[c] = "{\"seq\":" + std::to_string( k ) + "}";
            const auto e0 = std::chrono::steady_clock::now();
            w.enqueue_save( ids[c], newest[c], k, k, 0, ct_sgv );
            slowest_us = std::max<long long>( slowest_us, std::chrono::duration_cast<std::chrono::microseconds>(
                                                  std::chrono::steady_clock::now() - e0 ).count() );
        }
        for( int k = 1; k <= 500; ++k ) {
            w.enqueue_audit( world, actor, "chartest.s8.lost", "{\"k\":" + std::to_string( k ) + "}" );
        }
        const long long enqueue_ms = ct_now_ms() - ts;
        const std::vector<db_job_view> pend = w.pending();
        db_writer_stats st = w.stats();
        int saves[3] = { 0, 0, 0 };
        bool newest_ok = true;
        int audits = 0;
        // The audits left must be EXACTLY the newest ones, in order: the
        // oldest were dropped, never an incoming one.
        bool audits_newest = true;
        for( const db_job_view &v : pend ) {
            if( v.job == "audit" ) {
                ++audits;
                const int want_k = 500 - static_cast<int>( o.max_queue ) + 3 + audits;
                audits_newest = audits_newest && v.data == "{\"k\":" + std::to_string( want_k ) + "}";
            }
            for( int c = 0; c < 3; ++c ) {
                if( v.job == "save" && v.key == ids[c] ) {
                    ++saves[c];
                    newest_ok = newest_ok && v.data == newest[c];
                }
            }
        }
        const std::string snap = "cola=" + std::to_string( pend.size() ) + " saves=" + std::to_string( saves[0] ) +
                                 "/" + std::to_string( saves[1] ) + "/" + std::to_string( saves[2] ) + " audits=" +
                                 std::to_string( audits ) + " " + stats_text( st );
        if( pend.size() > o.max_queue || st.queued > o.max_queue ) {
            w.stop( false, 0 );
            return ct_fail( step, "la cola supera max_queue=100: " + snap );
        }
        if( saves[0] != 1 || saves[1] != 1 || saves[2] != 1 || !newest_ok ) {
            w.stop( false, 0 );
            return ct_fail( step, "debía quedar SOLO el save más nuevo de cada personaje: " + snap );
        }
        if( st.dropped_overflow < 400 || audits + 3 + static_cast<int>( st.dropped_overflow ) < 500 ) {
            w.stop( false, 0 );
            return ct_fail( step, "el desbordamiento no se contó (se esperaban >= 400 auditorías descartadas): " +
                            snap );
        }
        if( audits != 97 || !audits_newest ) {
            w.stop( false, 0 );
            return ct_fail( step, "las auditorías en cola debían ser EXACTAMENTE las 97 más recientes "
                            "({\"k\":404}..{\"k\":500}, en orden: se descarta la más antigua, nunca la entrante): " +
                            snap );
        }
        if( w.forget_character( ids[0] ) || !w.expected_version( ids[0] ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "forget_character debía negarse con un trabajo pendiente del personaje" );
        }
        if( start_ms > 500 || enqueue_ms > 2000 || slowest_us > 200000 ) {
            w.stop( false, 0 );
            return ct_fail( step, "start/encolar bloquean: start=" + std::to_string( start_ms ) + " ms, 2500 "
                            "encolados=" + std::to_string( enqueue_ms ) + " ms, el más lento=" +
                            std::to_string( slowest_us ) + " us" );
        }
        // ~12 s with the database unreachable: at most 2 warning lines.
        const long long watch0 = ct_now_ms();
        while( ct_now_ms() - watch0 < 12000 ) {
            ct_sleep_ms( 100 );
        }
        st = w.stats();
        const std::vector<std::string> lines = sink.lines();
        if( lines.empty() || lines.size() > 2 || st.retries < 3 || st.connected ) {
            w.stop( false, 0 );
            std::string all;
            for( const std::string &l : lines ) {
                all += " | " + l;
            }
            return ct_fail( step, "aviso limitado: " + std::to_string( lines.size() ) + " líneas en 12 s "
                            "(se esperaban 1-2) con " + std::to_string( st.retries ) + " fallos transitorios (>= 3)" +
                            all );
        }
        // check_account with the database unreachable -> unavailable.
        std::unique_ptr<server_db> victim = server_db::connect( url, err );
        if( !victim ) {
            w.stop( false, 0 );
            return ct_fail( step, "conexión víctima: " + err );
        }
        victim->set_reconnect_interval( std::chrono::milliseconds( 60000 ) );
        const auto kill_victim = [&]() {
            const db_result kr = db->query( "select pg_terminate_backend($1::int)::text",
            { std::to_string( victim->backend_pid() ) } );
            ct_sleep_ms( 300 );
            return kr.ok && kr.value( 0, 0 ) == "true";
        };
        // (a) backend killed: the query fails -> unavailable (fail closed);
        // (b) the next call reconnects (first attempt is never throttled)
        //     -> ok; (c) killed again -> unavailable; (d) at once again: the
        //     reconnection is deferred (60 s interval) -> unavailable fast.
        std::string e1;
        std::string e2;
        std::string e3;
        std::string e4;
        const bool k1 = kill_victim();
        const account_state u1 = check_account( *victim, accs[0], e1 );
        const account_state u2 = check_account( *victim, accs[0], e2 );
        const bool k2 = kill_victim();
        const account_state u3 = check_account( *victim, accs[0], e3 );
        const long long u0 = ct_now_ms();
        const account_state u4 = check_account( *victim, accs[0], e4 );
        const long long u_ms = ct_now_ms() - u0;
        std::string wid;
        std::string e5;
        const bool wid_ok = world_id_by_slug( *victim, "valle-muerto", wid, e5 );
        if( !k1 || !k2 || u1 != account_state::unavailable || u2 != account_state::ok ||
            u3 != account_state::unavailable || u4 != account_state::unavailable || u_ms > 1000 ||
            e4.find( "aplazada" ) == std::string::npos || wid_ok ) {
            w.stop( false, 0 );
            return ct_fail( step, std::string( "check_account con el backend caído: terminado=" ) +
                            ( k1 && k2 ? "t" : "f" ) + " (a) " + account_state_name( u1 ) + " (" + e1 + "), (b) " +
                            account_state_name( u2 ) + " (" + e2 + "), (c) " + account_state_name( u3 ) + " (" + e3 +
                            "), (d) " + account_state_name( u4 ) + " en " + std::to_string( u_ms ) + " ms (" + e4 +
                            "); world_id_by_slug=" + ( wid_ok ? "t" : "f" ) + " (" + e5 + ")" );
        }
        const size_t queued_before = w.stats().queued;
        const db_writer_stop_result s1 = w.stop( false, 0 );
        if( s1.elapsed_ms > 4000 || s1.lost < 3 || s1.lost > queued_before + 1 ) {
            return ct_fail( step, "stop(false) con la base caída: " + std::to_string( s1.elapsed_ms ) +
                            " ms (< 4000), perdidos=" + std::to_string( s1.lost ) + " (cola " +
                            std::to_string( queued_before ) + ")" );
        }
        // stop(true, 2000) with the database down returns after ~the timeout.
        db_writer w2;
        db_writer_options o2 = o;
        o2.application_name = "chartest-w8b-" + token;
        if( !w2.start( closed, o2, err ) ) {
            return ct_fail( step, "segundo escritor: " + err );
        }
        w2.register_character( c3.id, 100 );
        for( int k = 0; k < 5; ++k ) {
            w2.enqueue_save( c3.id, "{\"k\":" + std::to_string( k ) + "}", 0, 0, 0, ct_sgv );
        }
        for( int k = 0; k < 3; ++k ) {
            w2.enqueue_audit( world, actor, "chartest.s8.lost2", "{}" );
        }
        const db_writer_stop_result s2 = w2.stop( true, 2000 );
        if( s2.elapsed_ms < 1800 || s2.elapsed_ms > 6000 || s2.lost != 4 ) {
            return ct_fail( step, "stop(true, 2000) con la base caída: " + std::to_string( s2.elapsed_ms ) +
                            " ms (1800-6000), perdidos=" + std::to_string( s2.lost ) + " (se esperaban 4: 1 save "
                            "fusionado + 3 auditorías)" );
        }
        ct_ok( step, "puerto cerrado 127.0.0.1:1: start " + std::to_string( start_ms ) + " ms, 2000 saves (3 "
               "personajes) + 500 auditorías encolados en " + std::to_string( enqueue_ms ) + " ms (el más lento " +
               std::to_string( slowest_us ) + " us); " + snap + "; " + std::to_string( lines.size() ) +
               " línea(s) de aviso en 12 s con " + std::to_string( st.retries ) + " fallos transitorios (\"" +
               lines.front() + "\"); check_account con el backend terminado -> unavailable, reconecta -> ok, "
               "terminado otra vez -> unavailable y de inmediato unavailable en " + std::to_string( u_ms ) +
               " ms (reconexión aplazada); stop(false) en " +
               std::to_string( s1.elapsed_ms ) + " ms, perdidos " + std::to_string( s1.lost ) +
               "; stop(true, 2000) en " + std::to_string( s2.elapsed_ms ) + " ms, perdidos " +
               std::to_string( s2.lost ) );
    }

    // ---------------------------------------------------------------- 9
    step = 9;
    watchdog.arm( step, 90 );
    {
        stored_character k0;
        stored_character k2;
        stored_character k3;
        if( !alive_character( *db, accs[0], world, k0 ).ok() || !alive_character( *db, accs[2], world, k2 ).ok() ||
            !alive_character( *db, accs[3], world, k3 ).ok() ) {
            return ct_fail( step, "no se pudieron leer los tres personajes vivos" );
        }
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w9-" + token;
        o.log = []( const std::string & line ) {
            ct_line( "(log del escritor) " + line );
        };
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( k0.id, k0.version );
        w.register_character( k2.id, k2.version );
        w.register_character( k3.id, k3.version );
        // The worker connects as soon as it starts (and sets its
        // application_name); wait for that session.
        long long until = ct_now_ms() + 15000;
        while( w.stats().backend_pid == 0 && ct_now_ms() < until ) {
            ct_sleep_ms( 50 );
        }
        const int pid1 = w.stats().backend_pid;
        std::string seen_pid;
        until = ct_now_ms() + 5000;
        while( ct_now_ms() < until ) {
            const db_result r = db->query( "select pid::text from pg_stat_activity where application_name = $1 "
                                           "and usename = current_user", { o.application_name } );
            if( r.ok && r.rows.size() == 1 ) {
                seen_pid = r.value( 0, 0 );
                break;
            }
            ct_sleep_ms( 50 );
        }
        if( pid1 == 0 || seen_pid != std::to_string( pid1 ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "no se encontró el backend del escritor por application_name: pid del "
                            "escritor=" + std::to_string( pid1 ) + " pg_stat_activity='" + seen_pid + "'" );
        }
        const db_result kr = db->query( "select pg_terminate_backend($1::int)::text", { seen_pid } );
        if( !kr.ok || kr.value( 0, 0 ) != "true" ) {
            w.stop( false, 0 );
            return ct_fail( step, "pg_terminate_backend del escritor: " + describe( kr ) );
        }
        until = ct_now_ms() + 5000;
        bool gone = false;
        while( !gone && ct_now_ms() < until ) {
            const db_result r = db->query( "select count(*)::text from pg_stat_activity where pid = $1::int",
            { seen_pid } );
            gone = r.ok && r.value( 0, 0 ) == "0";
            if( !gone ) {
                ct_sleep_ms( 20 );
            }
        }
        if( !gone ) {
            w.stop( false, 0 );
            return ct_fail( step, "el backend terminado sigue en pg_stat_activity tras 5 s" );
        }
        const bool queued_all =
            w.enqueue_save( k0.id, "{\"s9\":1}", 90, 0, 0, ct_sgv ) &&
            w.enqueue_audit( world, actor, "chartest.s9.1", "{}" ) &&
            w.enqueue_save( k2.id, "{\"s9\":2}", 92, 0, 0, ct_sgv ) &&
            w.enqueue_audit( world, actor, "chartest.s9.2", "{}" ) &&
            w.enqueue_save( k3.id, "{\"s9\":3}", 93, 0, 0, ct_sgv ) &&
            w.enqueue_mark_dead( k3.id, "chartest s9 order" ) &&
            w.enqueue_clock( world, t0 + 2000 );
        if( !queued_all ) {
            w.stop( false, 0 );
            return ct_fail( step, "el escritor rechazó un encolado" );
        }
        const bool idle = wait_idle( w, 30000 );
        const db_writer_stats st = w.stats();
        const std::vector<db_event> ev = w.poll_events();
        if( !idle ) {
            w.stop( false, 0 );
            return ct_fail( step, "TIMEOUT (30 s) esperando a que el escritor se recupere: " + stats_text( st ) );
        }
        bool recovered = false;
        bool bad_event = false;
        for( const db_event &e : ev ) {
            recovered = recovered || e.kind == db_event_kind::recovered;
            bad_event = bad_event || e.kind != db_event_kind::recovered;
        }
        const ct_row r0 = read_row( *db, k0.id );
        const ct_row r2 = read_row( *db, k2.id );
        const ct_row r3 = read_row( *db, k3.id );
        const std::string rows = "k0 " + row_text( r0 ) + " | k2 " + row_text( r2 ) + " | k3 " + row_text( r3 );
        if( st.retries < 1 || !recovered || bad_event || st.completed != 7 || st.permanent_failures != 0 ||
            st.conflicts != 0 ) {
            w.stop( false, 0 );
            return ct_fail( step, "se esperaba >= 1 reintento, un evento recovered, 7 trabajos completados y "
                            "ningún conflicto/fallo permanente: " + stats_text( st ) + " eventos: " +
                            events_text( ev ) + " filas: " + rows );
        }
        if( r0.version != k0.version + 1 || !data_is( *db, k0.id, "{\"s9\":1}" ) || r0.pos != "90,0,0" ||
            r2.version != k2.version + 1 || !data_is( *db, k2.id, "{\"s9\":2}" ) ||
            r3.status != "dead" || r3.version != k3.version + 2 || !data_is( *db, k3.id, "{\"s9\":3}" ) ||
            r3.death_cause != "chartest s9 order" || read_clock( *db, world ) != t0 + 2000 ) {
            w.stop( false, 0 );
            return ct_fail( step, "las escrituras no llegaron en orden, una sola vez cada una: " + rows +
                            " reloj=" + std::to_string( read_clock( *db, world ) ) );
        }
        const int pid2 = w.stats().backend_pid;
        const db_result r = db->query( "select pid::text from pg_stat_activity where application_name = $1 "
                                       "and usename = current_user", { o.application_name } );
        if( pid2 == 0 || pid2 == pid1 || !r.ok || r.rows.size() != 1 || r.value( 0, 0 ) != std::to_string( pid2 ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "tras reconectar el escritor debía tener otro backend con su application_name: "
                            "pid1=" + std::to_string( pid1 ) + " pid2=" + std::to_string( pid2 ) + " visto='" +
                            r.value( 0, 0 ) + "'" );
        }
        const db_writer_stop_result sr = w.stop( true, 5000 );
        if( sr.lost != 0 ) {
            return ct_fail( step, "stop(true) perdió " + std::to_string( sr.lost ) + " trabajos" );
        }
        audit_expect.emplace_back( "chartest.s9.1" );
        audit_expect.emplace_back( "chartest.s9.2" );
        ct_ok( step, "backend " + std::to_string( pid1 ) + " del escritor (application_name " +
               o.application_name + ") terminado desde otra conexión del mismo rol; 7 trabajos encolados al "
               "instante: " + std::to_string( st.retries ) + " reintento(s) con espera, evento recovered, "
               "reconexión (backend " + std::to_string( pid2 ) + "); cada save +1 versión exactamente una vez, "
               "save y luego mark_dead de k3 en ese orden (dead, version +2, data del save), reloj " +
               std::to_string( t0 + 2000 ) );
    }

    // ---------------------------------------------------------------- 10
    step = 10;
    watchdog.arm( step, 60 );
    {
        stored_character k0;
        stored_character k2;
        if( !alive_character( *db, accs[0], world, k0 ).ok() || !alive_character( *db, accs[2], world, k2 ).ok() ) {
            return ct_fail( step, "no se pudieron leer los personajes vivos" );
        }
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w10-" + token;
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( k0.id, k0.version );
        w.register_character( k2.id, k2.version );
        w.enqueue_save( k0.id, "{\"s10\":\"final0\"}", 100, 0, 0, ct_sgv2 );
        w.enqueue_save( k2.id, "{\"s10\":\"final2\"}", 102, 0, 0, ct_sgv2 );
        std::vector<std::string> ev10;
        for( int k = 1; k <= 50; ++k ) {
            ev10.push_back( "chartest.s10." + std::to_string( k ) );
            w.enqueue_audit( world, actor, ev10.back(), "{\"k\":" + std::to_string( k ) + "}" );
        }
        w.enqueue_clock( world, t0 + 3000 );
        const db_writer_stop_result sr = w.stop( true, 15000 );
        const db_writer_stats st = w.stats();
        const ct_row r0 = read_row( *db, k0.id );
        const ct_row r2 = read_row( *db, k2.id );
        if( sr.lost != 0 || st.completed != 53 || r0.version != k0.version + 1 ||
            !data_is( *db, k0.id, "{\"s10\":\"final0\"}" ) || r0.sgv != "40" || r2.version != k2.version + 1 ||
            !data_is( *db, k2.id, "{\"s10\":\"final2\"}" ) || read_clock( *db, world ) != t0 + 3000 ) {
            return ct_fail( step, "el apagado con vaciado no escribió todo: lost=" + std::to_string( sr.lost ) +
                            " " + stats_text( st ) + " k0 " + row_text( r0 ) + " | k2 " + row_text( r2 ) +
                            " reloj=" + std::to_string( read_clock( *db, world ) ) );
        }
        if( w.enqueue_save( k0.id, "{}", 0, 0, 0, ct_sgv ) ) {
            return ct_fail( step, "un escritor parado no debía aceptar trabajos" );
        }
        audit_expect.insert( audit_expect.end(), ev10.begin(), ev10.end() );
        ct_ok( step, "stop(true, 15000) con la base arriba en " + std::to_string( sr.elapsed_ms ) +
               " ms: 2 saves + 50 auditorías + reloj escritos (53 completados, 0 perdidos); tras parar no "
               "acepta trabajos" );
    }

    // ---------------------------------------------------------------- 11
    step = 11;
    watchdog.arm( step, 10 );
    {
        struct ccase {
            const char *sqlstate;
            bool ok;
            error_class want;
            bool unknown;
        };
        const ccase cases[] = {
            { "", false, error_class::transient, false },       // lost connection
            { "08006", false, error_class::transient, false },
            { "08001", false, error_class::transient, false },
            { "57014", false, error_class::transient, false },  // statement timeout
            { "57P01", false, error_class::transient, false },  // terminated backend
            { "53300", false, error_class::transient, false },
            { "40001", false, error_class::transient, false },
            { "40P01", false, error_class::transient, false },
            { "55P03", false, error_class::transient, false },
            { "58030", false, error_class::transient, false },
            { "25006", false, error_class::transient, false },  // read-only transaction (replica)
            { "25P02", false, error_class::permanent, true },
            { "22P05", false, error_class::permanent, false },
            { "22P02", false, error_class::permanent, false },
            { "22021", false, error_class::permanent, false },
            { "23505", false, error_class::permanent, false },  // non-race unique violation
            { "23503", false, error_class::permanent, false },
            { "23514", false, error_class::permanent, false },
            { "42501", false, error_class::permanent, false },
            { "42P01", false, error_class::permanent, false },
            { "XX000", false, error_class::permanent, true },
            { "0A000", false, error_class::permanent, true },
            { "P0001", false, error_class::permanent, true },
        };
        int n = 0;
        for( const ccase &c : cases ) {
            db_result r;
            r.ok = c.ok;
            r.sqlstate = c.sqlstate;
            bool unknown = false;
            const error_class got = classify( r, &unknown );
            if( got != c.want || unknown != c.unknown ) {
                return ct_fail( step, std::string( "classify('" ) + c.sqlstate + "') = " + error_class_name( got ) +
                                ( unknown ? " (desconocida)" : "" ) + ", se esperaba " + error_class_name( c.want ) +
                                ( c.unknown ? " (desconocida)" : "" ) );
            }
            ++n;
        }
        ct_ok( step, "classify: " + std::to_string( n ) + " casos (vacío/08/57/53/40/55/58/25006 -> transient; 22P05, "
               "22P02, 22021, 23505 fuera de la carrera, 23503, 23514, 42501, 42P01 -> permanent; XX000, 0A000, "
               "P0001, 25P02 -> permanent y marcadas como desconocidas)" );
    }

    // ---------------------------------------------------------------- 12
    step = 12;
    watchdog.arm( step, 60 );
    {
        stored_character k0;
        if( !alive_character( *db, accs[0], world, k0 ).ok() ) {
            return ct_fail( step, "no se pudo leer el personaje vivo" );
        }
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w12-" + token;
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( k0.id, k0.version );
        for( int k = 1; k <= 300; ++k ) {
            w.enqueue_save( k0.id, "{\"seq\":" + std::to_string( k ) + "}", k, 0, 0, ct_sgv );
        }
        const db_writer_stop_result sr = w.stop( true, 15000 );
        const db_writer_stats st = w.stats();
        const ct_row r0 = read_row( *db, k0.id );
        const int writes = r0.version - k0.version;
        if( sr.lost != 0 || !data_is( *db, k0.id, "{\"seq\":300}" ) || r0.pos != "300,0,0" || writes < 1 ||
            writes > 300 || st.completed + st.coalesced != 300 ||
            static_cast<int>( st.completed ) != writes ) {
            return ct_fail( step, "se perdió el ÚLTIMO save al apagar: lost=" + std::to_string( sr.lost ) + " " +
                            stats_text( st ) + " fila: " + row_text( r0 ) );
        }
        ct_ok( step, "300 saves seguidos del mismo personaje y stop(true): la fila tiene el último ({\"seq\":300}, "
               "pos 300,0,0) con " + std::to_string( writes ) + " escritura(s) y " + std::to_string( st.coalesced ) +
               " fusionados, 0 perdidos" );
    }

    // ---------------------------------------------------------------- 13
    // C1: an exception on the worker (injected in a job, and a log callback
    // that always throws) never ends the process; the writer goes on.
    step = 13;
    watchdog.arm( step, 60 );
    {
        stored_character k0;
        stored_character k2;
        if( !alive_character( *db, accs[0], world, k0 ).ok() || !alive_character( *db, accs[2], world, k2 ).ok() ) {
            return ct_fail( step, "no se pudieron leer los personajes vivos" );
        }
        std::atomic<int> log_calls{ 0 };
        std::atomic<int> throws_left{ 1 };
        const std::string boom_id = k2.id;
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w13-" + token;
        o.log = [&log_calls]( const std::string & ) {
            log_calls.fetch_add( 1 );
            throw std::runtime_error( "callback de log de prueba que lanza" );
        };
        o.fault_injector = [&throws_left, boom_id]( const std::string & job, const std::string & key ) {
            if( job == "save" && key == boom_id && throws_left.fetch_sub( 1 ) > 0 ) {
                return db_writer_fault::throw_exception;
            }
            return db_writer_fault::none;
        };
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( k0.id, k0.version );
        w.register_character( k2.id, k2.version );
        w.enqueue_save( k2.id, "{\"s13\":\"boom\"}", 0, 0, 0, ct_sgv );
        w.enqueue_save( k0.id, "{\"s13\":0}", 13, 0, 0, ct_sgv );
        w.enqueue_audit( world, actor, "chartest.s13.after", "{}" );
        const bool idle = wait_idle( w, 15000 );
        db_writer_stats st = w.stats();
        std::vector<db_event> ev = w.poll_events();
        int job_errors = 0;
        int log_errors = 0;
        for( const db_event &e : ev ) {
            if( e.kind == db_event_kind::worker_error && e.job == "save" && e.character_id == k2.id ) {
                ++job_errors;
            } else if( e.kind == db_event_kind::worker_error && e.job.empty() ) {
                ++log_errors;
            }
        }
        if( !idle || job_errors != 1 || log_errors < 1 || log_calls.load() < 1 || st.completed != 2 ||
            read_row( *db, k0.id ).version != k0.version + 1 || !data_is( *db, k0.id, "{\"s13\":0}" ) ||
            read_row( *db, k2.id ).version != k2.version ) {
            w.stop( false, 0 );
            return ct_fail( step, "tras la excepción el escritor debía seguir: idle=" + std::string( idle ? "t" : "f" ) +
                            " " + stats_text( st ) + " worker_errors=" + std::to_string( st.worker_errors ) +
                            " eventos: " + events_text( ev ) + " llamadas al log=" + std::to_string( log_calls.load() ) );
        }
        // The character of the dropped job can still be saved.
        w.enqueue_save( k2.id, "{\"s13\":2}", 0, 0, 0, ct_sgv );
        const db_writer_stop_result sr = w.stop( true, 10000 );
        st = w.stats();
        // The job dropped by the exception is counted apart (lost_worker_error);
        // lost / lost_on_stop only counts what was pending at the stop.
        if( sr.lost != 0 || st.lost_worker_error != 1 || read_row( *db, k2.id ).version != k2.version + 1 ||
            !data_is( *db, k2.id, "{\"s13\":2}" ) ) {
            return ct_fail( step, "el personaje del trabajo descartado debía poder guardarse (lost=0 al parar, "
                            "lost_worker_error=1): lost=" + std::to_string( sr.lost ) + " lost_worker_error=" +
                            std::to_string( st.lost_worker_error ) + " " + row_text( read_row( *db, k2.id ) ) );
        }
        audit_expect.emplace_back( "chartest.s13.after" );
        ct_ok( step, "excepción inyectada en el save de k2 -> evento worker_error (save k2), trabajo descartado; "
               "callback de log que SIEMPRE lanza (" + std::to_string( log_calls.load() ) + " llamadas) -> evento(s) "
               "worker_error del log; el proceso sigue y los trabajos siguientes (save k0, auditoría, otro save "
               "de k2) se escriben; worker_errors=" + std::to_string( st.worker_errors ) );
    }

    // ---------------------------------------------------------------- 14
    // I1: unknown outcome resolved by reading the row; a real conflict stays
    // a conflict; a mark_dead skipped after the conflict produces an event
    // and can be enqueued again after re-registering.
    step = 14;
    watchdog.arm( step, 90 );
    {
        stored_character k0;
        stored_character k2;
        if( !alive_character( *db, accs[0], world, k0 ).ok() || !alive_character( *db, accs[2], world, k2 ).ok() ) {
            return ct_fail( step, "no se pudieron leer los personajes vivos" );
        }
        std::mutex fm;
        std::string fault_key;
        db_writer_fault fault_kind = db_writer_fault::none;
        int fault_left = 0;
        const auto arm_fault = [&]( const std::string & key, db_writer_fault f ) {
            std::lock_guard<std::mutex> lk( fm );
            fault_key = key;
            fault_kind = f;
            fault_left = 1;
        };
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w14-" + token;
        o.retry_min = std::chrono::milliseconds( 1000 );
        o.retry_max = std::chrono::milliseconds( 2000 );
        o.log = []( const std::string & line ) {
            ct_line( "(log del escritor) " + line );
        };
        o.fault_injector = [&]( const std::string & job, const std::string & key ) {
            std::lock_guard<std::mutex> lk( fm );
            if( job == "save" && key == fault_key && fault_left > 0 ) {
                --fault_left;
                return fault_kind;
            }
            return db_writer_fault::none;
        };
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( k0.id, k0.version );
        w.register_character( k2.id, k2.version );
        const auto wait_retries = [&]( uint64_t n ) {
            const long long until = ct_now_ms() + 10000;
            while( w.stats().retries < n && ct_now_ms() < until ) {
                ct_sleep_ms( 10 );
            }
            return w.stats().retries >= n;
        };
        // (a) The UPDATE is applied but the reply is "lost" once.
        arm_fault( k0.id, db_writer_fault::transient_after );
        w.enqueue_save( k0.id, "{\"s14\":1}", 14, 0, 0, ct_sgv );
        bool idle = wait_idle( w, 15000 );
        db_writer_stats st = w.stats();
        std::vector<db_event> ev = w.poll_events();
        int conflicts = 0;
        for( const db_event &e : ev ) {
            conflicts += e.kind == db_event_kind::conflict ? 1 : 0;
        }
        if( !idle || st.retries != 1 || st.auto_resolved != 1 || conflicts != 0 || st.conflicts != 0 ||
            read_row( *db, k0.id ).version != k0.version + 1 || !data_is( *db, k0.id, "{\"s14\":1}" ) ||
            w.expected_version( k0.id ) != std::optional<int>( k0.version + 1 ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "(a) resultado desconocido aplicado: debía resolverse sin conflicto y con +1 "
                            "exacto: " + stats_text( st ) + " auto_resolved=" + std::to_string( st.auto_resolved ) +
                            " eventos: " + events_text( ev ) + " fila: " + row_text( read_row( *db, k0.id ) ) );
        }
        // (b) Same, and a newer save of the character supersedes the failed
        //     one while it waits: the newer lands on top, no conflict.
        arm_fault( k2.id, db_writer_fault::transient_after );
        w.enqueue_save( k2.id, "{\"s14\":\"a\"}", 0, 0, 0, ct_sgv );
        if( !wait_retries( 2 ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "(b) el fallo inyectado no ocurrió: " + stats_text( w.stats() ) );
        }
        w.enqueue_save( k2.id, "{\"s14\":\"b\"}", 0, 0, 0, ct_sgv );
        idle = wait_idle( w, 15000 );
        st = w.stats();
        ev = w.poll_events();
        if( !idle || st.auto_resolved != 2 || st.conflicts != 0 ||
            read_row( *db, k2.id ).version != k2.version + 2 || !data_is( *db, k2.id, "{\"s14\":\"b\"}" ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "(b) guardado superado tras un resultado desconocido: se esperaba version +2 con el "
                            "más nuevo y sin conflicto: " + stats_text( st ) + " auto_resolved=" +
                            std::to_string( st.auto_resolved ) + " eventos: " + events_text( ev ) + " fila: " +
                            row_text( read_row( *db, k2.id ) ) );
        }
        // (c) A REAL conflict after a transient failure: another writer
        //     changes the row (version +1, other data) while the job waits.
        //     (d) A mark_dead queued behind it is skipped with an event.
        const int v0 = read_row( *db, k0.id ).version;
        arm_fault( k0.id, db_writer_fault::transient_before );
        w.enqueue_save( k0.id, "{\"s14\":\"mine\"}", 0, 0, 0, ct_sgv );
        w.enqueue_mark_dead( k0.id, "chartest s14" );
        if( !wait_retries( 3 ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "(c) el fallo inyectado no ocurrió: " + stats_text( w.stats() ) );
        }
        int nv = 0;
        rr = save_character( *db, k0.id, v0, "{\"other\":true}", 0, 0, 0, ct_sgv, nv );
        if( !rr.ok() ) {
            w.stop( false, 0 );
            return ct_fail( step, "(c) el guardado del 'otro escritor' falló: " + describe( rr ) );
        }
        idle = wait_idle( w, 15000 );
        st = w.stats();
        ev = w.poll_events();
        bool conflict_k0 = false;
        bool skipped_death = false;
        for( const db_event &e : ev ) {
            conflict_k0 = conflict_k0 || ( e.kind == db_event_kind::conflict && e.job == "save" && e.character_id == k0.id );
            skipped_death = skipped_death || ( e.kind == db_event_kind::skipped && e.job == "mark_dead" &&
                                               e.character_id == k0.id );
        }
        const ct_row rc = read_row( *db, k0.id );
        if( !idle || !conflict_k0 || !skipped_death || st.auto_resolved != 2 || rc.version != v0 + 1 ||
            rc.status != "alive" || !data_is( *db, k0.id, "{\"other\":true}" ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "(c/d) conflicto real: se esperaba conflict(save k0) sin autorresolver, la fila del "
                            "otro escritor intacta y un evento skipped(mark_dead k0): " + stats_text( st ) +
                            " eventos: " + events_text( ev ) + " fila: " + row_text( rc ) );
        }
        // The tick re-reads, re-registers and enqueues the death again.
        w.register_character( k0.id, rc.version );
        if( !w.enqueue_mark_dead( k0.id, "chartest s14 reencolada" ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "(d) tras registrar de nuevo, la muerte debía poder reencolarse" );
        }
        const db_writer_stop_result sr = w.stop( true, 10000 );
        const ct_row rd = read_row( *db, k0.id );
        if( sr.lost != 0 || rd.status != "dead" || rd.death_cause != "chartest s14 reencolada" ) {
            return ct_fail( step, "(d) la muerte reencolada no se escribió: lost=" + std::to_string( sr.lost ) + " " +
                            row_text( rd ) );
        }
        ct_ok( step, "(a) UPDATE aplicado con respuesta 'perdida' -> sin conflicto, version +1 exacta, auto_resolved=1; "
               "(b) además superado por un save más nuevo mientras esperaba -> version +2 con el más nuevo, sin "
               "conflicto; (c) otro escritor cambia la fila tras un fallo transitorio -> conflict (datos distintos: no "
               "se autorresuelve) y la fila del otro intacta; (d) el mark_dead en cola tras el conflicto -> evento "
               "skipped, y tras registrar de nuevo se reencola y se escribe (dead)" );
    }

    // ---------------------------------------------------------------- 15
    // I2: a job that keeps failing transiently WITH a SQLSTATE is reported
    // stalled once and moved behind the rest, which goes on.
    step = 15;
    watchdog.arm( step, 120 );
    {
        stored_character k2;
        stored_character kb;
        if( !alive_character( *db, accs[2], world, k2 ).ok() ) {
            return ct_fail( step, "no se pudo leer k2" );
        }
        rr = create_character( *db, accs[3], world, "Chartest Cinco", "{\"kb\":0}", 0, 0, 0, ct_sgv, kb, created );
        if( !rr.ok() || !created ) {
            return ct_fail( step, "crear kb: " + describe( rr ) );
        }
        std::atomic<bool> stuck{ true };
        const std::string stuck_id = k2.id;
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w15-" + token;
        o.retry_min = std::chrono::milliseconds( 50 );
        o.retry_max = std::chrono::milliseconds( 200 );
        o.log = []( const std::string & line ) {
            ct_line( "(log del escritor) " + line );
        };
        o.fault_injector = [&stuck, stuck_id]( const std::string & job, const std::string & key ) {
            return ( job == "save" && key == stuck_id && stuck.load() ) ? db_writer_fault::transient_before :
                   db_writer_fault::none;
        };
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        w.register_character( k2.id, k2.version );
        w.register_character( kb.id, kb.version );
        w.enqueue_save( k2.id, "{\"s15\":\"stuck\"}", 0, 0, 0, ct_sgv );
        w.enqueue_save( kb.id, "{\"s15\":\"b\"}", 0, 0, 0, ct_sgv );
        w.enqueue_audit( world, actor, "chartest.s15.1", "{}" );
        w.enqueue_audit( world, actor, "chartest.s15.2", "{}" );
        const long long until = ct_now_ms() + 15000;
        while( w.stats().completed < 3 && ct_now_ms() < until ) {
            ct_sleep_ms( 20 );
        }
        db_writer_stats st = w.stats();
        if( st.completed < 3 || read_row( *db, kb.id ).version != kb.version + 1 ) {
            w.stop( false, 0 );
            return ct_fail( step, "TIMEOUT (15 s): un trabajo con un fallo transitorio persistente (57014) bloqueó la "
                            "cola: " + stats_text( st ) + " fila kb: " + row_text( read_row( *db, kb.id ) ) );
        }
        ct_sleep_ms( 1500 );
        st = w.stats();
        std::vector<db_event> ev = w.poll_events();
        int stalled = 0;
        for( const db_event &e : ev ) {
            stalled += ( e.kind == db_event_kind::stalled && e.job == "save" && e.character_id == k2.id &&
                         e.sqlstate == "57014" ) ? 1 : 0;
        }
        const int k2_before = read_row( *db, k2.id ).version;
        if( stalled != 1 || st.stalled != 1 || k2_before != k2.version || st.retries < 6 ) {
            w.stop( false, 0 );
            return ct_fail( step, "se esperaba UN evento stalled (save k2, 57014) y la fila de k2 intacta: " +
                            stats_text( st ) + " stalled=" + std::to_string( st.stalled ) + " eventos: " +
                            events_text( ev ) );
        }
        stuck.store( false );
        const bool idle = wait_idle( w, 10000 );
        const db_writer_stop_result sr = w.stop( true, 5000 );
        if( !idle || sr.lost != 0 || read_row( *db, k2.id ).version != k2.version + 1 ||
            !data_is( *db, k2.id, "{\"s15\":\"stuck\"}" ) ) {
            return ct_fail( step, "al retirar el fallo el trabajo atascado debía aplicarse: " + stats_text( w.stats() ) +
                            " fila k2: " + row_text( read_row( *db, k2.id ) ) );
        }
        audit_expect.emplace_back( "chartest.s15.1" );
        audit_expect.emplace_back( "chartest.s15.2" );
        const uint64_t part_a_retries = st.retries;

        // (b) The tick saves the stuck character AGAIN while its job is in
        //     flight (the hook enqueues from inside the flight window), every
        //     attempt: the failure state must carry over to the superseding
        //     save, so it still stalls exactly once and the others go on.
        // (c) Reinsertion merge + unknown outcome: kb's save is applied but
        //     its reply "lost", and a newer save of kb arrives during that
        //     flight: the newer one lands on top (+2), no conflict.
        stored_character k2b;
        stored_character kbb;
        if( !alive_character( *db, accs[2], world, k2b ).ok() || !alive_character( *db, accs[3], world, kbb ).ok() ) {
            return ct_fail( step, "(b) no se pudieron releer k2/kb" );
        }
        std::atomic<bool> stuck2{ true };
        std::atomic<int> refeeds{ 0 };
        std::atomic<int> kb_refeeds{ 0 };
        std::mutex last_m;
        std::string last_k2_data;
        db_writer w2;
        db_writer_options o2;
        o2.application_name = "chartest-w15b-" + token;
        o2.retry_min = std::chrono::milliseconds( 50 );
        o2.retry_max = std::chrono::milliseconds( 200 );
        o2.log = []( const std::string & line ) {
            ct_line( "(log del escritor) " + line );
        };
        const std::string k2_id = k2b.id;
        const std::string kb_id = kbb.id;
        o2.fault_injector = [&]( const std::string & job, const std::string & key ) {
            if( job == "save" && key == k2_id && stuck2.load() ) {
                // From inside the flight window, on EVERY attempt: a newer save
                // of k2 (the tick keeps saving it), so the failing job is
                // always superseded while in flight.
                const int n = refeeds.fetch_add( 1 ) + 1;
                const std::string d = "{\"s15b\":" + std::to_string( n ) + "}";
                {
                    std::lock_guard<std::mutex> lk( last_m );
                    last_k2_data = d;
                }
                w2.enqueue_save( k2_id, d, 0, 0, 0, ct_sgv );
                return db_writer_fault::transient_before;
            }
            if( job == "save" && key == kb_id && kb_refeeds.fetch_add( 1 ) == 0 ) {
                w2.enqueue_save( kb_id, "{\"s15c\":\"nuevo\"}", 0, 0, 0, ct_sgv );
                return db_writer_fault::transient_after;
            }
            return db_writer_fault::none;
        };
        if( !w2.start( url, o2, err ) ) {
            return ct_fail( step, "(b) db_writer::start: " + err );
        }
        w2.register_character( k2b.id, k2b.version );
        w2.register_character( kbb.id, kbb.version );
        w2.enqueue_save( k2b.id, "{\"s15b\":0}", 0, 0, 0, ct_sgv );
        w2.enqueue_save( kbb.id, "{\"s15c\":\"viejo\"}", 0, 0, 0, ct_sgv );
        w2.enqueue_audit( world, actor, "chartest.s15b.1", "{}" );
        w2.enqueue_audit( world, actor, "chartest.s15b.2", "{}" );
        // Bounded wait: kb (+2) and both audits written, k2 reported stalled.
        const long long until_b = ct_now_ms() + 15000;
        while( ct_now_ms() < until_b && ( w2.stats().stalled < 1 || w2.stats().completed < 3 ) ) {
            ct_sleep_ms( 20 );
        }
        ct_sleep_ms( 1000 );    // more failures of the stuck save, more re-feeds
        db_writer_stats st2 = w2.stats();
        std::vector<db_event> ev2 = w2.poll_events();
        int stalled2 = 0;
        int conflicts2 = 0;
        for( const db_event &e : ev2 ) {
            stalled2 += ( e.kind == db_event_kind::stalled && e.character_id == k2b.id ) ? 1 : 0;
            conflicts2 += e.kind == db_event_kind::conflict ? 1 : 0;
        }
        const ct_row rkb = read_row( *db, kbb.id );
        if( st2.stalled != 1 || stalled2 != 1 || refeeds.load() < 3 || st2.completed < 3 || conflicts2 != 0 ||
            rkb.version != kbb.version + 2 || !data_is( *db, kbb.id, "{\"s15c\":\"nuevo\"}" ) ||
            read_row( *db, k2b.id ).version != k2b.version ) {
            w2.stop( false, 0 );
            return ct_fail( step, "(b/c) un save de k2 reencolado DURANTE el vuelo con 57014 persistente debía atascarse "
                            "UNA vez (racha conservada) dejando avanzar a los demás, y kb (+2, el nuevo, sin conflicto): "
                            "stalled=" + std::to_string( st2.stalled ) + " eventos stalled=" + std::to_string( stalled2 ) +
                            " reencolados=" + std::to_string( refeeds.load() ) + " " + stats_text( st2 ) + " eventos: " +
                            events_text( ev2 ) + " | kb " + row_text( rkb ) );
        }
        stuck2.store( false );
        const bool idle2 = wait_idle( w2, 10000 );
        const db_writer_stop_result sr2 = w2.stop( true, 5000 );
        std::string want_k2;
        {
            std::lock_guard<std::mutex> lk( last_m );
            want_k2 = last_k2_data;
        }
        st2 = w2.stats();
        if( !idle2 || sr2.lost != 0 || read_row( *db, k2b.id ).version != k2b.version + 1 ||
            !data_is( *db, k2b.id, want_k2 ) || st2.stalled != 1 ) {
            return ct_fail( step, "(b) al retirar el fallo debía aplicarse el ÚLTIMO save de k2 (" + want_k2 + ") con "
                            "version +1: " + stats_text( st2 ) + " fila k2: " + row_text( read_row( *db, k2b.id ) ) );
        }
        audit_expect.emplace_back( "chartest.s15b.1" );
        audit_expect.emplace_back( "chartest.s15b.2" );
        ct_ok( step, "(a) save de k2 con 57014 persistente: tras " + std::to_string( o.stall_after ) + " fallos -> UN "
               "evento stalled y pasa detrás; el save de kb y las 2 auditorías se escriben mientras tanto (" +
               std::to_string( part_a_retries ) + " reintentos); al retirar el fallo el save de k2 se aplica (+1); "
               "(b) con un save NUEVO de k2 encolado desde dentro de cada vuelo (" + std::to_string( refeeds.load() ) +
               " veces) la racha se conserva: UN solo stalled, kb y las auditorías avanzan, y al retirar el fallo se "
               "aplica el último (" + want_k2 + ", +1); (c) kb aplicado con respuesta perdida y superado en vuelo por "
               "uno nuevo -> +2 con el nuevo, sin conflicto (fusión por reinserción + autorresolución)" );
    }

    // ---------------------------------------------------------------- 16
    // Minors: events_dropped, forget_character, sanitize_text and a death
    // cause with invalid UTF-8.
    step = 16;
    watchdog.arm( step, 60 );
    {
        db_writer w;
        db_writer_options o;
        o.application_name = "chartest-w16-" + token;
        o.max_events = 2;
        o.log = []( const std::string & ) {};
        if( !w.start( url, o, err ) ) {
            return ct_fail( step, "db_writer::start: " + err );
        }
        for( int k = 0; k < 5; ++k ) {
            w.enqueue_audit( world, actor, "Bad Event", "{}" );
        }
        const bool idle = wait_idle( w, 10000 );
        const db_writer_stats st = w.stats();
        const std::vector<db_event> ev = w.poll_events();
        if( !idle || st.permanent_failures != 5 || st.events_dropped != 3 || ev.size() != 2 ) {
            w.stop( false, 0 );
            return ct_fail( step, "events_dropped: " + stats_text( st ) + " events_dropped=" +
                            std::to_string( st.events_dropped ) + " sondeados=" + std::to_string( ev.size() ) );
        }
        stored_character kb;
        if( !alive_character( *db, accs[3], world, kb ).ok() ) {
            w.stop( false, 0 );
            return ct_fail( step, "no se pudo leer kb" );
        }
        w.register_character( kb.id, kb.version );
        const bool forgot = w.forget_character( kb.id );
        if( !forgot || w.expected_version( kb.id ) || w.enqueue_save( kb.id, "{}", 0, 0, 0, ct_sgv ) ||
            w.forget_character( kb.id ) ) {
            w.stop( false, 0 );
            return ct_fail( step, "forget_character de un personaje ocioso debía liberarlo (y rechazar después saves "
                            "y un segundo olvido)" );
        }
        w.stop( false, 0 );
        std::string raw = "a\xff b\x01";
        raw += '\0';
        raw += "c\xc3\xb1";
        const std::string clean = sanitize_text( raw, 256 );
        if( clean != "a? b  c\xc3\xb1" ) {
            return ct_fail( step, "sanitize_text: '" + clean + "'" );
        }
        int nv = 0;
        rr = mark_dead( *db, kb.id, kb.version, "mordisco \xff\xfe", nv );
        const ct_row rd = read_row( *db, kb.id );
        if( !rr.ok() || rd.status != "dead" || rd.death_cause != "mordisco ?" "?" ) {
            return ct_fail( step, "mark_dead con UTF-8 inválido en la causa debía escribirse saneado: " + describe( rr ) +
                            " causa='" + rd.death_cause + "'" );
        }
    }
    ct_ok( step, "max_events=2 y 5 fallos permanentes sin sondear -> events_dropped=3 y 2 sondeados; forget_character "
           "de un personaje ocioso -> lo libera (expected_version vacío, saves rechazados); con trabajo pendiente se "
           "niega (paso 8); sanitize_text repara UTF-8 inválido y controles; mark_dead con causa con UTF-8 inválido "
           "-> se escribe 'mordisco ?" "?' (no 22021)" );

    // ---------------------------------------------------------------- 17
    // Client-side deadline (I4): a save whose answer is lost to the deadline
    // is applied LATER by the server (the statement was completely sent);
    // the retry meets a conflict and save_was_applied resolves it, as the
    // writer does. The row is locked by a second session so the UPDATE waits
    // past a 1 s deadline and runs when the lock is released.
    step = 17;
    watchdog.arm( step, 60 );
    {
        stored_character kd;
        bool kd_created = false;
        rr = create_character( *db, accs[3], world, "Chartest Plazo", "{}", 0, 0, 0, ct_sgv, kd, kd_created );
        if( !rr.ok() || !kd_created || kd.version != 0 ) {
            return ct_fail( step, "create_character de kd: " + describe( rr ) );
        }
        std::unique_ptr<server_db> holder = server_db::connect( url, err );
        std::unique_ptr<server_db> shortdb = server_db::connect( url, err );
        if( !holder || !shortdb ) {
            return ct_fail( step, "conexiones auxiliares: " + err );
        }
        db_result h = holder->query( "begin" );
        if( h.ok ) {
            h = holder->query( "select 1 from characters where id = $1::uuid for update", { kd.id } );
        }
        if( !h.ok || h.rows.size() != 1 ) {
            return ct_fail( step, "bloqueo de la fila de kd: " + describe( h ) );
        }
        shortdb->set_query_deadline( std::chrono::milliseconds( 1000 ) );
        const std::string data_lost = "{\"seq\":\"plazo\",\"n\":17}";
        int nv = 0;
        long long t0 = ct_now_ms();
        rr = save_character( *shortdb, kd.id, 0, data_lost, 1, 2, 3, ct_sgv, nv );
        const long long lost_ms = ct_now_ms() - t0;
        if( rr.status != repo_status::transient_error || !rr.sqlstate.empty() || shortdb->connected() ||
            shortdb->deadline_expirations() != 1 || lost_ms < 900 || lost_ms > 3000 ) {
            holder->query( "rollback" );
            return ct_fail( step, "el save bloqueado debía vencer el plazo de 1 s (transitorio, sin SQLSTATE, "
                            "conexión cerrada): " + describe( rr ) + " en " + std::to_string( lost_ms ) + " ms" );
        }
        const ct_row before = read_row( *db, kd.id );
        h = holder->query( "commit" );
        if( !h.ok || before.version != 0 ) {
            return ct_fail( step, "commit del bloqueo: " + describe( h ) + "; versión antes del commit " +
                            std::to_string( before.version ) );
        }
        // The abandoned statement runs now on the server.
        ct_row after;
        t0 = ct_now_ms();
        while( ct_now_ms() - t0 < 5000 ) {
            after = read_row( *db, kd.id );
            if( after.version == 1 ) {
                break;
            }
            ct_sleep_ms( 50 );
        }
        if( after.version != 1 || !data_is( *db, kd.id, data_lost ) ) {
            return ct_fail( step, "el save abandonado no se aplicó al liberar el bloqueo (versión " +
                            std::to_string( after.version ) + "): este caso debía reproducir la escritura tardía" );
        }
        // The writer's retry: same expected version -> conflict -> was it
        // applied? (shortdb reconnects through ensure_connected).
        rr = save_character( *shortdb, kd.id, 0, data_lost, 1, 2, 3, ct_sgv, nv );
        if( rr.status != repo_status::conflict || shortdb->reconnect_count() != 1 ) {
            return ct_fail( step, "el reintento debía reconectar y dar conflict: " + describe( rr ) +
                            " reconexiones=" + std::to_string( shortdb->reconnect_count() ) );
        }
        bool applied = false;
        rr = save_was_applied( *shortdb, kd.id, 0, data_lost, applied );
        bool other_applied = true;
        const repo_result rr2 = save_was_applied( *shortdb, kd.id, 0, "{\"seq\":\"otro\"}", other_applied );
        if( !rr.ok() || !applied || !rr2.ok() || other_applied ) {
            return ct_fail( step, "save_was_applied: " + describe( rr ) + " applied=" +
                            ( applied ? "true" : "false" ) + "; con otros datos " + describe( rr2 ) + " applied=" +
                            ( other_applied ? "true" : "false" ) );
        }
        ct_ok( step, "plazo de 1 s con la fila bloqueada por otra sesión -> save transitorio sin SQLSTATE a los " +
               std::to_string( lost_ms ) + " ms y conexión cerrada; al liberar el bloqueo el servidor APLICA el "
               "save abandonado (versión 0 -> 1); el reintento reconecta, da conflict y save_was_applied lo "
               "resuelve como aplicado (con otros datos: no aplicado)" );
    }

    watchdog.disarm();
    std::string expect;
    for( const std::string &e : audit_expect ) {
        expect += ( expect.empty() ? "" : "," ) + e;
    }
    ct_line( "step 18: la limpieza (personajes, cuentas, auditoría, reloj) y la verificación de las filas de "
             "audit_log las hace infra/engine-characters.sh" );
    ct_line( "AUDIT-EXPECT actor=" + actor + " events=" + expect );
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace

namespace server_characters
{

int run_characters_selftest()
{
    int step = 0;
    try {
        return run_impl( step );
    } catch( const std::exception &e ) {
        return ct_fail( step, std::string( "excepción: " ) + e.what() );
    } catch( ... ) {
        return ct_fail( step, "excepción desconocida" );
    }
}

} // namespace server_characters
