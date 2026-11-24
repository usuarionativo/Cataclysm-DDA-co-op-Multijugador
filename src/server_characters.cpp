#include "server_characters.h"
#include "server_db.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace server_characters
{

namespace
{

using params_t = std::vector<std::optional<std::string>>;

constexpr const char *one_alive_index = "characters_one_alive_uidx";
constexpr size_t max_name_bytes = 128;
constexpr size_t max_cause_bytes = 256;
constexpr size_t max_actor_bytes = 128;

// libpq sends parameters as C strings: an embedded NUL would silently cut
// the value, so such input is refused before sending.
bool has_nul( const std::string &s )
{
    return s.find( '\0' ) != std::string::npos;
}

// Length (1-4) of the valid UTF-8 sequence starting at s[i], or 0 if the
// bytes there are not one (bad lead, bad/missing continuation, overlong,
// surrogate, > U+10FFFF).
size_t utf8_seq_len( const std::string &s, size_t i )
{
    const unsigned char c = static_cast<unsigned char>( s[i] );
    if( c < 0x80 ) {
        return 1;
    }
    size_t n = 0;
    unsigned int cp = 0;
    unsigned int min = 0;
    if( ( c & 0xE0 ) == 0xC0 ) {
        n = 2;
        cp = c & 0x1F;
        min = 0x80;
    } else if( ( c & 0xF0 ) == 0xE0 ) {
        n = 3;
        cp = c & 0x0F;
        min = 0x800;
    } else if( ( c & 0xF8 ) == 0xF0 ) {
        n = 4;
        cp = c & 0x07;
        min = 0x10000;
    } else {
        return 0;
    }
    if( i + n > s.size() ) {
        return 0;
    }
    for( size_t k = 1; k < n; ++k ) {
        const unsigned char cc = static_cast<unsigned char>( s[i + k] );
        if( ( cc & 0xC0 ) != 0x80 ) {
            return 0;
        }
        cp = ( cp << 6 ) | ( cc & 0x3F );
    }
    if( cp < min || cp > 0x10FFFF || ( cp >= 0xD800 && cp <= 0xDFFF ) ) {
        return 0;
    }
    return n;
}

bool valid_utf8( const std::string &s )
{
    for( size_t i = 0; i < s.size(); ) {
        const size_t n = utf8_seq_len( s, i );
        if( n == 0 ) {
            return false;
        }
        i += n;
    }
    return true;
}

bool valid_name( const std::string &name )
{
    if( name.empty() || name.size() > max_name_bytes || !valid_utf8( name ) ) {
        return false;
    }
    for( const char ch : name ) {
        const unsigned char u = static_cast<unsigned char>( ch );
        if( u < 0x20 || u == 0x7f ) {
            return false;
        }
    }
    return true;
}

bool valid_event_type( const std::string &e )
{
    if( e.empty() || e.size() > 64 ) {
        return false;
    }
    for( const char c : e ) {
        if( !( ( c >= 'a' && c <= 'z' ) || ( c >= '0' && c <= '9' ) || c == '_' || c == '.' ||
               c == ':' || c == '-' ) ) {
            return false;
        }
    }
    return true;
}

// Whole-string decimal int (optional '-'), no spaces, within int range.
bool parse_int( const std::string &s, int &out )
{
    if( s.empty() || s.size() > 12 ) {
        return false;
    }
    errno = 0;
    char *end = nullptr;
    const long long v = std::strtoll( s.c_str(), &end, 10 );
    if( errno != 0 || end == s.c_str() || *end != '\0' || v < INT_MIN || v > INT_MAX ) {
        return false;
    }
    out = static_cast<int>( v );
    return true;
}

repo_result invalid_input( const std::string &what )
{
    repo_result r;
    r.status = repo_status::permanent_error;
    r.error = "entrada inválida: " + what;
    return r;
}

repo_result from_failure( const db_result &q )
{
    repo_result r;
    bool unknown = false;
    r.status = classify( q, &unknown ) == error_class::transient ? repo_status::transient_error :
               repo_status::permanent_error;
    r.sqlstate = q.sqlstate;
    r.error = q.error;
    r.unknown_class = unknown;
    return r;
}

repo_result ok_result()
{
    repo_result r;
    r.status = repo_status::ok;
    return r;
}

// Reconnects if needed (throttled by server_db). A refused or deferred
// reconnection is a transient failure.
bool ensure( server_db &db, repo_result &r )
{
    std::string err;
    if( db.ensure_connected( err ) ) {
        return true;
    }
    r = repo_result();
    r.status = repo_status::transient_error;
    r.error = err;
    return false;
}

} // namespace

bool is_canonical_uuid( const std::string &s )
{
    if( s.size() != 36 ) {
        return false;
    }
    for( size_t i = 0; i < s.size(); ++i ) {
        const char c = s[i];
        if( i == 8 || i == 13 || i == 18 || i == 23 ) {
            if( c != '-' ) {
                return false;
            }
        } else if( !( ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'f' ) ) ) {
            return false;
        }
    }
    return true;
}

bool is_valid_slug( const std::string &s )
{
    if( s.empty() || s.size() > 64 ) {
        return false;
    }
    for( const char c : s ) {
        if( !( ( c >= 'a' && c <= 'z' ) || ( c >= '0' && c <= '9' ) || c == '-' ) ) {
            return false;
        }
    }
    return true;
}

std::string sanitize_text( const std::string &in, size_t max_bytes )
{
    std::string s;
    s.reserve( in.size() < max_bytes ? in.size() : max_bytes );
    for( size_t i = 0; i < in.size(); ) {
        const size_t n = utf8_seq_len( in, i );
        if( n == 0 ) {
            s += '?';           // invalid UTF-8 byte (the server would refuse it: 22021)
            ++i;
            continue;
        }
        const unsigned char u = static_cast<unsigned char>( in[i] );
        if( n == 1 && ( u < 0x20 || u == 0x7f ) ) {
            s += ' ';           // control characters, NUL included
        } else {
            s.append( in, i, n );
        }
        i += n;
    }
    if( s.size() > max_bytes ) {
        size_t cut = max_bytes;
        while( cut > 0 && ( static_cast<unsigned char>( s[cut] ) & 0xC0 ) == 0x80 ) {
            --cut;
        }
        s.erase( cut );
    }
    return s;
}

const char *error_class_name( error_class c )
{
    return c == error_class::transient ? "transient" : "permanent";
}

error_class classify( const db_result &r, bool *unknown )
{
    if( unknown != nullptr ) {
        *unknown = false;
    }
    if( r.ok ) {
        return error_class::permanent;
    }
    if( r.sqlstate.empty() ) {
        // Client-side: lost/no connection, deferred reconnection.
        return error_class::transient;
    }
    // 25006 read_only_sql_transaction: e.g. connected to a replica after a
    // failover; it clears once the primary is back.
    if( r.sqlstate == "25006" ) {
        return error_class::transient;
    }
    const std::string cls = r.sqlstate.substr( 0, 2 );
    if( cls == "08" || cls == "57" || cls == "53" || cls == "40" || cls == "55" || cls == "58" ) {
        return error_class::transient;
    }
    if( cls == "22" || cls == "23" || cls == "42" ) {
        return error_class::permanent;
    }
    if( unknown != nullptr ) {
        *unknown = true;
    }
    return error_class::permanent;
}

const char *repo_status_name( repo_status s )
{
    switch( s ) {
        case repo_status::ok:
            return "ok";
        case repo_status::not_found:
            return "not_found";
        case repo_status::conflict:
            return "conflict";
        case repo_status::transient_error:
            return "transient_error";
        case repo_status::permanent_error:
            return "permanent_error";
    }
    return "?";
}

const char *account_state_name( account_state s )
{
    switch( s ) {
        case account_state::ok:
            return "ok";
        case account_state::banned:
            return "banned";
        case account_state::missing:
            return "missing";
        case account_state::unavailable:
            return "unavailable";
    }
    return "?";
}

bool world_id_by_slug( server_db &db, const std::string &slug, std::string &world_id,
                       std::string &err )
{
    world_id.clear();
    err.clear();
    if( !is_valid_slug( slug ) ) {
        err = "slug de mundo inválido";
        return false;
    }
    if( !db.ensure_connected( err ) ) {
        return false;
    }
    const db_result q = db.query( "select id::text from worlds where slug = $1", { slug } );
    if( !q.ok ) {
        err = "consulta de worlds: SQLSTATE " + ( q.sqlstate.empty() ? std::string( "-" ) : q.sqlstate ) +
              ": " + q.error;
        return false;
    }
    if( q.rows.empty() ) {
        err = "no existe el mundo";
        return false;
    }
    const std::string id = q.value( 0, 0 );
    if( !is_canonical_uuid( id ) ) {
        err = "id de mundo no canónico";
        return false;
    }
    world_id = id;
    return true;
}

account_state check_account( server_db &db, const std::string &account_id, std::string &err )
{
    err.clear();
    if( !is_canonical_uuid( account_id ) ) {
        err = "id de cuenta no canónico";
        return account_state::missing;
    }
    if( !db.ensure_connected( err ) ) {
        return account_state::unavailable;
    }
    // Only the two columns the role may read; never FOR SHARE/UPDATE.
    const db_result q = db.query( "select id, banned from accounts where id = $1::uuid", { account_id } );
    if( !q.ok ) {
        err = "consulta de accounts: SQLSTATE " + ( q.sqlstate.empty() ? std::string( "-" ) : q.sqlstate ) +
              ": " + q.error;
        return account_state::unavailable;
    }
    if( q.rows.empty() ) {
        return account_state::missing;
    }
    const std::string banned = q.value( 0, 1 );
    if( banned == "t" ) {
        return account_state::banned;
    }
    if( banned == "f" ) {
        return account_state::ok;
    }
    err = "valor inesperado de accounts.banned";
    return account_state::unavailable;
}

repo_result alive_character( server_db &db, const std::string &account_id,
                             const std::string &world_id, stored_character &out )
{
    out = stored_character();
    if( !is_canonical_uuid( account_id ) || !is_canonical_uuid( world_id ) ) {
        return invalid_input( "uuid de cuenta o mundo no canónico" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const db_result q = db.query(
                            "select id::text, name, data::text, status, version, savegame_version, pos_x, pos_y, pos_z "
                            "from characters where account_id = $1::uuid and world_id = $2::uuid and status = 'alive'",
    { account_id, world_id } );
    if( !q.ok ) {
        return from_failure( q );
    }
    if( q.rows.empty() ) {
        r = ok_result();
        r.status = repo_status::not_found;
        return r;
    }
    stored_character c;
    c.id = q.value( 0, 0 );
    c.name = q.value( 0, 1 );
    c.data = q.value( 0, 2 );
    c.status = q.value( 0, 3 );
    bool fine = is_canonical_uuid( c.id ) && parse_int( q.value( 0, 4 ), c.version );
    if( q.rows[0][5] ) {
        int v = 0;
        fine = fine && parse_int( *q.rows[0][5], v );
        c.savegame_version = v;
    }
    if( q.rows[0][6] && q.rows[0][7] && q.rows[0][8] ) {
        fine = fine && parse_int( *q.rows[0][6], c.x ) && parse_int( *q.rows[0][7], c.y ) &&
               parse_int( *q.rows[0][8], c.z );
        c.pos_known = true;
    }
    if( !fine ) {
        r = repo_result();
        r.status = repo_status::permanent_error;
        r.error = "fila de characters con valores inesperados";
        return r;
    }
    if( !c.pos_known ) {
        c.x = c.y = c.z = 0;
    }
    out = std::move( c );
    return ok_result();
}

repo_result create_character( server_db &db, const std::string &account_id,
                              const std::string &world_id, const std::string &name,
                              const std::string &data, int x, int y, int z,
                              std::optional<int> savegame_version, stored_character &out,
                              bool &created )
{
    out = stored_character();
    created = false;
    if( !is_canonical_uuid( account_id ) || !is_canonical_uuid( world_id ) ) {
        return invalid_input( "uuid de cuenta o mundo no canónico" );
    }
    if( !valid_name( name ) ) {
        return invalid_input( "nombre vacío, de más de 128 bytes o con caracteres de control" );
    }
    if( has_nul( data ) ) {
        return invalid_input( "data con un byte NUL" );
    }
    if( savegame_version && *savegame_version <= 0 ) {
        return invalid_input( "savegame_version debe ser > 0" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    // Only the 9 columns the role may insert; id, status ('alive'),
    // version (0) and created_at come from their defaults. An empty
    // savegame_version binds SQL NULL.
    const db_result q = db.query(
                            "insert into characters (account_id, world_id, name, data, pos_x, pos_y, pos_z, saved_at, "
                            "savegame_version) values ($1::uuid, $2::uuid, $3, $4::jsonb, $5::int, $6::int, $7::int, "
                            "now(), $8::int) returning id::text, version",
                            params_t{ account_id, world_id, name, data, std::to_string( x ), std::to_string( y ),
                                      std::to_string( z ),
                                      savegame_version ? std::optional<std::string>( std::to_string( *savegame_version ) ) :
                                      std::nullopt } );
    if( q.ok ) {
        stored_character c;
        c.id = q.value( 0, 0 );
        if( q.rows.size() != 1 || !is_canonical_uuid( c.id ) || !parse_int( q.value( 0, 1 ), c.version ) ) {
            r = repo_result();
            r.status = repo_status::permanent_error;
            r.error = "INSERT sin un RETURNING válido";
            return r;
        }
        c.name = name;
        c.data = data;
        c.status = "alive";
        c.savegame_version = savegame_version;
        c.pos_known = true;
        c.x = x;
        c.y = y;
        c.z = z;
        out = std::move( c );
        created = true;
        return ok_result();
    }
    if( q.sqlstate == "23505" && q.constraint == one_alive_index ) {
        // Lost the race (or the account already has an alive character):
        // return the row that won, so both callers get the same id.
        r = alive_character( db, account_id, world_id, out );
        if( r.status == repo_status::not_found ) {
            // The winner died between our INSERT and this read: retryable.
            r = repo_result();
            r.status = repo_status::transient_error;
            r.sqlstate = q.sqlstate;
            r.error = "23505 " + std::string( one_alive_index ) +
                      " pero el personaje vivo ya no está al releer";
        }
        return r;
    }
    // Other 23505/23503 and anything else: by the classification table.
    return from_failure( q );
}

repo_result save_character( server_db &db, const std::string &id, int expected_version,
                            const std::string &data, int x, int y, int z, int savegame_version,
                            int &new_version )
{
    new_version = expected_version;
    if( !is_canonical_uuid( id ) ) {
        return invalid_input( "id de personaje no canónico" );
    }
    if( has_nul( data ) ) {
        return invalid_input( "data con un byte NUL" );
    }
    if( savegame_version <= 0 ) {
        return invalid_input( "savegame_version debe ser > 0" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const db_result q = db.query(
                            "update characters set data=$1::jsonb, pos_x=$2::int, pos_y=$3::int, pos_z=$4::int, "
                            "savegame_version=$5::int, version=version+1, saved_at=now() "
                            "where id=$6::uuid and version=$7::int and status='alive' returning version",
                            params_t{ data, std::to_string( x ), std::to_string( y ), std::to_string( z ),
                                      std::to_string( savegame_version ), id, std::to_string( expected_version ) } );
    if( !q.ok ) {
        return from_failure( q );
    }
    if( q.rows.empty() ) {
        r = repo_result();
        r.status = repo_status::conflict;
        r.error = "versión distinta, personaje muerto o inexistente: no se sobrescribe";
        return r;
    }
    int v = 0;
    if( !parse_int( q.value( 0, 0 ), v ) ) {
        r = repo_result();
        r.status = repo_status::permanent_error;
        r.error = "UPDATE sin un RETURNING válido";
        return r;
    }
    new_version = v;
    return ok_result();
}

repo_result mark_dead( server_db &db, const std::string &id, int expected_version,
                       const std::string &cause, int &new_version )
{
    new_version = expected_version;
    if( !is_canonical_uuid( id ) ) {
        return invalid_input( "id de personaje no canónico" );
    }
    const std::string clean = sanitize_text( cause, max_cause_bytes );
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const db_result q = db.query(
                            "update characters set status='dead', died_at=now(), death_cause=$2, version=version+1, "
                            "saved_at=now() where id=$1::uuid and version=$3::int and status='alive' returning version",
                            params_t{ id, clean, std::to_string( expected_version ) } );
    if( !q.ok ) {
        return from_failure( q );
    }
    if( q.rows.empty() ) {
        r = repo_result();
        r.status = repo_status::conflict;
        r.error = "versión distinta, ya muerto o inexistente: no se sobrescribe";
        return r;
    }
    int v = 0;
    if( !parse_int( q.value( 0, 0 ), v ) ) {
        r = repo_result();
        r.status = repo_status::permanent_error;
        r.error = "UPDATE sin un RETURNING válido";
        return r;
    }
    new_version = v;
    return ok_result();
}

repo_result append_audit( server_db &db, const std::string &world_id, const std::string &actor,
                          const std::string &event_type, const std::string &payload_json )
{
    if( !world_id.empty() && !is_canonical_uuid( world_id ) ) {
        return invalid_input( "uuid de mundo no canónico" );
    }
    if( !valid_event_type( event_type ) ) {
        return invalid_input( "event_type fuera de ^[a-z0-9_.:-]{1,64}$" );
    }
    if( has_nul( payload_json ) ) {
        return invalid_input( "payload con un byte NUL" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const db_result q = db.query(
                            "insert into audit_log (world_id, actor, event_type, payload) "
                            "values ($1::uuid, $2, $3, $4::jsonb)",
                            params_t{ world_id.empty() ? std::nullopt : std::optional<std::string>( world_id ),
                                      sanitize_text( actor, max_actor_bytes ), event_type, payload_json } );
    if( !q.ok ) {
        return from_failure( q );
    }
    return ok_result();
}

repo_result update_clock( server_db &db, const std::string &world_id, int64_t turn, bool &applied )
{
    applied = false;
    if( !is_canonical_uuid( world_id ) ) {
        return invalid_input( "uuid de mundo no canónico" );
    }
    if( turn < 0 ) {
        return invalid_input( "turno negativo" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const std::string t = std::to_string( turn );
    const db_result q = db.query(
                            "update world_clock set current_turn=$2::bigint, updated_at=now() "
                            "where world_id=$1::uuid and current_turn <= $2::bigint", { world_id, t } );
    if( !q.ok ) {
        return from_failure( q );
    }
    if( q.affected > 0 ) {
        applied = true;
        return ok_result();
    }
    // Zero rows: a later turn is stored (harmless) or there is no clock row.
    const db_result e = db.query( "select 1 from world_clock where world_id = $1::uuid", { world_id } );
    if( !e.ok ) {
        return from_failure( e );
    }
    if( e.rows.empty() ) {
        r = repo_result();
        r.status = repo_status::permanent_error;
        r.error = "el mundo no tiene fila en world_clock (el rol del motor no puede crearla)";
        return r;
    }
    return ok_result();
}

repo_result save_was_applied( server_db &db, const std::string &id, int expected_version,
                              const std::string &data, bool &applied )
{
    applied = false;
    if( !is_canonical_uuid( id ) ) {
        return invalid_input( "id de personaje no canónico" );
    }
    if( has_nul( data ) ) {
        return invalid_input( "data con un byte NUL" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const db_result q = db.query( "select version, (data = $1::jsonb)::text from characters "
                                  "where id = $2::uuid and status = 'alive'", { data, id } );
    if( !q.ok ) {
        return from_failure( q );
    }
    int v = 0;
    applied = q.rows.size() == 1 && parse_int( q.value( 0, 0 ), v ) && v == expected_version + 1 &&
              q.value( 0, 1 ) == "true";
    return ok_result();
}

repo_result death_was_applied( server_db &db, const std::string &id, int expected_version,
                               bool &applied )
{
    applied = false;
    if( !is_canonical_uuid( id ) ) {
        return invalid_input( "id de personaje no canónico" );
    }
    repo_result r;
    if( !ensure( db, r ) ) {
        return r;
    }
    const db_result q = db.query( "select version, status from characters where id = $1::uuid", { id } );
    if( !q.ok ) {
        return from_failure( q );
    }
    int v = 0;
    applied = q.rows.size() == 1 && parse_int( q.value( 0, 0 ), v ) && v == expected_version + 1 &&
              q.value( 0, 1 ) == "dead";
    return ok_result();
}

} // namespace server_characters
