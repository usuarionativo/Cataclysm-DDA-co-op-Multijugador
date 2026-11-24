#include "server_admission.h"

#include "net_server.h"
#include "server_db.h"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <limits>
#include <system_error>
#include <utility>

namespace server_admission
{

namespace
{

using steady = std::chrono::steady_clock;

// Rate-limited log kinds (one line per kind per warn_interval).
enum warn_kind : int {
    warn_connect = 0,       // cannot connect to PostgreSQL
    warn_auth = 1,          // PostgreSQL rejected the credentials
    warn_transient = 2,     // a query failed transiently (DB down, timeout...)
    warn_permanent = 3,     // a query failed permanently (42xxx, 22xxx...)
    warn_reject_db = 4,     // a client rejected `unavailable` because of the DB
    warn_caps = 5,          // a connection dropped by a slot cap
};

const char *warn_prefix( int kind )
{
    switch( kind ) {
        case warn_connect:
            return "BD no disponible (conexión): ";
        case warn_auth:
            return "ERROR: PostgreSQL rechazó las credenciales del motor (revisar DATABASE_URL / "
                   "ENGINE_DB_PASSWORD): ";
        case warn_transient:
            return "BD no disponible (consulta): ";
        case warn_permanent:
            return "ERROR PERMANENTE de BD en la admisión: ";
        default:
            return "";
    }
}

// Same table as server_characters::classify (SQLSTATE text only).
bool is_transient_sqlstate( const std::string &s )
{
    if( s.empty() || s == "25006" ) {
        return true;
    }
    const std::string cls = s.substr( 0, 2 );
    return cls == "08" || cls == "57" || cls == "53" || cls == "40" || cls == "55" || cls == "58";
}

// "SQLSTATE XXXXX" inside an error text of the repository, or empty.
std::string sqlstate_in( const std::string &err )
{
    const size_t at = err.find( "SQLSTATE " );
    if( at == std::string::npos || at + 9 + 5 > err.size() ) {
        return std::string();
    }
    const std::string s = err.substr( at + 9, 5 );
    for( const char c : s ) {
        if( !( ( c >= '0' && c <= '9' ) || ( c >= 'A' && c <= 'Z' ) ) ) {
            return std::string();
        }
    }
    return s;
}

bool looks_like_auth_failure( const std::string &err )
{
    return err.find( "password authentication failed" ) != std::string::npos ||
           err.find( "no password supplied" ) != std::string::npos ||
           err.find( "authentication failed" ) != std::string::npos;
}

int64_t saturating_sub( int64_t a, int64_t b )
{
    int64_t r = 0;
    if( __builtin_sub_overflow( a, b, &r ) ) {
        return a > b ? std::numeric_limits<int64_t>::max() : std::numeric_limits<int64_t>::min();
    }
    return r;
}

int64_t wall_clock_now()
{
    return static_cast<int64_t>( std::time( nullptr ) );
}

// Best-effort wipe of a bearer token copy.
void wipe( std::string &s )
{
    std::fill( s.begin(), s.end(), '\0' );
    s.clear();
}

const char *json_bool( bool b )
{
    return b ? "true" : "false";
}

enum class audit_kind { ok, rejected, mismatch };

// One audit row (actor = account id; payload built only from uuids, ints and
// fixed words: never the ticket). Counts it in the result.
void write_audit( server_db &db, admission_result &r, const std::string &actor, const char *event,
                  const std::string &payload, audit_kind kind )
{
    const server_characters::repo_result a = server_characters::append_audit( db, r.world, actor, event,
            payload );
    if( !a.ok() ) {
        r.audit_ok = false;
        r.log_detail += std::string( "; auditoría " ) + event + " no escrita: " +
                        server_characters::repo_status_name( a.status ) + " SQLSTATE " +
                        ( a.sqlstate.empty() ? std::string( "-" ) : a.sqlstate ) + ": " + a.error;
        if( !a.sqlstate.empty() ) {
            r.sqlstate = a.sqlstate;
        }
        return;
    }
    switch( kind ) {
        case audit_kind::ok:
            ++r.audit_ok_rows;
            break;
        case audit_kind::rejected:
            ++r.audit_rejected_rows;
            break;
        case audit_kind::mismatch:
            ++r.audit_mismatch_rows;
            break;
    }
}

void fail_db( admission_result &r, const char *what, const server_characters::repo_result &rr )
{
    r.ok = false;
    r.code = NetReject::unavailable;
    r.sqlstate = rr.sqlstate;
    r.db_permanent = rr.status == server_characters::repo_status::permanent_error;
    r.log_detail = std::string( what ) + ": " + server_characters::repo_status_name( rr.status ) + " SQLSTATE " +
                   ( rr.sqlstate.empty() ? std::string( "-" ) : rr.sqlstate ) + ": " + rr.error;
}

} // namespace

const char *event_kind_name( admission_event::kind k )
{
    switch( k ) {
        case admission_event::kind::admitted:
            return "admitted";
        case admission_event::kind::replaced:
            return "replaced";
        case admission_event::kind::rejected:
            return "rejected";
        case admission_event::kind::disconnected:
            return "disconnected";
        case admission_event::kind::timed_out:
            return "timed_out";
        case admission_event::kind::denied:
            return "denied";
    }
    return "?";
}

size_t admission_gate::digest_hash::operator()( const std::array<uint8_t, 32> &d ) const
{
    // The key is already a SHA-256: its first bytes are uniformly spread.
    size_t h = 0;
    std::memcpy( &h, d.data(), sizeof( h ) );
    return h;
}

std::string new_character_name( const std::string &account_id )
{
    return "Superviviente-" + account_id.substr( 0, 8 );
}

// ---------------------------------------------------------------------------
// The database part (worker thread / selftest)
// ---------------------------------------------------------------------------

admission_result admit_db_part( server_db &db, const ticket_payload &payload,
                                const std::string &world_id, int64_t now_unix,
                                uint32_t client_id, uint64_t *repo_calls )
{
    using namespace server_characters;
    admission_result r;
    r.client_id = client_id;
    r.account = payload.acc;
    r.world = world_id;
    r.expiry_margin_s = saturating_sub( payload.exp, now_unix );
    const auto count = [repo_calls]() {
        if( repo_calls != nullptr ) {
            ++*repo_calls;
        }
    };
    const std::string client = std::to_string( client_id );

    // verify_ticket() guarantees canonical uuids; a caller that skipped it
    // gets no query and no audit row (defence in depth).
    if( !is_canonical_uuid( payload.acc ) || ( payload.chr && !is_canonical_uuid( *payload.chr ) ) ) {
        r.code = NetReject::ticket_malformed;
        r.log_detail = "payload sin uuid canónico (¿no pasó por verify_ticket?)";
        return r;
    }
    // verify_ticket() already compared the world; this is defence in depth
    // (and costs no query).
    if( payload.wld != world_id ) {
        r.code = NetReject::ticket_world;
        r.log_detail = "el mundo del ticket no es el de este servidor";
        return r;
    }

    // 1. The account, re-checked on EVERY admission (banned may have changed
    //    since the gateway issued the ticket).
    std::string err;
    count();
    const account_state st = check_account( db, payload.acc, err );
    if( st == account_state::banned || st == account_state::missing ) {
        const bool is_banned = st == account_state::banned;
        r.code = is_banned ? NetReject::banned : NetReject::ticket_signature;
        r.log_detail = is_banned ? "cuenta baneada" :
                       "cuenta inexistente (ticket con firma válida de una cuenta que esta base no conoce)";
        count();
        write_audit( db, r, payload.acc, "admission_rejected",
                     std::string( "{\"reason\":\"" ) + ( is_banned ? "banned" : "missing_account" ) +
                     "\",\"client\":" + client + "}", audit_kind::rejected );
        return r;
    }
    if( st != account_state::ok ) {
        r.code = NetReject::unavailable;
        r.sqlstate = sqlstate_in( err );
        r.db_permanent = !is_transient_sqlstate( r.sqlstate );
        r.log_detail = "check_account: " + err;
        return r;
    }

    // 2. The alive character: the database row is authoritative.
    stored_character row;
    count();
    repo_result rr = alive_character( db, payload.acc, world_id, row );
    if( !rr.ok() && rr.status != repo_status::not_found ) {
        fail_db( r, "alive_character", rr );
        return r;
    }
    std::string note;
    if( rr.ok() ) {
        if( payload.chr && *payload.chr != row.id ) {
            // The ticket's chr is only a hint: admit the row, audit the
            // difference.
            r.chr_mismatch = true;
            note = "; el chr del ticket no es el personaje vivo: se admite la fila de la BD";
            count();
            write_audit( db, r, payload.acc, "admission_chr_mismatch",
                         "{\"ticket_chr\":\"" + *payload.chr + "\",\"character\":\"" + row.id +
                         "\",\"client\":" + client + "}", audit_kind::mismatch );
        }
    } else {
        if( payload.chr ) {
            note = "; el chr del ticket ya no tiene personaje vivo: se trata como cuenta sin personaje";
        }
        // 3. No alive character: a new one, "not created yet" (data '{}',
        //    savegame_version NULL: Ruling 14). The 23505 race returns the
        //    winner's row with created=false.
        bool created = false;
        count();
        rr = create_character( db, payload.acc, world_id, new_character_name( payload.acc ), "{}", 0, 0, 0,
                               std::nullopt, row, created );
        if( !rr.ok() ) {
            fail_db( r, "create_character", rr );
            return r;
        }
        r.created = created;
    }

    r.ok = true;
    r.code = NetReject::none;
    r.character_id = row.id;
    r.character = std::move( row );
    r.log_detail = "personaje " + r.character_id + ( r.created ? " creado" : " existente" ) + note;
    count();
    write_audit( db, r, payload.acc, "admission_ok",
                 "{\"character\":\"" + r.character_id + "\",\"created\":" + json_bool( r.created ) +
                 ",\"client\":" + client + ",\"margin_s\":" + std::to_string( r.expiry_margin_s ) +
                 ",\"chr_mismatch\":" + json_bool( r.chr_mismatch ) + "}", audit_kind::ok );
    return r;
}

// ---------------------------------------------------------------------------
// admission_gate
// ---------------------------------------------------------------------------

admission_gate::admission_gate( NetServer &server, gate_options options )
    : server_( server ), opt_( std::move( options ) )
{
}

admission_gate::~admission_gate()
{
    try {
        stop();
    } catch( ... ) {
        // A destructor must not throw; stop() only allocates.
    }
}

bool admission_gate::start( std::string &err )
{
    err.clear();
    if( started_ ) {
        err = "la puerta de admisión ya se arrancó";
        return false;
    }
    if( opt_.secret.size() < ticket_min_secret_len ) {
        err = "el secreto del ticket tiene menos de 32 bytes";
        return false;
    }
    if( !server_characters::is_canonical_uuid( opt_.world_id ) ) {
        err = "world_id no es un uuid canónico";
        return false;
    }
    if( opt_.conninfo.empty() ) {
        err = "falta la cadena de conexión";
        return false;
    }
    if( opt_.max_pending == 0 ) {
        err = "max_pending debe ser > 0";
        return false;
    }
    started_ = true;
    server_.set_ticket_mode( true );
    {
        std::lock_guard<std::mutex> lk( m_ );
        worker_alive_ = true;
    }
    try {
        worker_ = std::thread( [this]() {
            worker_main();
        } );
    } catch( const std::system_error &e ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            worker_alive_ = false;
        }
        stopped_ = true;
        err = std::string( "no se pudo crear el hilo de admisión: " ) + e.what();
        return false;
    }
    return true;
}

void admission_gate::log( const std::string &line )
{
    std::lock_guard<std::mutex> lk( log_m_ );
    if( opt_.log ) {
        try {
            opt_.log( line );
        } catch( ... ) {
            // A failing log sink never breaks an admission.
        }
    } else {
        std::fprintf( stderr, "[admission] %s\n", line.c_str() );
        std::fflush( stderr );
    }
}

void admission_gate::warn_db( int kind, const std::string &line )
{
    static_assert( warn_caps + 1 == warn_kinds, "one rate-limit slot per warn_kind" );
    if( kind < 0 || kind >= warn_kinds ) {
        log( line );
        return;
    }
    const steady::time_point now = steady::now();
    std::string msg;
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( warned_once_[kind] && now - last_warn_[kind] < opt_.warn_interval ) {
            ++suppressed_[kind];
            return;
        }
        const uint64_t sup = suppressed_[kind];
        suppressed_[kind] = 0;
        last_warn_[kind] = now;
        warned_once_[kind] = true;
        msg = std::string( warn_prefix( kind ) ) + line;
        if( sup > 0 ) {
            msg += " (" + std::to_string( sup ) + " líneas iguales suprimidas en el intervalo anterior)";
        }
    }
    log( msg );
}

void admission_gate::count_reject_locked( NetReject code )
{
    switch( code ) {
        case NetReject::version:
            ++st_.rejected_version;
            break;
        case NetReject::ticket_malformed:
            ++st_.rejected_malformed;
            break;
        case NetReject::ticket_signature:
            ++st_.rejected_signature;
            break;
        case NetReject::ticket_expired:
            ++st_.rejected_expired;
            break;
        case NetReject::ticket_world:
            ++st_.rejected_world;
            break;
        case NetReject::banned:
            ++st_.rejected_banned;
            break;
        case NetReject::unavailable:
            ++st_.rejected_unavailable;
            break;
        case NetReject::server_full:
            ++st_.rejected_server_full;
            break;
        case NetReject::none:
        case NetReject::replaced:
            break;
    }
}

void admission_gate::send_ack( uint32_t client_id, bool accepted, NetReject code )
{
    NetHandshakeTicketAck a;
    std::memset( &a, 0, sizeof( a ) );
    a.header.type = NET_MSG_HANDSHAKE_TICKET_ACK;
    // Echo the client's handshake sequence (0 if it never sent one).
    auto it = conns_.find( client_id );
    a.header.sequence = it != conns_.end() ? it->second.sequence : 0;
    a.accepted = accepted ? 1 : 0;
    a.reject_code = code;
    a.player_id = accepted ? client_id : 0;
    // Fixed text only: nothing built at run time reaches the client.
    std::strncpy( a.reject_reason, net_reject_reason_text( code ), sizeof( a.reject_reason ) - 1 );
    server_.send_to( client_id, &a, sizeof( a ), true );
}

void admission_gate::close_conn( uint32_t client_id, NetReject reason )
{
    auto it = conns_.find( client_id );
    if( !server_.disconnect_client( client_id, static_cast<uint32_t>( reason ) ) ) {
        // The NetServer does not know this client (already gone): forget it.
        if( it != conns_.end() ) {
            if( it->second.state == conn_state::admitted ) {
                auto a = by_account_.find( it->second.account );
                if( a != by_account_.end() && a->second == client_id ) {
                    by_account_.erase( a );
                }
            }
            conns_.erase( it );
        }
        return;
    }
    if( it != conns_.end() ) {
        // `since` = start of the closing grace (tick() drops it after, with
        // this same code as the disconnect data).
        it->second.state = conn_state::closing;
        it->second.since = steady::now();
        it->second.reject_code = reason;
    }
}

void admission_gate::drop_conn( uint32_t client_id, NetReject reason )
{
    // NetServer::drop_client removes the client at once and calls
    // on_disconnect (-> on_net_disconnect, which may already erase the conn:
    // no iterator is held across this call).
    server_.drop_client( client_id, static_cast<uint32_t>( reason ) );
    conns_.erase( client_id );
}

void admission_gate::purge_used_tickets( int64_t now_unix )
{
    for( auto it = used_tickets_.begin(); it != used_tickets_.end(); ) {
        if( it->second <= now_unix ) {
            it = used_tickets_.erase( it );
        } else {
            ++it;
        }
    }
    std::lock_guard<std::mutex> lk( m_ );
    st_.used_tickets = used_tickets_.size();
}

bool admission_gate::deny( uint32_t client_id, NetReject code )
{
    auto it = conns_.find( client_id );
    if( it == conns_.end() || it->second.state != conn_state::admitted ) {
        return false;
    }
    const std::string account = it->second.account;
    const std::string character = it->second.character_id;
    auto a = by_account_.find( account );
    if( a != by_account_.end() && a->second == client_id ) {
        by_account_.erase( a );
    }
    send_ack( client_id, false, code );
    server_.set_client_authenticated( client_id, false );
    // closing: its later disconnection produces no `disconnected` event.
    it->second.state = conn_state::closing;
    {
        std::lock_guard<std::mutex> lk( m_ );
        ++st_.denied;
    }
    admission_event e;
    e.type = admission_event::kind::denied;
    e.client_id = client_id;
    e.account = account;
    e.character_id = character;
    e.code = code;
    events_.push_back( std::move( e ) );
    log( "cliente " + std::to_string( client_id ) + " negado tras admitirlo: " + net_reject_name( code ) +
         " (cuenta " + account + ")" );
    close_conn( client_id, code );
    return true;
}

void admission_gate::reject( uint32_t client_id, NetReject code, const std::string &detail,
                             const admission_result *from_worker )
{
    {
        std::lock_guard<std::mutex> lk( m_ );
        count_reject_locked( code );
    }
    send_ack( client_id, false, code );
    admission_event e;
    e.type = admission_event::kind::rejected;
    e.client_id = client_id;
    e.code = code;
    if( from_worker != nullptr ) {
        e.result = *from_worker;
        e.account = from_worker->account;
    }
    events_.push_back( std::move( e ) );
    if( from_worker != nullptr && code == NetReject::unavailable ) {
        // Database trouble: rate-limited like the other DB lines (the detail
        // went to the worker's own rate-limited warning).
        warn_db( warn_reject_db, "cliente " + std::to_string( client_id ) +
                 " rechazado: unavailable (fallo de BD en la admisión)" );
    } else {
        log( "cliente " + std::to_string( client_id ) + " rechazado: " + net_reject_name( code ) + " (" + detail +
             ")" );
    }
    close_conn( client_id, code );
}

void admission_gate::on_net_connect( const NetClientInfo &info )
{
    conn c;
    c.state = conn_state::awaiting;
    c.since = steady::now();
    c.address = info.address;
    conns_[info.id] = c;
    // Slot caps (Ruling 18): connections not admitted yet (awaiting,
    // pending, or rejected and still closing within closing_grace: they hold
    // an ENet peer), in total and per IP. The NEWEST connection (this one)
    // is dropped at once. Admitted connections being closed do not count.
    size_t total = 0;
    size_t same_ip = 0;
    for( const auto &kv : conns_ ) {
        // A never-admitted connection being closed still holds its ENet
        // peer until dropped (closing_grace): it counts too (Ruling 18, R1).
        if( kv.second.state == conn_state::awaiting || kv.second.state == conn_state::pending ||
            ( kv.second.state == conn_state::closing && !kv.second.was_admitted ) ) {
            ++total;
            same_ip += kv.second.address == info.address ? 1 : 0;
        }
    }
    const bool over_total = total > opt_.max_unadmitted;
    const bool over_ip = !over_total && same_ip > opt_.max_unadmitted_per_ip;
    if( !over_total && !over_ip ) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk( m_ );
        ++( over_total ? st_.capped_unadmitted : st_.capped_per_ip );
    }
    admission_event e;
    e.type = admission_event::kind::rejected;
    e.client_id = info.id;
    e.code = NetReject::server_full;
    events_.push_back( std::move( e ) );
    warn_db( warn_caps, "conexión " + std::to_string( info.id ) + " de " + info.address + " cerrada: " +
             ( over_total ? "tope de conexiones sin admitir (" + std::to_string( opt_.max_unadmitted ) + ")" :
               "tope de conexiones sin admitir por IP (" + std::to_string( opt_.max_unadmitted_per_ip ) + ")" ) );
    drop_conn( info.id, NetReject::server_full );
}

void admission_gate::on_net_disconnect( uint32_t client_id )
{
    auto it = conns_.find( client_id );
    if( it == conns_.end() ) {
        return;
    }
    if( it->second.state == conn_state::admitted ) {
        // Unregister only if this client is still THE connection of its
        // account (a replaced client is `closing` and the registry already
        // points to the newer one).
        auto a = by_account_.find( it->second.account );
        if( a != by_account_.end() && a->second == client_id ) {
            by_account_.erase( a );
        }
        admission_event e;
        e.type = admission_event::kind::disconnected;
        e.client_id = client_id;
        e.account = it->second.account;
        e.character_id = it->second.character_id;
        events_.push_back( std::move( e ) );
        log( "cliente " + std::to_string( client_id ) + " (cuenta " + it->second.account + ") desconectado" );
    }
    conns_.erase( it );
}

bool admission_gate::on_net_message( uint32_t client_id, const uint8_t *data, size_t len )
{
    auto it = conns_.find( client_id );
    const bool admitted = it != conns_.end() && it->second.state == conn_state::admitted;
    if( len < sizeof( NetHeader ) ) {
        if( admitted ) {
            return false;
        }
        std::lock_guard<std::mutex> lk( m_ );
        ++st_.ignored_unauthenticated;
        return true;
    }
    NetHeader hdr;
    std::memcpy( &hdr, data, sizeof( hdr ) );
    if( hdr.type == NET_MSG_HANDSHAKE_TICKET ) {
        handle_handshake( client_id, data, len );
        return true;
    }
    if( hdr.type == NetMsgType::PING || admitted ) {
        return false;
    }
    std::lock_guard<std::mutex> lk( m_ );
    ++st_.ignored_unauthenticated;
    return true;
}

void admission_gate::handle_handshake( uint32_t client_id, const uint8_t *data, size_t len )
{
    bool worker_alive = false;
    {
        std::lock_guard<std::mutex> lk( m_ );
        ++st_.handshakes;
        worker_alive = worker_alive_;
    }
    auto it = conns_.find( client_id );
    if( it == conns_.end() ) {
        // Not a connection the gate knows (never reported by on_net_connect,
        // or already dropped/forgotten, e.g. by a slot cap): ignored, so a
        // dropped client cannot re-create its entry.
        std::lock_guard<std::mutex> lk( m_ );
        ++st_.ignored_unauthenticated;
        return;
    }
    if( it->second.state != conn_state::awaiting ) {
        // No re-admission on the same connection (and nothing while one is
        // pending or the connection is closing).
        std::lock_guard<std::mutex> lk( m_ );
        ++st_.ignored_second_handshake;
        return;
    }
    {
        // The caller guarantees len >= sizeof( NetHeader ): echo its sequence.
        NetHeader h;
        std::memcpy( &h, data, sizeof( h ) );
        it->second.sequence = h.sequence;
    }
    if( stopped_ || !worker_alive ) {
        reject( client_id, NetReject::unavailable, "la puerta de admisión está parada", nullptr );
        return;
    }
    // Exact frame size BEFORE reading anything else.
    if( len != sizeof( NetHandshakeTicket ) ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.bad_frames;
        }
        reject( client_id, NetReject::ticket_malformed,
                "marco de " + std::to_string( len ) + " bytes (se esperan " + std::to_string( sizeof( NetHandshakeTicket ) ) +
                ")", nullptr );
        return;
    }
    NetHandshakeTicket hs;
    std::memcpy( &hs, data, sizeof( hs ) );
    if( hs.protocol_version != NET_PROTOCOL_VERSION_TICKET ) {
        const uint32_t v = hs.protocol_version;
        std::memset( &hs, 0, sizeof( hs ) );
        reject( client_id, NetReject::version, "protocol_version " + std::to_string( v ), nullptr );
        return;
    }
    // Never trust the NUL: bounded search inside the field.
    const void *nul = std::memchr( hs.ticket, 0, sizeof( hs.ticket ) );
    if( nul == nullptr ) {
        std::memset( &hs, 0, sizeof( hs ) );
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.bad_frames;
        }
        reject( client_id, NetReject::ticket_malformed, "campo ticket sin NUL", nullptr );
        return;
    }
    std::string ticket( hs.ticket, static_cast<size_t>( static_cast<const char *>( nul ) - hs.ticket ) );
    std::memset( &hs, 0, sizeof( hs ) );

    const int64_t now = opt_.clock ? opt_.clock() : wall_clock_now();
    ticket_payload payload;
    ticket_error e = ticket_error::malformed;
    try {
        e = verify_ticket( opt_.secret, ticket, now, opt_.world_id, payload );
    } catch( ... ) {
        // Only std::bad_alloc can escape verify_ticket.
        wipe( ticket );
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.verify_exceptions;
        }
        reject( client_id, NetReject::unavailable, "excepción al verificar el ticket", nullptr );
        return;
    }
    if( e == ticket_error::expired ) {
        // verify_ticket resets `out` on error: re-verify with an unbounded
        // clock to recover the SIGNED exp for the clock-skew log (pure, no
        // DB; only on this path).
        std::string skew = "margen desconocido (además es de otro mundo)";
        try {
            ticket_payload signed_payload;
            if( verify_ticket( opt_.secret, ticket, std::numeric_limits<int64_t>::min(), opt_.world_id,
                               signed_payload ) == ticket_error::ok ) {
                skew = "exp - now = " + std::to_string( saturating_sub( signed_payload.exp, now ) ) +
                       " s; si el ticket es recién emitido, el reloj del motor va adelantado respecto al del gateway";
            }
        } catch( ... ) {
            // Logging only.
        }
        wipe( ticket );
        reject( client_id, NetReject::ticket_expired, skew, nullptr );
        return;
    }
    // Single-use key: SHA-256 of the exact ticket string (only for a ticket
    // that verified; the ticket text itself is never kept).
    std::array<uint8_t, 32> digest{};
    bool digest_ok = false;
    if( e == ticket_error::ok ) {
        unsigned int md_len = 0;
        digest_ok = EVP_Digest( ticket.data(), ticket.size(), digest.data(), &md_len, EVP_sha256(), nullptr ) == 1 &&
                    md_len == digest.size();
    }
    wipe( ticket );
    switch( e ) {
        case ticket_error::ok:
            break;
        case ticket_error::malformed:
            reject( client_id, NetReject::ticket_malformed, "estructura o payload del ticket inválidos", nullptr );
            return;
        case ticket_error::bad_signature:
            reject( client_id, NetReject::ticket_signature, "firma del ticket inválida", nullptr );
            return;
        case ticket_error::wrong_world:
            reject( client_id, NetReject::ticket_world, "ticket de otro mundo", nullptr );
            return;
        case ticket_error::expired:
            return;
    }
    if( !digest_ok ) {
        reject( client_id, NetReject::unavailable, "no se pudo calcular el SHA-256 del ticket", nullptr );
        return;
    }
    // Ruling 17: a ticket is admitted (handed to the worker) at most once.
    if( used_tickets_.find( digest ) != used_tickets_.end() ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.replays_rejected;
        }
        reject( client_id, NetReject::ticket_signature, "ticket ya usado (repetición)", nullptr );
        return;
    }
    if( used_tickets_.size() >= opt_.max_used_tickets ) {
        purge_used_tickets( now );
        if( used_tickets_.size() >= opt_.max_used_tickets ) {
            reject( client_id, NetReject::server_full, "caché de tickets usados llena", nullptr );
            return;
        }
    }
    // Admitted cap, before any DB work (a replacement of the same account
    // does not count). Not burned: the ticket is not enqueued.
    if( by_account_.size() >= opt_.max_admitted && by_account_.find( payload.acc ) == by_account_.end() ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.rejected_admitted_cap;
        }
        reject( client_id, NetReject::server_full,
                "servidor lleno (" + std::to_string( opt_.max_admitted ) + " conexiones admitidas)", nullptr );
        return;
    }

    const int64_t margin = saturating_sub( payload.exp, now );
    const int64_t ticket_exp = payload.exp;
    if( margin < opt_.skew_warn_s || margin > opt_.future_warn_s ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.skew_warnings;
        }
        log( "AVISO desfase de reloj: cliente " + std::to_string( client_id ) + ", exp - now = " +
             std::to_string( margin ) + " s" + ( margin < opt_.skew_warn_s ?
                     " (< " + std::to_string( opt_.skew_warn_s ) +
                     " s): el reloj del motor va adelantado respecto al del gateway o el ticket llegó tarde" :
                     " (> " + std::to_string( opt_.future_warn_s ) + " s): el reloj del motor va retrasado respecto al del gateway" ) );
    }

    bool full = false;
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( queue_.size() >= opt_.max_pending ) {
            full = true;
        } else {
            admission_request rq;
            rq.client_id = client_id;
            rq.payload = std::move( payload );
            rq.now_unix = now;
            queue_.push_back( std::move( rq ) );
            ++st_.enqueued;
            st_.queued = queue_.size();
            st_.queue_high_water = std::max<uint64_t>( st_.queue_high_water, queue_.size() );
        }
    }
    if( full ) {
        reject( client_id, NetReject::server_full,
                "cola de admisión llena (" + std::to_string( opt_.max_pending ) + " pendientes)", nullptr );
        return;
    }
    cv_.notify_one();
    // Remembered once enqueued (a server_full rejection does not burn it).
    used_tickets_[digest] = ticket_exp;
    {
        std::lock_guard<std::mutex> lk( m_ );
        st_.used_tickets = used_tickets_.size();
    }
    it->second.state = conn_state::pending;
    it->second.since = steady::now();
}

void admission_gate::apply_result( admission_result &r )
{
    const uint32_t cid = r.client_id;
    auto it = conns_.find( cid );
    if( it == conns_.end() || it->second.state != conn_state::pending ) {
        // The client left, timed out or was stopped meanwhile. An `ok`
        // result may have created the row: it stays ('{}'), the next
        // admission of the account loads it.
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.results_discarded;
        }
        log( "resultado de admisión descartado: el cliente " + std::to_string( cid ) + " ya no espera (" +
             ( r.ok ? "admitido" : net_reject_name( r.code ) ) + ")" );
        return;
    }
    if( !r.ok ) {
        reject( cid, r.code, r.log_detail, &r );
        return;
    }
    // Admitted cap re-checked here (several requests of different accounts
    // may have been pending at once). The DB part already ran (the row may
    // have been created: it stays '{}' and is reused later).
    auto a = by_account_.find( r.account );
    if( a == by_account_.end() && by_account_.size() >= opt_.max_admitted ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.rejected_admitted_cap;
        }
        reject( cid, NetReject::server_full,
                "servidor lleno (" + std::to_string( opt_.max_admitted ) + " conexiones admitidas)", nullptr );
        return;
    }
    // One active connection per account: the NEWEST wins.
    if( a != by_account_.end() && a->second != cid ) {
        const uint32_t old = a->second;
        r.replaced_client_id = old;
        by_account_.erase( a );
        std::string old_character;
        auto oit = conns_.find( old );
        if( oit != conns_.end() ) {
            old_character = oit->second.character_id;
        }
        send_ack( old, false, NetReject::replaced );
        server_.set_client_authenticated( old, false );
        admission_event ev;
        ev.type = admission_event::kind::replaced;
        ev.client_id = old;
        ev.account = r.account;
        ev.character_id = old_character;
        ev.code = NetReject::replaced;
        events_.push_back( std::move( ev ) );
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.replaced;
        }
        log( "cliente " + std::to_string( old ) + " reemplazado por el cliente " + std::to_string( cid ) +
             " (cuenta " + r.account + "): aviso replaced y desconexión" );
        close_conn( old, NetReject::replaced );
    }
    it = conns_.find( cid );
    if( it == conns_.end() ) {
        return;
    }
    it->second.state = conn_state::admitted;
    it->second.was_admitted = true;
    it->second.since = steady::now();
    it->second.account = r.account;
    it->second.character_id = r.character_id;
    by_account_[r.account] = cid;
    server_.set_client_authenticated( cid, true );
    send_ack( cid, true, NetReject::none );
    {
        std::lock_guard<std::mutex> lk( m_ );
        ++st_.admitted;
    }
    log( "cliente " + std::to_string( cid ) + " admitido: cuenta " + r.account + ", " + r.log_detail +
         ", margen del ticket " + std::to_string( r.expiry_margin_s ) + " s" );
    admission_event ev;
    ev.type = admission_event::kind::admitted;
    ev.client_id = cid;
    ev.account = r.account;
    ev.character_id = r.character_id;
    ev.code = NetReject::none;
    ev.result = r;
    events_.push_back( std::move( ev ) );
}

std::vector<admission_event> admission_gate::tick()
{
    std::vector<admission_result> results;
    {
        std::lock_guard<std::mutex> lk( m_ );
        results.swap( results_ );
    }
    for( admission_result &r : results ) {
        apply_result( r );
    }
    // Expired entries of the single-use cache, at most once per wall second.
    const int64_t wall = opt_.clock ? opt_.clock() : wall_clock_now();
    if( wall != last_purge_s_ && !used_tickets_.empty() ) {
        last_purge_s_ = wall;
        purge_used_tickets( wall );
    }
    const steady::time_point now = steady::now();
    std::vector<uint32_t> idle;
    std::vector<uint32_t> slow;
    std::vector<uint32_t> stale_closing;
    for( const auto &kv : conns_ ) {
        if( kv.second.state == conn_state::awaiting && now - kv.second.since >= opt_.handshake_timeout ) {
            idle.push_back( kv.first );
        } else if( kv.second.state == conn_state::pending && now - kv.second.since >= opt_.admission_timeout ) {
            slow.push_back( kv.first );
        } else if( kv.second.state == conn_state::closing &&
                   now - kv.second.since >= ( kv.second.was_admitted ? opt_.admitted_close_grace : opt_.closing_grace ) ) {
            stale_closing.push_back( kv.first );
        }
    }
    // A closing peer that did not finish its graceful disconnection within
    // its grace (the ack/notice was queued and flushed long ago) is dropped
    // at once: a mute peer must not keep its ENet slot (R1). Silent: it was
    // already reported (rejected / replaced / denied / timed_out). The peer
    // gets the ORIGINAL code as the disconnect data (it may never have
    // processed the ack).
    for( const uint32_t id : stale_closing ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.closing_dropped;
        }
        auto c = conns_.find( id );
        const NetReject code = c != conns_.end() ? c->second.reject_code : NetReject::none;
        drop_conn( id, code );
    }
    for( const uint32_t id : idle ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.handshake_timeouts;
        }
        admission_event e;
        e.type = admission_event::kind::timed_out;
        e.client_id = id;
        e.code = NetReject::none;
        events_.push_back( std::move( e ) );
        log( "cliente " + std::to_string( id ) + ": sin handshake con ticket en " +
             std::to_string( opt_.handshake_timeout.count() ) + " ms; se cierra al instante" );
        // Immediate: nothing is queued for it, and a mute peer would hold its
        // ENet slot until ENet's own timeout with a graceful disconnection.
        // Disconnect data 0 (none): it never sent a handshake, so there is no
        // reject code to report (documented).
        drop_conn( id, NetReject::none );
    }
    for( const uint32_t id : slow ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.admission_timeouts;
        }
        send_ack( id, false, NetReject::unavailable );
        admission_event e;
        e.type = admission_event::kind::timed_out;
        e.client_id = id;
        e.code = NetReject::unavailable;
        events_.push_back( std::move( e ) );
        log( "cliente " + std::to_string( id ) + ": la admisión no terminó en " +
             std::to_string( opt_.admission_timeout.count() ) + " ms; unavailable" );
        close_conn( id, NetReject::unavailable );
    }
    std::vector<admission_event> out;
    out.swap( events_ );
    return out;
}

std::vector<admission_event> admission_gate::stop()
{
    if( stopped_ ) {
        std::vector<admission_event> out;
        out.swap( events_ );
        return out;
    }
    stopped_ = true;
    {
        std::lock_guard<std::mutex> lk( m_ );
        stop_worker_ = true;
    }
    cv_.notify_all();
    if( worker_.joinable() ) {
        worker_.join();
    }
    std::vector<admission_result> results;
    std::deque<admission_request> queued;
    {
        std::lock_guard<std::mutex> lk( m_ );
        results.swap( results_ );
        queued.swap( queue_ );
        worker_alive_ = false;
        in_flight_ = false;
        st_.queued = 0;
    }
    // Nothing is applied after stop(): every request still pending gets
    // `unavailable` (also a finished `ok` one: the server is going down).
    std::vector<uint32_t> pending;
    for( const auto &kv : conns_ ) {
        if( kv.second.state == conn_state::pending ) {
            pending.push_back( kv.first );
        }
    }
    for( const uint32_t id : pending ) {
        reject( id, NetReject::unavailable, "el servidor se detiene: admisión no aplicada", nullptr );
    }
    if( !results.empty() || !queued.empty() ) {
        log( "puerta de admisión detenida: " + std::to_string( results.size() ) + " resultados sin aplicar y " +
             std::to_string( queued.size() ) + " peticiones en cola respondidas unavailable" );
    }
    std::vector<admission_event> out;
    out.swap( events_ );
    return out;
}

bool admission_gate::is_admitted( uint32_t client_id ) const
{
    auto it = conns_.find( client_id );
    return it != conns_.end() && it->second.state == conn_state::admitted;
}

uint32_t admission_gate::client_of_account( const std::string &account ) const
{
    auto it = by_account_.find( account );
    return it == by_account_.end() ? 0 : it->second;
}

std::string admission_gate::account_of_client( uint32_t client_id ) const
{
    auto it = conns_.find( client_id );
    return it == conns_.end() || it->second.state != conn_state::admitted ? std::string() : it->second.account;
}

size_t admission_gate::registered_count() const
{
    return by_account_.size();
}

gate_stats admission_gate::stats() const
{
    std::lock_guard<std::mutex> lk( m_ );
    gate_stats s = st_;
    s.queued = queue_.size();
    s.in_flight = in_flight_;
    s.worker_alive = worker_alive_;
    return s;
}

// ---------------------------------------------------------------------------
// Worker thread
// ---------------------------------------------------------------------------

admission_result admission_gate::run_request( const admission_request &req, std::unique_ptr<server_db> &db,
        bool &have_fail, steady::time_point &last_fail )
{
    admission_result res;
    res.client_id = req.client_id;
    res.account = req.payload.acc;
    res.world = opt_.world_id;
    res.code = NetReject::unavailable;
    try {
        if( opt_.fault_injector ) {
            opt_.fault_injector( req );
        }
        if( !db ) {
            if( have_fail && steady::now() - last_fail < opt_.connect_retry ) {
                // A dead database is not hammered: answer at once.
                res.log_detail = "BD no disponible (reconexión aplazada)";
                warn_db( warn_connect, res.log_detail );
                return res;
            }
            {
                std::lock_guard<std::mutex> lk( m_ );
                ++st_.db_connect_attempts;
            }
            std::string err;
            db = server_db::connect( opt_.conninfo, err );
            if( !db ) {
                have_fail = true;
                last_fail = steady::now();
                const bool auth = looks_like_auth_failure( err );
                res.db_permanent = auth;
                res.log_detail = err;
                warn_db( auth ? warn_auth : warn_connect, err );
                return res;
            }
            have_fail = false;
        }
        uint64_t calls = 0;
        res = admit_db_part( *db, req.payload, opt_.world_id, req.now_unix, req.client_id, &calls );
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.db_parts_run;
            st_.repo_calls += calls;
            st_.audit_ok_rows += static_cast<uint64_t>( res.audit_ok_rows );
            st_.audit_rejected_rows += static_cast<uint64_t>( res.audit_rejected_rows );
            st_.audit_mismatch_rows += static_cast<uint64_t>( res.audit_mismatch_rows );
            if( !res.audit_ok ) {
                ++st_.audit_failures;
            }
        }
        if( !res.ok && res.code == NetReject::unavailable ) {
            warn_db( res.db_permanent ? warn_permanent : warn_transient, res.log_detail );
        } else if( !res.audit_ok ) {
            warn_db( warn_permanent, res.log_detail );
        }
    } catch( const worker_abort_for_test & ) {
        // TEST HOOK only (fault_injector): kill the worker through the
        // last-resort path of worker_main().
        throw;
    } catch( const std::exception &e ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.worker_errors;
        }
        res = admission_result();
        res.client_id = req.client_id;
        res.code = NetReject::unavailable;
        res.log_detail = std::string( "excepción en el hilo de admisión: " ) + e.what();
        log( res.log_detail );
    } catch( ... ) {
        {
            std::lock_guard<std::mutex> lk( m_ );
            ++st_.worker_errors;
        }
        res = admission_result();
        res.client_id = req.client_id;
        res.code = NetReject::unavailable;
        res.log_detail = "excepción desconocida en el hilo de admisión";
        log( res.log_detail );
    }
    return res;
}

void admission_gate::worker_main()
{
    // The gate's ONLY server_db, created and used on this thread only.
    std::unique_ptr<server_db> db;
    bool have_fail = false;
    steady::time_point last_fail;
    try {
        for( ;; ) {
            admission_request req;
            {
                std::unique_lock<std::mutex> lk( m_ );
                cv_.wait( lk, [this]() {
                    return stop_worker_ || !queue_.empty();
                } );
                if( stop_worker_ ) {
                    // What is still queued is answered by stop().
                    break;
                }
                req = std::move( queue_.front() );
                queue_.pop_front();
                in_flight_ = true;
                in_flight_client_ = req.client_id;
                st_.queued = queue_.size();
            }
            admission_result res = run_request( req, db, have_fail, last_fail );
            {
                std::lock_guard<std::mutex> lk( m_ );
                in_flight_ = false;
                in_flight_client_ = 0;
                results_.push_back( std::move( res ) );
            }
        }
    } catch( ... ) {
        // Last resort (only an allocation or a mutex failure can get here):
        // never terminate the process; handshakes are answered `unavailable`
        // from now on (worker_alive_ = false) and a request lost here is
        // answered by the admission timeout.
    }
    try {
        std::lock_guard<std::mutex> lk( m_ );
        worker_alive_ = false;
        in_flight_ = false;
    } catch( ... ) {
        // Nothing more can be done.
    }
}

} // namespace server_admission
