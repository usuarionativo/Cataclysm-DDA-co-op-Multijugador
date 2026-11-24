// --admission-selftest (I3, Task 9): the ticket handshake protocol, NetServer
// in ticket mode and the admission gate, against the REAL tables of cdda_test
// with the engine role. Only compiled into cataclysm-server with -DDB=ON
// (SERVER_DB_SOURCES). Does not boot the engine. The wire cases use a real
// NetServer on 127.0.0.1 (ephemeral UDP port) and NetTicketClient; the logic
// cases call the gate with fake client ids (a NetServer that is not started)
// or admit_db_part() directly with an injected clock.
//
// Launched by infra/engine-admission.sh (make -C infra engine-admission),
// which creates the throwaway accounts as the owner and passes, ONLY in the
// child's environment:
//   ADMTEST_ACCOUNT_IDS         10 normal account ids, comma-separated
//   ADMTEST_BANNED_ACCOUNT_ID   1 banned account id
//   ADMTEST_MISSING_ACCOUNT_ID  a canonical uuid that is NOT an account
//   ADMTEST_WORLD_ID            id of valle-muerto in cdda_test
//   ADMTEST_TOKEN               16 hex of this run
//   TICKET_SECRET               the PUBLIC test secret of the vectors file
// The selftest deletes nothing: the wrapper removes characters, audit rows
// and accounts and verifies the audit rows against the AUDIT-EXPECT line
// (the engine role cannot read audit_log).

#include "server_admission.h"

#include "net_protocol_ticket.h"
#include "net_server.h"
#include "net_ticket_client.h"
#include "server_characters.h"
#include "server_db.h"
#include "server_ticket.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <libpq-fe.h>

namespace
{

using server_admission::admission_event;
using server_admission::admission_gate;
using server_admission::admission_request;
using server_admission::admission_result;
using server_admission::gate_options;
using server_admission::gate_stats;

const char *const at_tag = "[admission-selftest]";

void at_line( const std::string &line )
{
    std::printf( "%s %s\n", at_tag, line.c_str() );
    std::fflush( stdout );
}

long long at_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

void at_sleep_ms( int ms )
{
    std::this_thread::sleep_for( std::chrono::milliseconds( ms ) );
}

int64_t wall_now()
{
    return static_cast<int64_t>( std::time( nullptr ) );
}

// A step that hangs ends the process with RESULT: FAIL.
class at_watchdog
{
    public:
        at_watchdog() {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        ~at_watchdog() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        at_watchdog( const at_watchdog & ) = delete;
        at_watchdog &operator=( const at_watchdog & ) = delete;

        void arm( int step, int seconds ) {
            step_.store( step );
            budget_s_.store( seconds );
            deadline_ms_.store( at_now_ms() + seconds * 1000LL );
        }
        void disarm() {
            deadline_ms_.store( 0 );
        }

    private:
        void run() {
            while( !stop_.load() ) {
                const long long deadline = deadline_ms_.load();
                if( deadline != 0 && at_now_ms() > deadline ) {
                    std::printf( "%s FAIL step %d: WATCHDOG: el paso no terminó en %d s (colgado); "
                                 "se aborta el proceso\nRESULT: FAIL\n", at_tag, step_.load(),
                                 budget_s_.load() );
                    std::fflush( stdout );
                    std::_Exit( 3 );
                }
                at_sleep_ms( 100 );
            }
        }

        std::atomic<bool> stop_{ false };
        std::atomic<int> step_{ 0 };
        std::atomic<int> budget_s_{ 0 };
        std::atomic<long long> deadline_ms_{ 0 };
        std::thread thread_;
};

int at_fail( int step, const std::string &reason )
{
    std::printf( "%s FAIL step %d: %s\nRESULT: FAIL\n", at_tag, step, reason.c_str() );
    std::fflush( stdout );
    return 1;
}

void at_ok( int step, const std::string &what )
{
    at_line( "OK step " + std::to_string( step ) + ": " + what );
}

std::string env_or_empty( const char *name )
{
    const char *v = std::getenv( name );
    return v == nullptr ? std::string() : std::string( v );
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
    static std::mt19937_64 gen( ( static_cast<uint64_t>( std::random_device()() ) << 32 ) ^
                                static_cast<uint64_t>( at_now_ms() ) );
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

// The same connection string as key='value' pairs with some keys replaced
// (the rest kept). Empty if it does not parse. Never printed.
std::string conninfo_with( const std::string &conninfo,
                           const std::vector<std::pair<std::string, std::string>> &replace )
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
        bool replaced = key == "hostaddr";
        for( const auto &kv : replace ) {
            replaced = replaced || kv.first == key;
        }
        if( o->val == nullptr || replaced ) {
            continue;
        }
        out += key + "=" + quote( o->val ) + " ";
    }
    PQconninfoFree( opts );
    for( const auto &kv : replace ) {
        out += kv.first + "=" + quote( kv.second ) + " ";
    }
    return out;
}

// Captured log lines of every gate (the log callback may run on any thread).
struct log_capture {
    std::mutex m;
    std::vector<std::string> lines;

    void add( const std::string &line ) {
        {
            std::lock_guard<std::mutex> lk( m );
            lines.push_back( line );
        }
        // The gate never logs secrets or tickets (step 11 checks it); the
        // lines are printed so a failing run can be diagnosed.
        std::printf( "%s LOG %s\n", at_tag, line.c_str() );
        std::fflush( stdout );
    }
    size_t size() {
        std::lock_guard<std::mutex> lk( m );
        return lines.size();
    }
    std::vector<std::string> snapshot() {
        std::lock_guard<std::mutex> lk( m );
        return lines;
    }
    // Lines from index `from` on that contain `needle`.
    size_t count_from( size_t from, const std::string &needle ) {
        std::lock_guard<std::mutex> lk( m );
        size_t n = 0;
        for( size_t i = from; i < lines.size(); ++i ) {
            if( lines[i].find( needle ) != std::string::npos ) {
                ++n;
            }
        }
        return n;
    }
};

// Every ticket this run generates (step 11: none may appear in the logs).
std::vector<std::string> g_tickets;
std::string g_secret;

std::string payload_json( const std::string &acc, const std::string &wld,
                          const std::optional<std::string> &chr, int64_t exp )
{
    return "{\"acc\":\"" + acc + "\",\"wld\":\"" + wld + "\",\"chr\":" +
           ( chr ? "\"" + *chr + "\"" : std::string( "null" ) ) + ",\"exp\":" + std::to_string( exp ) + "}";
}

// A valid exp that never repeats in this run: the payload has no jti, so two
// tickets of the same account with the same exp are IDENTICAL and the
// single-use cache would (correctly) reject the second one.
int64_t g_last_exp = 0;
int64_t valid_exp()
{
    g_last_exp = std::max( wall_now() + 30, g_last_exp + 1 );
    return g_last_exp;
}

std::string make_ticket( const std::string &acc, const std::string &wld,
                         const std::optional<std::string> &chr, int64_t exp )
{
    std::string t = ticket_sign_for_test( g_secret, payload_json( acc, wld, chr, exp ) );
    g_tickets.push_back( t );
    return t;
}

std::vector<uint8_t> ticket_frame( const std::string &ticket,
                                   uint32_t version = NET_PROTOCOL_VERSION_TICKET )
{
    NetHandshakeTicket hs;
    std::memset( &hs, 0, sizeof( hs ) );
    hs.header.type = NET_MSG_HANDSHAKE_TICKET;
    hs.header.sequence = 1;
    hs.protocol_version = version;
    std::memcpy( hs.ticket, ticket.data(), std::min( ticket.size(), sizeof( hs.ticket ) - 1 ) );
    const uint8_t *p = reinterpret_cast<const uint8_t *>( &hs );
    return std::vector<uint8_t>( p, p + sizeof( hs ) );
}

std::vector<uint8_t> player_state_frame( uint32_t player_id )
{
    NetPlayerState ps;
    std::memset( &ps, 0, sizeof( ps ) );
    ps.header.type = NetMsgType::PLAYER_STATE;
    ps.header.sequence = 7;
    ps.player_id = player_id;
    std::memcpy( ps.player_name, "admtest", 7 );
    ps.is_alive = 1;
    const uint8_t *p = reinterpret_cast<const uint8_t *>( &ps );
    return std::vector<uint8_t>( p, p + sizeof( ps ) );
}

NetClientInfo fake_info( uint32_t id )
{
    NetClientInfo info;
    info.id = id;
    info.address = "fake";
    return info;
}

std::string sgv_text( const std::optional<int> &v )
{
    return v ? std::to_string( *v ) : std::string( "NULL" );
}

template<class P>
bool wait_until( P pred, int timeout_ms )
{
    const long long deadline = at_now_ms() + timeout_ms;
    for( ;; ) {
        if( pred() ) {
            return true;
        }
        if( at_now_ms() > deadline ) {
            return false;
        }
        at_sleep_ms( 5 );
    }
}

struct raw_msg {
    uint32_t id = 0;
    uint8_t type = 0xff;
    size_t len = 0;
};

// The "main loop" of a test server: polls the NetServer and ticks the gate
// on ONE thread (the tick thread). The test thread only reads/writes the
// shared state through locked().
class tick_loop
{
    public:
        tick_loop( NetServer &srv, admission_gate *gate ) : srv_( srv ), gate_( gate ) {
            srv_.on_connect( [this]( const NetClientInfo & i ) {
                connects.push_back( i.id );
                if( gate_ != nullptr ) {
                    gate_->on_net_connect( i );
                }
            } );
            srv_.on_disconnect( [this]( uint32_t id ) {
                disconnects.push_back( id );
                if( gate_ != nullptr ) {
                    gate_->on_net_disconnect( id );
                }
            } );
            srv_.on_message( [this]( uint32_t id, const uint8_t *d, size_t len ) {
                raw_msg r;
                r.id = id;
                r.type = len > 0 ? d[0] : 0xff;
                r.len = len;
                raw.push_back( r );
                const bool consumed = gate_ != nullptr && gate_->on_net_message( id, d, len );
                if( !consumed ) {
                    game.push_back( r );
                }
            } );
        }
        ~tick_loop() {
            stop();
        }
        tick_loop( const tick_loop & ) = delete;
        tick_loop &operator=( const tick_loop & ) = delete;

        void start() {
            thread_ = std::thread( [this]() {
                run();
            } );
        }
        void stop() {
            stop_.store( true );
            if( thread_.joinable() ) {
                thread_.join();
            }
        }
        template<class F>
        auto locked( F &&f ) -> decltype( f() ) {
            std::lock_guard<std::mutex> lk( m_ );
            return f();
        }

        // Shared state: only under locked() (or from the tick thread).
        std::vector<admission_event> events;
        std::vector<uint32_t> connects;
        std::vector<uint32_t> disconnects;
        std::vector<raw_msg> raw;
        std::vector<raw_msg> game;
        double max_iteration_ms = 0.0;

    private:
        void run() {
            while( !stop_.load() ) {
                {
                    std::lock_guard<std::mutex> lk( m_ );
                    const long long t0 = at_now_ms();
                    srv_.poll( 0 );
                    if( gate_ != nullptr ) {
                        std::vector<admission_event> ev = gate_->tick();
                        for( admission_event &e : ev ) {
                            events.push_back( std::move( e ) );
                        }
                    }
                    max_iteration_ms = std::max( max_iteration_ms, static_cast<double>( at_now_ms() - t0 ) );
                }
                at_sleep_ms( 2 );
            }
        }

        NetServer &srv_;
        admission_gate *gate_;
        std::mutex m_;
        std::atomic<bool> stop_{ false };
        std::thread thread_;
};

// The newest event of a kind for a client (under the loop lock).
const admission_event *find_event( const std::vector<admission_event> &events, admission_event::kind k,
                                   uint32_t client_id )
{
    const admission_event *found = nullptr;
    for( const admission_event &e : events ) {
        if( e.type == k && e.client_id == client_id ) {
            found = &e;
        }
    }
    return found;
}

size_t count_events( const std::vector<admission_event> &events, admission_event::kind k,
                     uint32_t client_id )
{
    return static_cast<size_t>( std::count_if( events.begin(), events.end(),
    [&]( const admission_event & e ) {
        return e.type == k && e.client_id == client_id;
    } ) );
}

// Audit rows this run should have produced (the wrapper checks audit_log).
struct audit_tally {
    uint64_t ok = 0;
    uint64_t rejected = 0;
    uint64_t mismatch = 0;
    void add( const admission_result &r ) {
        ok += static_cast<uint64_t>( r.audit_ok_rows );
        rejected += static_cast<uint64_t>( r.audit_rejected_rows );
        mismatch += static_cast<uint64_t>( r.audit_mismatch_rows );
    }
    void add( const gate_stats &s ) {
        ok += s.audit_ok_rows;
        rejected += s.audit_rejected_rows;
        mismatch += s.audit_mismatch_rows;
    }
};

// Every acknowledgement a wire client received (step 13 checks them all).
std::vector<NetHandshakeTicketAck> g_acks;
// Every SQLSTATE a result carried (step 13: never 42501).
std::vector<std::string> g_sqlstates;
// Results of direct admit_db_part calls (counted into the audit tally).
audit_tally g_direct_audits;

void note_result( const admission_result &r )
{
    if( !r.sqlstate.empty() ) {
        g_sqlstates.push_back( r.sqlstate );
    }
}

std::string describe_ack( const NetHandshakeTicketAck &a )
{
    return std::string( "accepted=" ) + std::to_string( a.accepted ) + " code=" +
           net_reject_name( a.reject_code ) + " player_id=" + std::to_string( a.player_id ) + " reason='" +
           std::string( a.reject_reason, strnlen( a.reject_reason, sizeof( a.reject_reason ) ) ) + "'";
}

std::string describe_result( const admission_result &r )
{
    return std::string( "ok=" ) + ( r.ok ? "true" : "false" ) + " code=" + net_reject_name( r.code ) +
           " character=" + r.character_id + " created=" + ( r.created ? "true" : "false" ) +
           " chr_mismatch=" + ( r.chr_mismatch ? "true" : "false" ) + " audit_ok=" +
           ( r.audit_ok ? "true" : "false" ) + " sqlstate=" + r.sqlstate + " detail=" + r.log_detail;
}

// Connects a wire client with `ticket` and returns its ack (recorded).
bool wire_admit( NetTicketClient &c, uint16_t port, const std::string &ticket, NetHandshakeTicketAck &ack,
                 std::string &err )
{
    const bool got = c.connect( "127.0.0.1", port, ticket, 8000, ack, err );
    if( got ) {
        g_acks.push_back( ack );
    }
    return got;
}

// Sends a raw frame on a new connection and waits for the ticket ack and the
// server's disconnection. Returns a description of what went wrong (empty =
// the ack had `want` and the disconnect data was `want`).
std::string wire_expect_reject( uint16_t port, const std::vector<uint8_t> &frame, NetReject want )
{
    NetTicketClient c;
    std::string err;
    if( !c.open( "127.0.0.1", port, 5000, err ) ) {
        return "no conecta: " + err;
    }
    if( !c.send_raw( frame.data(), frame.size(), true ) ) {
        return "no se pudo enviar el marco";
    }
    NetHandshakeTicketAck ack;
    NetHandshakeAck legacy;
    std::memset( &ack, 0, sizeof( ack ) );
    std::memset( &legacy, 0, sizeof( legacy ) );
    const NetTicketClient::ack_kind k = c.wait_ack( 5000, ack, legacy );
    if( k != NetTicketClient::ack_kind::ticket ) {
        return k == NetTicketClient::ack_kind::legacy ? "llegó un ack legacy" : "sin respuesta en 5 s";
    }
    g_acks.push_back( ack );
    if( ack.accepted != 0 || ack.reject_code != want || ack.player_id != 0 ) {
        return std::string( "ack inesperado: " ) + describe_ack( ack ) + " (esperado " + net_reject_name( want ) + ")";
    }
    uint32_t data = 0;
    if( !c.wait_disconnect( 5000, data ) ) {
        return "el servidor no desconectó al cliente en 5 s";
    }
    if( data != static_cast<uint32_t>( want ) ) {
        return "dato de desconexión " + std::to_string( data ) + " != " + std::to_string( static_cast<int>( want ) );
    }
    return std::string();
}

struct char_row {
    bool found = false;
    std::string name;
    std::string data;
    bool sgv_null = false;
    std::string pos;
    std::string status;
    int version = -1;
    std::string account;
};

char_row read_char( server_db &db, const std::string &id )
{
    char_row row;
    const db_result r = db.query(
                            "select name, data::text, (savegame_version is null)::text, coalesce(pos_x::text, 'n') || ',' || "
                            "coalesce(pos_y::text, 'n') || ',' || coalesce(pos_z::text, 'n'), status, version::text, "
                            "account_id::text from characters where id = $1::uuid", { id } );
    if( !r.ok || r.rows.size() != 1 ) {
        return row;
    }
    row.found = true;
    row.name = r.value( 0, 0 );
    row.data = r.value( 0, 1 );
    row.sgv_null = r.value( 0, 2 ) == "true";
    row.pos = r.value( 0, 3 );
    row.status = r.value( 0, 4 );
    row.version = std::atoi( r.value( 0, 5 ).c_str() );
    row.account = r.value( 0, 6 );
    return row;
}

std::string row_text( const char_row &r )
{
    return r.found ? "name=" + r.name + " data=" + r.data + " sgv_null=" + ( r.sgv_null ? "true" : "false" ) +
           " pos=" + r.pos + " status=" + r.status + " version=" + std::to_string( r.version ) :
           std::string( "(no existe)" );
}

// alive / total characters of the account in the world; -1 on error.
std::pair<int, int> count_chars( server_db &db, const std::string &acc, const std::string &world )
{
    const db_result r = db.query( "select count(*) filter (where status = 'alive'), count(*) from characters "
                                  "where account_id = $1::uuid and world_id = $2::uuid", { acc, world } );
    if( !r.ok || r.rows.size() != 1 ) {
        return { -1, -1 };
    }
    return { std::atoi( r.value( 0, 0 ).c_str() ), std::atoi( r.value( 0, 1 ).c_str() ) };
}

ticket_payload payload_of( const std::string &acc, const std::string &wld,
                           const std::optional<std::string> &chr, int64_t exp )
{
    ticket_payload p;
    p.acc = acc;
    p.wld = wld;
    p.chr = chr;
    p.exp = exp;
    return p;
}

// Calls admit_db_part and records it (SQLSTATE + audit tally).
admission_result direct_admit( server_db &db, const ticket_payload &p, const std::string &world,
                               int64_t now, uint32_t client_id, uint64_t *calls = nullptr )
{
    admission_result r = server_admission::admit_db_part( db, p, world, now, client_id, calls );
    note_result( r );
    g_direct_audits.add( r );
    return r;
}

gate_options base_options( const std::string &url, const std::string &world, log_capture &cap )
{
    gate_options o;
    o.conninfo = url;
    o.secret = g_secret;
    o.world_id = world;
    o.log = [&cap]( const std::string & line ) {
        cap.add( line );
    };
    return o;
}

// Blocks the worker inside fault_injector until released.
struct worker_blocker {
    std::mutex m;
    std::condition_variable cv;
    int entries = 0;
    bool release = false;

    std::function<void( const admission_request & )> hook() {
        return [this]( const admission_request & ) {
            std::unique_lock<std::mutex> lk( m );
            ++entries;
            cv.notify_all();
            cv.wait( lk, [this]() {
                return release;
            } );
        };
    }
    bool wait_entries( int n, int timeout_ms ) {
        std::unique_lock<std::mutex> lk( m );
        return cv.wait_for( lk, std::chrono::milliseconds( timeout_ms ), [&]() {
            return entries >= n;
        } );
    }
    void open() {
        std::lock_guard<std::mutex> lk( m );
        release = true;
        cv.notify_all();
    }
    // Blocks the worker again from its next request on.
    void close() {
        std::lock_guard<std::mutex> lk( m );
        release = false;
    }
};

// Feeds a fake client's ticket handshake to a gate (no network).
void fake_submit( admission_gate &g, uint32_t id, const std::string &ticket )
{
    g.on_net_connect( fake_info( id ) );
    const std::vector<uint8_t> f = ticket_frame( ticket );
    g.on_net_message( id, f.data(), f.size() );
}

void collect( std::vector<admission_event> &into, std::vector<admission_event> &&from )
{
    for( admission_event &e : from ) {
        if( e.type == admission_event::kind::admitted || e.type == admission_event::kind::rejected ) {
            note_result( e.result );
        }
        into.push_back( std::move( e ) );
    }
}

int run_impl( int &step )
{
    using namespace server_characters;
    at_watchdog watchdog;
    std::string err;
    log_capture cap;
    audit_tally audits;

    // ---------------------------------------------------------------- 0
    step = 0;
    watchdog.arm( step, 30 );
    const std::string url = env_or_empty( "DATABASE_URL" );
    const std::vector<std::string> acc = split_commas( env_or_empty( "ADMTEST_ACCOUNT_IDS" ) );
    const std::string banned = env_or_empty( "ADMTEST_BANNED_ACCOUNT_ID" );
    const std::string missing = env_or_empty( "ADMTEST_MISSING_ACCOUNT_ID" );
    const std::string world = env_or_empty( "ADMTEST_WORLD_ID" );
    const std::string token = env_or_empty( "ADMTEST_TOKEN" );
    if( url.empty() ) {
        return at_fail( step, "falta DATABASE_URL (lanzar con make -C infra engine-admission)" );
    }
    g_secret = read_ticket_secret_from_env( &err );
    if( g_secret.empty() ) {
        return at_fail( step, "TICKET_SECRET: " + err );
    }
    bool fixtures_ok = acc.size() == 10 && is_canonical_uuid( banned ) && is_canonical_uuid( missing ) &&
                       is_canonical_uuid( world ) && token.size() == 16 &&
                       token.find_first_not_of( "0123456789abcdef" ) == std::string::npos;
    for( const std::string &a : acc ) {
        fixtures_ok = fixtures_ok && is_canonical_uuid( a ) && a != banned && a != missing;
    }
    if( !fixtures_ok ) {
        return at_fail( step, "ADMTEST_ACCOUNT_IDS (10 uuid), ADMTEST_BANNED_ACCOUNT_ID, ADMTEST_MISSING_ACCOUNT_ID, "
                        "ADMTEST_WORLD_ID o ADMTEST_TOKEN ausentes o inválidos (los crea infra/engine-admission.sh)" );
    }
    std::unique_ptr<server_db> dbt = server_db::connect( url, err );
    if( !dbt ) {
        return at_fail( step, "no conecta con la base: " + err );
    }
    {
        const db_result r = dbt->query( "select current_user::text, current_database()::text, "
                                        "(select rolsuper from pg_roles where rolname = current_user)::text" );
        if( !r.ok || r.rows.size() != 1 ) {
            return at_fail( step, "consulta de sesión: SQLSTATE " + r.sqlstate + ": " + r.error );
        }
        if( r.value( 0, 0 ) != "cdda_engine" || r.value( 0, 2 ) != "false" ) {
            return at_fail( step, "el rol es '" + r.value( 0, 0 ) + "' (superusuario=" + r.value( 0, 2 ) +
                            "): se exige cdda_engine sin superusuario" );
        }
        if( r.value( 0, 1 ) != "cdda_test" ) {
            return at_fail( step, "la base es '" + r.value( 0, 1 ) + "': este autotest solo corre en cdda_test" );
        }
    }
    for( const std::string &a : acc ) {
        if( count_chars( *dbt, a, world ).second != 0 ) {
            return at_fail( step, "la cuenta desechable " + a + " ya tiene personajes" );
        }
    }
    {
        const gate_options defaults;
        if( defaults.handshake_timeout != std::chrono::milliseconds( 5000 ) || defaults.max_pending != 64 ) {
            return at_fail( step, "valores por defecto: handshake_timeout=" +
                            std::to_string( defaults.handshake_timeout.count() ) + " ms max_pending=" +
                            std::to_string( defaults.max_pending ) + " (se exigen 5000 ms y 64)" );
        }
        for( int c = 0; c <= 9; ++c ) {
            const size_t n = std::strlen( net_reject_reason_text( static_cast<NetReject>( c ) ) );
            if( n > 63 ) {
                return at_fail( step, std::string( "reject_reason de " ) +
                                net_reject_name( static_cast<NetReject>( c ) ) + " mide " + std::to_string( n ) + " > 63" );
            }
        }
    }
    // The main server: real NetServer on loopback, ephemeral port, its gate
    // (default timeouts) and the tick thread.
    NetServer srv;
    if( !srv.start( 0, 32, "127.0.0.1" ) ) {
        return at_fail( step, "NetServer no arranca en 127.0.0.1 (puerto efímero)" );
    }
    const uint16_t port = srv.bound_port();
    admission_gate gate( srv, base_options( url, world, cap ) );
    if( !gate.start( err ) ) {
        return at_fail( step, "admission_gate::start: " + err );
    }
    if( !srv.ticket_mode() ) {
        return at_fail( step, "admission_gate::start no puso el NetServer en modo ticket" );
    }
    tick_loop loop( srv, &gate );
    loop.start();
    at_ok( step, "cdda_engine (no superusuario) en cdda_test; 10 cuentas + baneada + inexistente; NetServer en "
           "127.0.0.1:" + std::to_string( port ) + " en modo ticket con la puerta (5000 ms, cola 64); reject_reason <= 63" );

    // ---------------------------------------------------------------- 1
    step = 1;
    watchdog.arm( step, 40 );
    NetTicketClient c1;
    NetHandshakeTicketAck ack1;
    if( !wire_admit( c1, port, make_ticket( acc[0], world, std::nullopt, valid_exp() ), ack1, err ) ) {
        return at_fail( step, "sin respuesta al handshake con ticket válido: " + err );
    }
    if( ack1.accepted != 1 || ack1.reject_code != NetReject::none || ack1.player_id == 0 ) {
        return at_fail( step, "ticket válido de una cuenta sin personaje no admitido: " + describe_ack( ack1 ) );
    }
    if( ack1.header.sequence != 1 ) {
        // NetTicketClient numbers its first message 1: the ack echoes it.
        return at_fail( step, "el ack no repite header.sequence del handshake (1): " +
                        std::to_string( ack1.header.sequence ) );
    }
    const uint32_t pid1 = ack1.player_id;
    admission_result r1;
    if( !wait_until( [&]() {
    return loop.locked( [&]() {
            const admission_event *e = find_event( loop.events, admission_event::kind::admitted, pid1 );
            if( e != nullptr ) {
                r1 = e->result;
            }
            return e != nullptr;
        } );
    }, 3000 ) ) {
        return at_fail( step, "no hay evento admitted para el cliente " + std::to_string( pid1 ) );
    }
    const std::string c0 = r1.character_id;
    const char_row row0 = read_char( *dbt, c0 );
    const std::string want_name = "Superviviente-" + acc[0].substr( 0, 8 );
    if( !r1.created || r1.account != acc[0] || !is_canonical_uuid( c0 ) || r1.character.data != "{}" ||
        r1.character.savegame_version.has_value() || r1.character.name != want_name ) {
        return at_fail( step, "resultado de admisión inesperado: " + describe_result( r1 ) + " name=" +
                        r1.character.name + " data=" + r1.character.data + " sgv=" +
                        sgv_text( r1.character.savegame_version ) );
    }
    if( !row0.found || row0.name != want_name || row0.data != "{}" || !row0.sgv_null || row0.pos != "0,0,0" ||
        row0.status != "alive" || row0.account != acc[0] ) {
        return at_fail( step, "fila creada inesperada: " + row_text( row0 ) );
    }
    if( count_chars( *dbt, acc[0], world ) != std::make_pair( 1, 1 ) ) {
        return at_fail( step, "la cuenta debía tener exactamente 1 personaje (vivo)" );
    }
    {
        const bool reg = loop.locked( [&]() {
            return gate.client_of_account( acc[0] ) == pid1 && gate.is_admitted( pid1 ) &&
                   srv.is_client_authenticated( pid1 );
        } );
        if( !reg ) {
            return at_fail( step, "el cliente admitido no quedó registrado/autenticado" );
        }
        // Positive control of step 8: an ADMITTED client's PLAYER_STATE is delivered.
        const std::vector<uint8_t> ps = player_state_frame( pid1 );
        c1.send_raw( ps.data(), ps.size(), true );
        if( !wait_until( [&]() {
        return loop.locked( [&]() {
                return std::any_of( loop.game.begin(), loop.game.end(), [&]( const raw_msg & m ) {
                    return m.id == pid1 && m.type == static_cast<uint8_t>( NetMsgType::PLAYER_STATE );
                } );
            } );
        }, 3000 ) ) {
            return at_fail( step, "el PLAYER_STATE de un cliente admitido no llegó al bucle del juego" );
        }
    }
    at_ok( step, "ticket válido sin personaje -> ack accepted=1 player_id=" + std::to_string( pid1 ) + "; fila " + c0 +
           " name=" + want_name + " data='{}' savegame_version NULL pos 0,0,0 created=true; registrado y autenticado; "
           "su PLAYER_STATE llega al juego" );

    // ---------------------------------------------------------------- 2
    step = 2;
    watchdog.arm( step, 40 );
    NetTicketClient c2;
    NetHandshakeTicketAck ack2;
    if( !wire_admit( c2, port, make_ticket( acc[0], world, c0, valid_exp() ), ack2, err ) ) {
        return at_fail( step, "sin respuesta al segundo ticket: " + err );
    }
    if( ack2.accepted != 1 || ack2.player_id == 0 || ack2.player_id == pid1 ) {
        return at_fail( step, "segundo ticket de la misma cuenta no admitido: " + describe_ack( ack2 ) );
    }
    const uint32_t pid2 = ack2.player_id;
    admission_result r2;
    if( !wait_until( [&]() {
    return loop.locked( [&]() {
            const admission_event *e = find_event( loop.events, admission_event::kind::admitted, pid2 );
            if( e != nullptr ) {
                r2 = e->result;
            }
            return e != nullptr;
        } );
    }, 3000 ) ) {
        return at_fail( step, "no hay evento admitted del segundo cliente" );
    }
    if( r2.created || r2.character_id != c0 || r2.replaced_client_id != pid1 ) {
        return at_fail( step, "el segundo debía admitir la MISMA fila con created=false y reemplazar a " +
                        std::to_string( pid1 ) + ": " + describe_result( r2 ) + " replaced=" +
                        std::to_string( r2.replaced_client_id ) );
    }
    {
        NetHandshakeTicketAck notice;
        NetHandshakeAck legacy;
        std::memset( &notice, 0, sizeof( notice ) );
        if( c1.wait_ack( 5000, notice, legacy ) != NetTicketClient::ack_kind::ticket ) {
            return at_fail( step, "el primer cliente no recibió el aviso replaced" );
        }
        g_acks.push_back( notice );
        if( notice.accepted != 0 || notice.reject_code != NetReject::replaced ) {
            return at_fail( step, "aviso al primer cliente inesperado: " + describe_ack( notice ) );
        }
        uint32_t data = 0;
        if( !c1.wait_disconnect( 5000, data ) || data != static_cast<uint32_t>( NetReject::replaced ) ) {
            return at_fail( step, "el primer cliente no fue desconectado con el motivo replaced (dato " +
                            std::to_string( data ) + ")" );
        }
    }
    // The old client's disconnection reaches the gate later: it must NOT
    // unregister the newer connection.
    if( !wait_until( [&]() {
    return loop.locked( [&]() {
            return !srv.has_client( pid1 );
        } );
    }, 5000 ) ) {
        return at_fail( step, "el servidor no terminó de desconectar al cliente reemplazado" );
    }
    at_sleep_ms( 100 );
    {
        std::string why;
        loop.locked( [&]() {
            if( gate.client_of_account( acc[0] ) != pid2 ) {
                why = "la cuenta ya no apunta al cliente nuevo (" + std::to_string( gate.client_of_account( acc[0] ) ) + ")";
            } else if( !gate.is_admitted( pid2 ) || !srv.is_client_authenticated( pid2 ) ) {
                why = "el cliente nuevo dejó de estar admitido/autenticado";
            } else if( gate.registered_count() != 1 ) {
                why = "conexiones registradas = " + std::to_string( gate.registered_count() ) + " (se esperaba 1)";
            } else if( count_events( loop.events, admission_event::kind::replaced, pid1 ) != 1 ) {
                why = "eventos replaced del cliente viejo = " +
                      std::to_string( count_events( loop.events, admission_event::kind::replaced, pid1 ) );
            } else if( count_events( loop.events, admission_event::kind::disconnected, pid1 ) != 0 ) {
                why = "el cliente reemplazado produjo un evento disconnected (solo se esperaba replaced)";
            }
            return 0;
        } );
        if( !why.empty() ) {
            return at_fail( step, why );
        }
    }
    if( count_chars( *dbt, acc[0], world ) != std::make_pair( 1, 1 ) ) {
        return at_fail( step, "tras la segunda admisión la cuenta debía seguir con 1 personaje" );
    }
    // Positive control of the unregister logic: the registered client leaves.
    c2.disconnect( 2000 );
    if( !wait_until( [&]() {
    return loop.locked( [&]() {
            return count_events( loop.events, admission_event::kind::disconnected, pid2 ) == 1 &&
                   gate.client_of_account( acc[0] ) == 0;
        } );
    }, 5000 ) ) {
        return at_fail( step, "la desconexión del cliente registrado no lo quitó del registro (o sin evento)" );
    }
    at_ok( step, "segundo ticket de la misma cuenta -> misma fila created=false; el primero recibió replaced y fue "
           "desconectado (dato 9); su desconexión posterior no quitó al nuevo; 1 conexión registrada; al irse el "
           "nuevo -> evento disconnected y registro vacío" );

    // ---------------------------------------------------------------- 3
    step = 3;
    watchdog.arm( step, 90 );
    {
        const gate_stats before = gate.stats();
        const int64_t now = wall_now();
        const std::string good = make_ticket( acc[1], world, std::nullopt, valid_exp() );
        std::string tampered = make_ticket( acc[1], world, std::nullopt, valid_exp() );
        const size_t dot = tampered.find( '.' );
        char &sc = tampered[dot + 5];
        sc = sc == 'A' ? 'B' : 'A';
        std::vector<uint8_t> oversized = ticket_frame( good );
        oversized.push_back( 0 );
        std::vector<uint8_t> undersized = ticket_frame( good );
        undersized.resize( 100 );
        std::vector<uint8_t> unterminated = ticket_frame( good );
        std::memset( unterminated.data() + sizeof( NetHeader ) + sizeof( uint32_t ), 'A', NET_TICKET_FIELD_BYTES );
        struct bad_case {
            const char *name;
            std::vector<uint8_t> frame;
            NetReject want;
        };
        const std::vector<bad_case> cases = {
            { "expirado", ticket_frame( make_ticket( acc[1], world, std::nullopt, now - 10 ) ), NetReject::ticket_expired },
            { "justo en exp", ticket_frame( make_ticket( acc[1], world, std::nullopt, now ) ), NetReject::ticket_expired },
            { "otro mundo", ticket_frame( make_ticket( acc[1], random_uuid(), std::nullopt, valid_exp() ) ), NetReject::ticket_world },
            { "firma manipulada", ticket_frame( tampered ), NetReject::ticket_signature },
            { "malformado", ticket_frame( "esto-no-es-un-ticket" ), NetReject::ticket_malformed },
            { "marco de 1035 bytes", oversized, NetReject::ticket_malformed },
            { "marco de 100 bytes", undersized, NetReject::ticket_malformed },
            { "campo sin NUL", unterminated, NetReject::ticket_malformed },
            { "versión 1", ticket_frame( good, 1 ), NetReject::version },
        };
        for( const bad_case &bc : cases ) {
            const std::string why = wire_expect_reject( port, bc.frame, bc.want );
            if( !why.empty() ) {
                return at_fail( step, std::string( bc.name ) + ": " + why );
            }
        }
        const gate_stats after = gate.stats();
        if( after.enqueued != before.enqueued || after.db_parts_run != before.db_parts_run ||
            after.repo_calls != before.repo_calls || after.db_connect_attempts != before.db_connect_attempts ) {
            return at_fail( step, "los tickets inválidos tocaron la BD: enqueued " + std::to_string( before.enqueued ) +
                            "->" + std::to_string( after.enqueued ) + ", db_parts " + std::to_string( before.db_parts_run ) +
                            "->" + std::to_string( after.db_parts_run ) + ", repo_calls " +
                            std::to_string( before.repo_calls ) + "->" + std::to_string( after.repo_calls ) );
        }
        if( after.bad_frames - before.bad_frames != 3 ) {
            return at_fail( step, "bad_frames +" + std::to_string( after.bad_frames - before.bad_frames ) +
                            " (se esperaban 3: 1035, 100 y sin NUL)" );
        }
        // Positive control: a valid ticket DOES reach the database.
        NetTicketClient cg;
        NetHandshakeTicketAck ackg;
        if( !wire_admit( cg, port, good, ackg, err ) || ackg.accepted != 1 ) {
            return at_fail( step, "control positivo: el ticket válido no fue admitido: " + err + " " + describe_ack( ackg ) );
        }
        const gate_stats ctl = gate.stats();
        if( ctl.enqueued != after.enqueued + 1 || ctl.db_parts_run != after.db_parts_run + 1 ||
            ctl.repo_calls < after.repo_calls + 3 ) {
            return at_fail( step, "control positivo: contadores sin cambio (enqueued " + std::to_string( ctl.enqueued ) +
                            ", db_parts " + std::to_string( ctl.db_parts_run ) + ", repo_calls " +
                            std::to_string( ctl.repo_calls ) + ")" );
        }
        cg.disconnect( 1000 );
    }
    at_ok( step, "expirado, justo en exp, otro mundo, firma manipulada, malformado, marco de 1035 y 100 bytes, campo "
           "sin NUL y versión 1 -> códigos exactos y desconexión, CERO peticiones/llamadas a la BD; control: el "
           "ticket válido sí pasa por la BD (+1 petición, >= 3 llamadas)" );

    // ---------------------------------------------------------------- 4
    step = 4;
    watchdog.arm( step, 40 );
    {
        NetTicketClient cb;
        NetHandshakeTicketAck ab;
        if( !wire_admit( cb, port, make_ticket( banned, world, std::nullopt, valid_exp() ), ab, err ) ) {
            return at_fail( step, "cuenta baneada: sin respuesta: " + err );
        }
        if( ab.accepted != 0 || ab.reject_code != NetReject::banned ) {
            return at_fail( step, "cuenta baneada: " + describe_ack( ab ) + " (se esperaba banned)" );
        }
        NetTicketClient cm;
        NetHandshakeTicketAck am;
        if( !wire_admit( cm, port, make_ticket( missing, world, std::nullopt, valid_exp() ), am, err ) ) {
            return at_fail( step, "cuenta inexistente: sin respuesta: " + err );
        }
        if( am.accepted != 0 || am.reject_code != NetReject::ticket_signature ) {
            return at_fail( step, "cuenta inexistente: " + describe_ack( am ) + " (se esperaba ticket_signature)" );
        }
        const int64_t now = wall_now();
        const admission_result db_b = direct_admit( *dbt, payload_of( banned, world, std::nullopt, now + 60 ), world, now, 9001 );
        const admission_result db_m = direct_admit( *dbt, payload_of( missing, world, std::nullopt, now + 60 ), world, now, 9002 );
        const admission_result db_ok = direct_admit( *dbt, payload_of( acc[1], world, std::nullopt, now + 60 ), world, now, 9003 );
        if( db_b.ok || db_b.code != NetReject::banned ) {
            return at_fail( step, "admit_db_part(baneada): " + describe_result( db_b ) );
        }
        if( db_m.ok || db_m.code != NetReject::ticket_signature ) {
            return at_fail( step, "admit_db_part(inexistente): " + describe_result( db_m ) );
        }
        if( !db_ok.ok || db_ok.code != NetReject::none ) {
            return at_fail( step, "control positivo admit_db_part(cuenta normal): " + describe_result( db_ok ) );
        }
        if( count_chars( *dbt, banned, world ).second != 0 || count_chars( *dbt, missing, world ).second != 0 ) {
            return at_fail( step, "se creó un personaje para la cuenta baneada o la inexistente" );
        }
    }
    at_ok( step, "baneada -> banned; uuid sin cuenta -> ticket_signature (código grueso elegido); ni por la red ni "
           "por admit_db_part se crea personaje; control: la cuenta normal se admite" );

    // ---------------------------------------------------------------- 5
    step = 5;
    watchdog.arm( step, 90 );
    {
        const std::string down_url = conninfo_with( url, { { "host", "127.0.0.1" }, { "port", "1" } } );
        if( down_url.empty() ) {
            return at_fail( step, "no se pudo construir la conexión a un puerto cerrado" );
        }
        NetServer srv5;
        if( !srv5.start( 0, 8, "127.0.0.1" ) ) {
            return at_fail( step, "NetServer del paso 5 no arranca" );
        }
        gate_options o5 = base_options( down_url, world, cap );
        o5.connect_retry = std::chrono::milliseconds( 30000 );
        admission_gate gate5( srv5, o5 );
        if( !gate5.start( err ) ) {
            return at_fail( step, "gate5.start: " + err );
        }
        tick_loop loop5( srv5, &gate5 );
        loop5.start();
        const uint16_t port5 = srv5.bound_port();
        NetTicketClient cd;
        NetHandshakeTicketAck ad;
        const long long t0 = at_now_ms();
        if( !wire_admit( cd, port5, make_ticket( acc[1], world, std::nullopt, valid_exp() ), ad, err ) ) {
            return at_fail( step, "BD caída: sin respuesta en 8 s: " + err );
        }
        const long long answer_ms = at_now_ms() - t0;
        if( ad.accepted != 0 || ad.reject_code != NetReject::unavailable ) {
            return at_fail( step, "BD caída: " + describe_ack( ad ) + " (se esperaba unavailable, nunca malformed)" );
        }
        const uint64_t attempts1 = gate5.stats().db_connect_attempts;
        NetTicketClient cd2;
        NetHandshakeTicketAck ad2;
        if( !wire_admit( cd2, port5, make_ticket( acc[1], world, std::nullopt, valid_exp() ), ad2, err ) ||
            ad2.reject_code != NetReject::unavailable ) {
            return at_fail( step, "BD caída (segunda petición): " + err + " " + describe_ack( ad2 ) );
        }
        const uint64_t attempts2 = gate5.stats().db_connect_attempts;
        // Ticket verification needs no database: exact codes while it is down.
        const int64_t now = wall_now();
        const std::vector<std::pair<std::vector<uint8_t>, NetReject>> bad = {
            { ticket_frame( make_ticket( acc[1], world, std::nullopt, now - 5 ) ), NetReject::ticket_expired },
            { ticket_frame( make_ticket( acc[1], random_uuid(), std::nullopt, valid_exp() ) ), NetReject::ticket_world },
            { ticket_frame( "x.y.z" ), NetReject::ticket_malformed },
            { ticket_frame( ticket_sign_for_test( "otro-secreto-de-prueba-de-32-bytes-o-mas!!", payload_json( acc[1], world, std::nullopt, now + 60 ) ) ), NetReject::ticket_signature },
        };
        for( const auto &b : bad ) {
            const std::string why = wire_expect_reject( port5, b.first, b.second );
            if( !why.empty() ) {
                return at_fail( step, std::string( "con la BD caída, " ) + net_reject_name( b.second ) + ": " + why );
            }
        }
        const gate_stats s5 = gate5.stats();
        const double max_ms = loop5.locked( [&]() {
            return loop5.max_iteration_ms;
        } );
        loop5.stop();
        audits.add( gate5.stats() );
        gate5.stop();
        if( attempts1 < 1 || attempts2 != attempts1 || s5.db_connect_attempts != attempts1 ) {
            return at_fail( step, "intentos de conexión: " + std::to_string( attempts1 ) + " / " +
                            std::to_string( attempts2 ) + " / " + std::to_string( s5.db_connect_attempts ) +
                            " (se esperaba >= 1 y sin más: la segunda petición se aplaza y los tickets malos no conectan)" );
        }
        if( max_ms >= 1000.0 ) {
            return at_fail( step, "una iteración del bucle (poll + tick) tardó " + std::to_string( max_ms ) +
                            " ms con la BD caída (>= 1000)" );
        }
        // Wrong password: distinct (and rate-limited) log line, unavailable.
        const std::string wrong_pw = "admtestWRONG" + token;
        const std::string pw_url = conninfo_with( url, { { "password", wrong_pw } } );
        NetServer dummy_pw;
        gate_options opw = base_options( pw_url, world, cap );
        opw.connect_retry = std::chrono::milliseconds( 0 );
        admission_gate gpw( dummy_pw, opw );
        if( !gpw.start( err ) ) {
            return at_fail( step, "gpw.start: " + err );
        }
        const size_t log_from = cap.size();
        std::vector<admission_event> evpw;
        for( uint32_t id = 50001; id <= 50003; ++id ) {
            gpw.on_net_connect( fake_info( id ) );
            const std::vector<uint8_t> f = ticket_frame( make_ticket( acc[1], world, std::nullopt, valid_exp() ) );
            gpw.on_net_message( id, f.data(), f.size() );
            if( !wait_until( [&]() {
            collect( evpw, gpw.tick() );
                return count_events( evpw, admission_event::kind::rejected, id ) == 1;
            }, 15000 ) ) {
                return at_fail( step, "contraseña errónea: sin respuesta para el cliente " + std::to_string( id ) );
            }
            const admission_event *e = find_event( evpw, admission_event::kind::rejected, id );
            if( e->code != NetReject::unavailable ) {
                return at_fail( step, std::string( "contraseña errónea: código " ) + net_reject_name( e->code ) );
            }
        }
        const size_t cred_lines = cap.count_from( log_from, "credenciales" );
        const gate_stats spw = gpw.stats();
        audits.add( spw );
        gpw.stop();
        if( spw.db_connect_attempts != 3 || cred_lines != 1 ) {
            return at_fail( step, "contraseña errónea: intentos=" + std::to_string( spw.db_connect_attempts ) +
                            " (se esperaban 3) líneas 'credenciales'=" + std::to_string( cred_lines ) +
                            " (se esperaba 1: distinta y limitada)" );
        }
        for( const std::string &l : cap.snapshot() ) {
            if( l.find( wrong_pw ) != std::string::npos || l.find( "postgresql://" ) != std::string::npos ) {
                return at_fail( step, "una línea de log contiene la contraseña o la cadena de conexión" );
            }
        }
        at_ok( step, "BD caída (127.0.0.1:1) -> unavailable en " + std::to_string( answer_ms ) + " ms, la segunda "
               "petición se aplaza sin reconectar (intentos=" + std::to_string( attempts1 ) + "); expirado/otro mundo/"
               "malformado/firma con la BD caída -> códigos exactos; iteración máxima del tick " +
               std::to_string( static_cast<int>( max_ms ) ) + " ms (< 1000); contraseña errónea -> unavailable con "
               "UNA línea 'credenciales' para 3 intentos y sin la contraseña en el log" );
    }

    // ---------------------------------------------------------------- 6
    step = 6;
    watchdog.arm( step, 40 );
    {
        const int64_t now = wall_now();
        const admission_result a = direct_admit( *dbt, payload_of( acc[2], world, std::nullopt, now + 60 ), world, now, 9101 );
        if( !a.ok || !a.created ) {
            return at_fail( step, "primera admisión de la cuenta: " + describe_result( a ) );
        }
        const char_row before = read_char( *dbt, a.character_id );
        const std::string hint = random_uuid();
        const admission_result b = direct_admit( *dbt, payload_of( acc[2], world, hint, now + 60 ), world, now, 9102 );
        if( !b.ok || b.character_id != a.character_id || b.created || !b.chr_mismatch || !b.audit_ok ||
            b.audit_mismatch_rows != 1 ) {
            return at_fail( step, "chr del ticket distinto del vivo: debía admitirse la fila de la BD y auditarse: " +
                            describe_result( b ) + " audit_mismatch_rows=" + std::to_string( b.audit_mismatch_rows ) );
        }
        const char_row after = read_char( *dbt, a.character_id );
        if( row_text( before ) != row_text( after ) || count_chars( *dbt, acc[2], world ) != std::make_pair( 1, 1 ) ) {
            return at_fail( step, "la fila cambió o hay otro personaje: antes " + row_text( before ) + " después " +
                            row_text( after ) );
        }
        const admission_result c = direct_admit( *dbt, payload_of( acc[2], world, a.character_id, now + 60 ), world, now, 9103 );
        if( !c.ok || c.chr_mismatch || c.audit_mismatch_rows != 0 || c.character_id != a.character_id ) {
            return at_fail( step, "control: chr igual al vivo no debía marcar discrepancia: " + describe_result( c ) );
        }
        // chr pointing to a character that died meanwhile.
        const admission_result d = direct_admit( *dbt, payload_of( acc[3], world, std::nullopt, now + 60 ), world, now, 9104 );
        if( !d.ok || !d.created ) {
            return at_fail( step, "personaje de la cuenta del caso muerto: " + describe_result( d ) );
        }
        int nv = 0;
        const repo_result md = mark_dead( *dbt, d.character_id, d.character.version, "admtest muerto", nv );
        if( !md.ok() ) {
            return at_fail( step, "mark_dead del personaje del caso muerto: " + std::string( repo_status_name( md.status ) ) );
        }
        const admission_result e = direct_admit( *dbt, payload_of( acc[3], world, d.character_id, now + 60 ), world, now,
                                   9105 );
        if( !e.ok || !e.created || e.character_id == d.character_id || e.chr_mismatch ||
            !is_canonical_uuid( e.character_id ) ) {
            return at_fail( step, "chr de un personaje muerto debía tratarse como sin personaje (crear otro): " +
                            describe_result( e ) );
        }
        if( count_chars( *dbt, acc[3], world ) != std::make_pair( 1, 2 ) ) {
            return at_fail( step, "la cuenta del caso muerto debía tener 1 vivo y 2 en total" );
        }
    }
    at_ok( step, "chr del ticket != fila viva -> se admite la fila de la BD (misma id, created=false), 1 fila "
           "admission_chr_mismatch, la fila no cambia; control chr == fila -> sin discrepancia; chr de un muerto -> "
           "se crea uno nuevo (created=true, otra id)" );

    // ---------------------------------------------------------------- 7
    step = 7;
    watchdog.arm( step, 90 );
    {
        const std::string ta = make_ticket( acc[4], world, std::nullopt, valid_exp() );
        const std::string tb = make_ticket( acc[4], world, std::nullopt, valid_exp() );
        NetTicketClient ca;
        NetTicketClient cb;
        NetHandshakeTicketAck aa;
        NetHandshakeTicketAck ab;
        std::memset( &aa, 0, sizeof( aa ) );
        std::memset( &ab, 0, sizeof( ab ) );
        std::string ea;
        std::string eb;
        bool ga = false;
        bool gb = false;
        std::atomic<int> ready{ 0 };
        std::thread tha( [&]() {
            ++ready;
            while( ready.load() < 2 ) {
                std::this_thread::yield();
            }
            ga = ca.connect( "127.0.0.1", port, ta, 8000, aa, ea );
        } );
        std::thread thb( [&]() {
            ++ready;
            while( ready.load() < 2 ) {
                std::this_thread::yield();
            }
            gb = cb.connect( "127.0.0.1", port, tb, 8000, ab, eb );
        } );
        tha.join();
        thb.join();
        if( !ga || !gb ) {
            return at_fail( step, "algún cliente no recibió respuesta: '" + ea + "' / '" + eb + "'" );
        }
        g_acks.push_back( aa );
        g_acks.push_back( ab );
        if( aa.accepted != 1 || ab.accepted != 1 ) {
            return at_fail( step, "ambos tickets válidos debían admitirse (el primero luego se reemplaza): " +
                            describe_ack( aa ) + " / " + describe_ack( ab ) );
        }
        const uint32_t pa = aa.player_id;
        const uint32_t pb = ab.player_id;
        uint32_t older = 0;
        uint32_t newer = 0;
        std::string why;
        if( !wait_until( [&]() {
        return loop.locked( [&]() {
                return count_events( loop.events, admission_event::kind::replaced, pa ) +
                       count_events( loop.events, admission_event::kind::replaced, pb ) == 1;
            } );
        }, 5000 ) ) {
            return at_fail( step, "no hubo exactamente un evento replaced entre los dos clientes" );
        }
        loop.locked( [&]() {
            older = count_events( loop.events, admission_event::kind::replaced, pa ) == 1 ? pa : pb;
            newer = older == pa ? pb : pa;
            const admission_event *eo = find_event( loop.events, admission_event::kind::admitted, older );
            const admission_event *en = find_event( loop.events, admission_event::kind::admitted, newer );
            if( eo == nullptr || en == nullptr ) {
                why = "faltan eventos admitted";
            } else if( eo->result.character_id != en->result.character_id ) {
                why = "ids de personaje distintos: " + eo->result.character_id + " / " + en->result.character_id;
            } else if( eo->result.created == en->result.created ) {
                why = "se esperaba exactamente un created=true";
            } else if( gate.client_of_account( acc[4] ) != newer || !srv.is_client_authenticated( newer ) ) {
                why = "la conexión registrada no es la más nueva";
            } else if( srv.is_client_authenticated( older ) || gate.is_admitted( older ) ) {
                why = "el cliente reemplazado sigue autenticado/admitido";
            }
            return 0;
        } );
        if( !why.empty() ) {
            return at_fail( step, why );
        }
        NetTicketClient &old_client = older == pa ? ca : cb;
        NetHandshakeTicketAck notice;
        NetHandshakeAck legacy;
        std::memset( &notice, 0, sizeof( notice ) );
        if( old_client.wait_ack( 5000, notice, legacy ) != NetTicketClient::ack_kind::ticket ||
            notice.reject_code != NetReject::replaced ) {
            return at_fail( step, "el cliente reemplazado no recibió replaced: " + describe_ack( notice ) );
        }
        g_acks.push_back( notice );
        uint32_t data = 0;
        if( !old_client.wait_disconnect( 5000, data ) ) {
            return at_fail( step, "el cliente reemplazado no fue desconectado" );
        }
        if( count_chars( *dbt, acc[4], world ) != std::make_pair( 1, 1 ) ) {
            return at_fail( step, "dos admisiones simultáneas: se esperaba UN personaje (vivo)" );
        }
        ( older == pa ? cb : ca ).disconnect( 1000 );

        // The 23505 race of the DB part: two threads with their own server_db.
        std::unique_ptr<server_db> d1 = server_db::connect( url, err );
        std::unique_ptr<server_db> d2 = d1 ? server_db::connect( url, err ) : nullptr;
        if( !d1 || !d2 ) {
            return at_fail( step, "conexiones de la carrera: " + err );
        }
        for( int round = 1; round <= 5; ++round ) {
            admission_result rr[2];
            std::atomic<int> go{ 0 };
            const int64_t t = wall_now();
            auto body = [&]( int k, server_db * db ) {
                ++go;
                while( go.load() < 2 ) {
                    std::this_thread::yield();
                }
                rr[k] = server_admission::admit_db_part( *db, payload_of( acc[5], world, std::nullopt, t + 60 ), world, t,
                        static_cast<uint32_t>( 9200 + k ) );
            };
            std::thread x( body, 0, d1.get() );
            std::thread y( body, 1, d2.get() );
            x.join();
            y.join();
            for( const admission_result &one : rr ) {
                note_result( one );
                g_direct_audits.add( one );
            }
            if( !rr[0].ok || !rr[1].ok || rr[0].character_id != rr[1].character_id ||
                rr[0].created == rr[1].created ) {
                return at_fail( step, "carrera ronda " + std::to_string( round ) + ": " + describe_result( rr[0] ) + " / " +
                                describe_result( rr[1] ) );
            }
            if( count_chars( *dbt, acc[5], world ) != std::make_pair( 1, round ) ) {
                return at_fail( step, "carrera ronda " + std::to_string( round ) + ": no hay exactamente un vivo" );
            }
            stored_character alive;
            const repo_result ar = alive_character( *dbt, acc[5], world, alive );
            int nv = 0;
            if( !ar.ok() || !mark_dead( *dbt, alive.id, alive.version, "admtest carrera", nv ).ok() ) {
                return at_fail( step, "carrera: no se pudo marcar muerto el personaje de la ronda" );
            }
        }
    }
    at_ok( step, "dos admisiones simultáneas por la red de la misma cuenta -> ambas reciben respuesta, UN "
           "personaje, misma id, un solo created=true, UNA conexión registrada (la otra replaced y desconectada); "
           "5 rondas de admit_db_part a la vez en dos hilos -> misma id y un solo created=true" );

    // ---------------------------------------------------------------- 8
    step = 8;
    watchdog.arm( step, 60 );
    uint32_t pid_ok8 = 0;
    NetTicketClient c8ok;
    {
        const NetTicketModeStats before = loop.locked( [&]() {
            return srv.ticket_mode_stats();
        } );
        const size_t nconn = loop.locked( [&]() {
            return loop.connects.size();
        } );
        NetTicketClient c8;
        if( !c8.open( "127.0.0.1", port, 5000, err ) ) {
            return at_fail( step, "no conecta: " + err );
        }
        uint32_t pid8 = 0;
        if( !wait_until( [&]() {
        return loop.locked( [&]() {
                if( loop.connects.size() > nconn ) {
                    pid8 = loop.connects[nconn];
                }
                return pid8 != 0;
            } );
        }, 3000 ) ) {
            return at_fail( step, "el servidor no vio la conexión" );
        }
        // Two legacy handshakes and a PLAYER_STATE in a burst: ONE answer,
        // then the connection is closed; nothing is delivered.
        c8.send_legacy_handshake( "intruso" );
        c8.send_legacy_handshake( "intruso2" );
        const std::vector<uint8_t> ps = player_state_frame( pid8 );
        c8.send_raw( ps.data(), ps.size(), true );
        NetHandshakeTicketAck ta8;
        NetHandshakeAck la8;
        std::memset( &la8, 0, sizeof( la8 ) );
        if( c8.wait_ack( 5000, ta8, la8 ) != NetTicketClient::ack_kind::legacy ) {
            return at_fail( step, "el handshake legacy en modo ticket no recibió un ack legacy" );
        }
        if( la8.accepted != 0 || la8.player_id != 0 ||
            std::string( la8.reject_reason ).find( "ticket" ) == std::string::npos ) {
            return at_fail( step, "ack legacy inesperado: accepted=" + std::to_string( la8.accepted ) + " reason='" +
                            std::string( la8.reject_reason ) + "'" );
        }
        {
            uint32_t data = 0;
            if( !c8.wait_disconnect( 5000, data ) || data != static_cast<uint32_t>( NetReject::version ) ) {
                return at_fail( step, "tras el handshake legacy la conexión no se cerró (dato " + std::to_string( data ) +
                                ", se esperaba 1)" );
            }
            NetHandshakeTicketAck t2;
            NetHandshakeAck l2;
            if( c8.wait_ack( 300, t2, l2 ) != NetTicketClient::ack_kind::none ) {
                return at_fail( step, "el segundo handshake legacy recibió otra respuesta (se esperaba una sola)" );
            }
        }
        at_sleep_ms( 200 );
        std::string why;
        loop.locked( [&]() {
            const NetTicketModeStats now_st = srv.ticket_mode_stats();
            if( srv.is_client_authenticated( pid8 ) || gate.is_admitted( pid8 ) ) {
                why = "el cliente del handshake legacy quedó autenticado";
            } else if( std::any_of( loop.raw.begin(), loop.raw.end(), [&]( const raw_msg & m ) {
            return m.id == pid8;
        } ) ) {
                why = "un mensaje del cliente no autenticado llegó a on_message";
            } else if( now_st.legacy_handshakes_rejected != before.legacy_handshakes_rejected + 1 ) {
                // (The later packets of the closing peer are dropped either by
                // NetServer, counted, or by ENet itself before dispatch: not
                // delivered in both cases, which the check above asserts.)
                why = "contadores del modo ticket: legacy " + std::to_string( now_st.legacy_handshakes_rejected ) +
                      " descartados " + std::to_string( now_st.unauthenticated_dropped );
            }
            return 0;
        } );
        if( !why.empty() ) {
            return at_fail( step, why );
        }
        c8.disconnect( 1000 );
        // Positive control: an admitted client's PLAYER_STATE is delivered.
        NetHandshakeTicketAck a8;
        if( !wire_admit( c8ok, port, make_ticket( acc[6], world, std::nullopt, valid_exp() ), a8, err ) ||
            a8.accepted != 1 ) {
            return at_fail( step, "control positivo: admisión de la cuenta 7: " + err + " " + describe_ack( a8 ) );
        }
        pid_ok8 = a8.player_id;
        const std::vector<uint8_t> ps_ok = player_state_frame( pid_ok8 );
        c8ok.send_raw( ps_ok.data(), ps_ok.size(), true );
        if( !wait_until( [&]() {
        return loop.locked( [&]() {
                return std::any_of( loop.game.begin(), loop.game.end(), [&]( const raw_msg & m ) {
                    return m.id == pid_ok8 && m.type == static_cast<uint8_t>( NetMsgType::PLAYER_STATE );
                } );
            } );
        }, 3000 ) ) {
            return at_fail( step, "control positivo: el PLAYER_STATE del admitido no llegó al juego" );
        }
        // Legacy-mode server: the ticket handshake is ignored (no answer, no
        // crash) and the legacy handshake still works exactly as before.
        NetServer legacy_srv;
        if( !legacy_srv.start( 0, 4, "127.0.0.1" ) ) {
            return at_fail( step, "NetServer legacy no arranca" );
        }
        tick_loop lloop( legacy_srv, nullptr );
        lloop.start();
        NetTicketClient cl;
        NetHandshakeTicketAck al;
        std::string el;
        const bool answered = cl.connect( "127.0.0.1", legacy_srv.bound_port(),
                                          make_ticket( acc[6], world, std::nullopt, valid_exp() ), 1500, al, el );
        if( answered ) {
            return at_fail( step, "un servidor en modo legacy respondió al handshake con ticket: " + describe_ack( al ) );
        }
        if( !cl.connected() ) {
            return at_fail( step, "el servidor legacy desconectó al cliente del ticket" );
        }
        cl.send_legacy_handshake( "legado" );
        NetHandshakeTicketAck dummy_t;
        NetHandshakeAck ll;
        std::memset( &ll, 0, sizeof( ll ) );
        if( cl.wait_ack( 5000, dummy_t, ll ) != NetTicketClient::ack_kind::legacy || ll.accepted != 1 ||
            ll.player_id == 0 ) {
            return at_fail( step, "el handshake legacy contra el servidor legacy debía aceptarse (comportamiento de siempre)" );
        }
        const bool delivered6 = lloop.locked( [&]() {
            return std::any_of( lloop.raw.begin(), lloop.raw.end(), [&]( const raw_msg & m ) {
                return m.type == 6;
            } ) && legacy_srv.is_client_authenticated( ll.player_id ) && !legacy_srv.ticket_mode() &&
            legacy_srv.ticket_mode_stats().legacy_handshakes_rejected == 0;
        } );
        cl.disconnect( 1000 );
        lloop.stop();
        legacy_srv.stop();
        if( !delivered6 ) {
            return at_fail( step, "servidor legacy: el mensaje 6 no se entregó a on_message como cualquier otro, o el "
                            "cliente legacy no quedó autenticado" );
        }
    }
    at_ok( step, "modo ticket: handshake legacy -> ack legacy accepted=0 ('ticket ...'), sin autenticar, su "
           "PLAYER_STATE NO llega a on_message (descartado y contado); control: el PLAYER_STATE de un admitido sí "
           "llega; modo legacy: el handshake con ticket se ignora sin respuesta ni caída y el handshake legacy se "
           "acepta como siempre (accepted=1, autenticado, todo mensaje entregado a on_message)" );

    // ---------------------------------------------------------------- 9
    step = 9;
    watchdog.arm( step, 60 );
    {
        // A second handshake on an admitted connection is ignored. (Done
        // first: c8ok is not serviced during the idle-timeout wait below, and
        // the server's ENet peer timeout would drop it.)
        const gate_stats s0 = gate.stats();
        c8ok.send_ticket( make_ticket( acc[6], world, std::nullopt, valid_exp() ) );
        NetHandshakeTicketAck again;
        NetHandshakeAck la;
        const NetTicketClient::ack_kind k = c8ok.wait_ack( 800, again, la );
        const gate_stats s1 = gate.stats();
        const bool still = loop.locked( [&]() {
            return gate.client_of_account( acc[6] ) == pid_ok8 && gate.is_admitted( pid_ok8 ) &&
                   srv.is_client_authenticated( pid_ok8 );
        } );
        if( k != NetTicketClient::ack_kind::none || s1.ignored_second_handshake != s0.ignored_second_handshake + 1 ||
            s1.enqueued != s0.enqueued || !still ) {
            return at_fail( step, "segundo handshake en una conexión admitida: respuesta=" +
                            std::to_string( static_cast<int>( k ) ) + " ignorados=" +
                            std::to_string( s1.ignored_second_handshake - s0.ignored_second_handshake ) +
                            " encolados=" + std::to_string( s1.enqueued - s0.enqueued ) +
                            " sigue admitido=" + ( still ? "sí" : "no" ) );
        }
        c8ok.disconnect( 1000 );
    }
    {
        const size_t nconn = loop.locked( [&]() {
            return loop.connects.size();
        } );
        const NetTicketModeStats before = loop.locked( [&]() {
            return srv.ticket_mode_stats();
        } );
        NetTicketClient c9;
        const long long t_open = at_now_ms();
        if( !c9.open( "127.0.0.1", port, 5000, err ) ) {
            return at_fail( step, "no conecta: " + err );
        }
        uint32_t pid9 = 0;
        if( !wait_until( [&]() {
        return loop.locked( [&]() {
                if( loop.connects.size() > nconn ) {
                    pid9 = loop.connects[nconn];
                }
                return pid9 != 0;
            } );
        }, 3000 ) ) {
            return at_fail( step, "el servidor no vio la conexión" );
        }
        const uint8_t garbage[3] = { 0xde, 0xad, 0x01 };
        c9.send_raw( garbage, sizeof( garbage ), true );
        const std::vector<uint8_t> ps = player_state_frame( 1 );
        c9.send_raw( ps.data(), ps.size(), true );
        NetPing ping;
        std::memset( &ping, 0, sizeof( ping ) );
        ping.header.type = NetMsgType::PING;
        ping.header.sequence = 3;
        ping.timestamp_ms = 12345;
        c9.send_raw( &ping, sizeof( ping ), true );
        c9.pump( 300 );
        // Defence in depth: the gate itself ignores (and counts) a message of
        // a client it has not admitted.
        const gate_stats gs_before = gate.stats();
        const bool consumed = loop.locked( [&]() {
            return gate.on_net_message( pid9, ps.data(), ps.size() );
        } );
        const gate_stats gs_after = gate.stats();
        const NetTicketModeStats after = loop.locked( [&]() {
            return srv.ticket_mode_stats();
        } );
        const bool pong = std::any_of( c9.received().begin(), c9.received().end(), []( const std::vector<uint8_t> &p ) {
            return !p.empty() && p[0] == static_cast<uint8_t>( NetMsgType::PONG );
        } );
        const bool ping_delivered = loop.locked( [&]() {
            return std::any_of( loop.raw.begin(), loop.raw.end(), [&]( const raw_msg & m ) {
                return m.id == pid9 && m.type == static_cast<uint8_t>( NetMsgType::PING );
            } ) && !std::any_of( loop.raw.begin(), loop.raw.end(), [&]( const raw_msg & m ) {
                return m.id == pid9 && m.type != static_cast<uint8_t>( NetMsgType::PING );
            } );
        } );
        if( after.unauthenticated_dropped - before.unauthenticated_dropped != 2 || !pong || !ping_delivered ) {
            return at_fail( step, "cliente sin autenticar: descartados +" +
                            std::to_string( after.unauthenticated_dropped - before.unauthenticated_dropped ) +
                            " (se esperaban 2: basura y PLAYER_STATE), pong=" + ( pong ? "sí" : "no" ) +
                            " ping entregado (y nada más)=" + ( ping_delivered ? "sí" : "no" ) );
        }
        if( !consumed || gs_after.ignored_unauthenticated != gs_before.ignored_unauthenticated + 1 ) {
            return at_fail( step, "la puerta no ignoró/contó el mensaje de un cliente no admitido" );
        }
        uint32_t data = 0;
        if( !c9.wait_disconnect( 9000, data ) ) {
            return at_fail( step, "una conexión ociosa no fue desconectada en 9 s (timeout de handshake 5 s)" );
        }
        const long long idle_ms = at_now_ms() - t_open;
        if( idle_ms < 4500 || idle_ms > 7500 ) {
            return at_fail( step, "desconexión por timeout a los " + std::to_string( idle_ms ) + " ms (se esperaban ~5000)" );
        }
        if( !wait_until( [&]() {
        return loop.locked( [&]() {
                return count_events( loop.events, admission_event::kind::timed_out, pid9 ) == 1;
            } );
        }, 2000 ) ) {
            return at_fail( step, "sin evento timed_out de la conexión ociosa" );
        }
        at_ok( step, "sin autenticar: basura y PLAYER_STATE descartados (+2), PING entregado y contestado con PONG, "
               "la puerta ignora y cuenta lo demás; conexión ociosa desconectada a los " + std::to_string( idle_ms ) +
               " ms con evento timed_out; segundo handshake en una conexión admitida ignorado (sin respuesta, sin "
               "encolar, sigue admitida)" );
    }

    // ---------------------------------------------------------------- 10
    step = 10;
    watchdog.arm( step, 90 );
    {
        NetServer dummy;
        worker_blocker blk;
        gate_options oq = base_options( url, world, cap );
        oq.fault_injector = blk.hook();
        // 70 fake connections from one "address": above the slot caps.
        oq.max_unadmitted = 200;
        oq.max_unadmitted_per_ip = 200;
        admission_gate gq( dummy, oq );
        if( !gq.start( err ) ) {
            return at_fail( step, "gq.start: " + err );
        }
        std::vector<admission_event> evq;
        const uint32_t first_id = 60001;
        gq.on_net_connect( fake_info( first_id ) );
        {
            const std::vector<uint8_t> f = ticket_frame( make_ticket( acc[7], world, std::nullopt, valid_exp() ) );
            gq.on_net_message( first_id, f.data(), f.size() );
        }
        if( !blk.wait_entries( 1, 10000 ) ) {
            return at_fail( step, "el hilo de admisión no tomó la primera petición" );
        }
        std::string full_ticket;   // the ticket of the last (server_full) request
        for( uint32_t id = first_id + 1; id <= first_id + 69; ++id ) {
            gq.on_net_connect( fake_info( id ) );
            const std::string t = make_ticket( acc[7], world, std::nullopt, valid_exp() );
            full_ticket = t;
            const std::vector<uint8_t> f = ticket_frame( t );
            gq.on_net_message( id, f.data(), f.size() );
        }
        collect( evq, gq.tick() );
        const gate_stats sq = gq.stats();
        size_t full = 0;
        for( const admission_event &e : evq ) {
            full += e.type == admission_event::kind::rejected && e.code == NetReject::server_full ? 1 : 0;
        }
        if( sq.rejected_server_full != 5 || full != 5 || sq.queued != 64 || sq.queue_high_water != 64 || !sq.in_flight ) {
            blk.open();
            return at_fail( step, "cola acotada: server_full=" + std::to_string( sq.rejected_server_full ) + " (eventos " +
                            std::to_string( full ) + "), en cola=" + std::to_string( sq.queued ) + ", máximo=" +
                            std::to_string( sq.queue_high_water ) + " (se esperaban 5 rechazos y 64 en cola con 1 en vuelo)" );
        }
        blk.open();
        size_t admitted = 0;
        if( !wait_until( [&]() {
        collect( evq, gq.tick() );
            admitted = static_cast<size_t>( std::count_if( evq.begin(), evq.end(), []( const admission_event & e ) {
                return e.type == admission_event::kind::admitted;
            } ) );
            return admitted == 65;
        }, 60000 ) ) {
            return at_fail( step, "tras liberar el hilo se admitieron " + std::to_string( admitted ) + " de 65" );
        }
        const size_t replaced = static_cast<size_t>( std::count_if( evq.begin(), evq.end(), []( const admission_event & e ) {
            return e.type == admission_event::kind::replaced;
        } ) );
        if( replaced != 64 || gq.registered_count() != 1 || gq.client_of_account( acc[7] ) == 0 ||
            count_chars( *dbt, acc[7], world ) != std::make_pair( 1, 1 ) ) {
            return at_fail( step, "tras vaciar la cola: replaced=" + std::to_string( replaced ) + " registradas=" +
                            std::to_string( gq.registered_count() ) + " (se esperaban 64 y 1, y un personaje)" );
        }
        // A server_full rejection does not burn the ticket: the SAME ticket,
        // with room in the queue now, is admitted.
        fake_submit( gq, first_id + 100, full_ticket );
        if( !wait_until( [&]() {
        collect( evq, gq.tick() );
            return count_events( evq, admission_event::kind::admitted, first_id + 100 ) +
                   count_events( evq, admission_event::kind::rejected, first_id + 100 ) == 1;
        }, 15000 ) || count_events( evq, admission_event::kind::admitted, first_id + 100 ) != 1 ) {
            return at_fail( step, "el MISMO ticket rechazado con server_full no se admitió al haber hueco (se quemó)" );
        }
        audits.add( gq.stats() );
        gq.stop();
    }
    at_ok( step, "hilo bloqueado con 1 en vuelo: 64 en cola y las 5 siguientes -> server_full al instante; al liberar "
           "se procesan las 65 en orden (64 replaced, 1 conexión registrada, 1 personaje)" );

    // ---------------------------------------------------------------- 11
    step = 11;
    watchdog.arm( step, 60 );
    {
        NetServer dummy;
        const int64_t t_fixed = wall_now();
        gate_options os = base_options( url, world, cap );
        os.clock = [t_fixed]() {
            return t_fixed;
        };
        admission_gate gs( dummy, os );
        if( !gs.start( err ) ) {
            return at_fail( step, "gs.start: " + err );
        }
        std::vector<admission_event> evs;
        auto submit = [&]( uint32_t id, const std::string & t ) {
            gs.on_net_connect( fake_info( id ) );
            const std::vector<uint8_t> f = ticket_frame( t );
            gs.on_net_message( id, f.data(), f.size() );
            return wait_until( [&]() {
                collect( evs, gs.tick() );
                return count_events( evs, admission_event::kind::admitted, id ) +
                       count_events( evs, admission_event::kind::rejected, id ) == 1;
            }, 15000 );
        };
        const size_t from = cap.size();
        if( !submit( 70001, make_ticket( acc[8], world, std::nullopt, t_fixed + 3 ) ) ||
            count_events( evs, admission_event::kind::admitted, 70001 ) != 1 ) {
            return at_fail( step, "un ticket con exp - now = 3 s debía admitirse" );
        }
        const size_t skew3 = cap.count_from( from, "desfase de reloj" );
        const size_t margin3 = cap.count_from( from, "exp - now = 3 s" );
        const size_t from2 = cap.size();
        if( !submit( 70002, make_ticket( acc[8], world, std::nullopt, t_fixed + 60 ) ) ||
            count_events( evs, admission_event::kind::admitted, 70002 ) != 1 ) {
            return at_fail( step, "control: un ticket con 60 s de margen debía admitirse" );
        }
        const size_t skew60 = cap.count_from( from2, "desfase de reloj" );
        const size_t from3 = cap.size();
        if( !submit( 70003, make_ticket( acc[8], world, std::nullopt, t_fixed - 7 ) ) ) {
            return at_fail( step, "el ticket expirado no recibió respuesta" );
        }
        const admission_event *ex = find_event( evs, admission_event::kind::rejected, 70003 );
        const size_t neg = cap.count_from( from3, "exp - now = -7 s" );
        const size_t from4 = cap.size();
        if( !submit( 70004, make_ticket( acc[8], world, std::nullopt, t_fixed + 600 ) ) ) {
            return at_fail( step, "el ticket con exp lejano no recibió respuesta" );
        }
        const size_t future = cap.count_from( from4, "desfase de reloj" );
        const gate_stats ss = gs.stats();
        audits.add( ss );
        gs.stop();
        if( skew3 != 1 || margin3 < 1 || skew60 != 0 || ex == nullptr || ex->code != NetReject::ticket_expired ||
            neg != 1 || future != 1 || ss.skew_warnings != 2 ) {
            return at_fail( step, "registro del margen: aviso con 3 s=" + std::to_string( skew3 ) + " (se esperaba 1), "
                            "línea con 'exp - now = 3 s'=" + std::to_string( margin3 ) + ", aviso con 60 s=" +
                            std::to_string( skew60 ) + " (0), expirado -> " +
                            ( ex != nullptr ? net_reject_name( ex->code ) : "nada" ) + " con línea '-7 s'=" +
                            std::to_string( neg ) + " (1), exp a 600 s -> avisos=" + std::to_string( future ) +
                            " (1), skew_warnings=" + std::to_string( ss.skew_warnings ) + " (2)" );
        }
        // No log line of the whole run may contain a ticket or the secret.
        const std::vector<std::string> lines = cap.snapshot();
        for( const std::string &l : lines ) {
            if( l.find( g_secret ) != std::string::npos ) {
                return at_fail( step, "una línea de log contiene el secreto" );
            }
            for( const std::string &t : g_tickets ) {
                const size_t dot = t.find( '.' );
                const std::string sig = dot == std::string::npos ? t : t.substr( dot + 1 );
                const std::string p64 = dot == std::string::npos ? t : t.substr( 0, dot );
                if( ( !sig.empty() && l.find( sig ) != std::string::npos ) ||
                    ( p64.size() > 20 && l.find( p64 ) != std::string::npos ) ) {
                    return at_fail( step, "una línea de log contiene un ticket (o su firma / payload codificado)" );
                }
            }
        }
        at_ok( step, "exp - now = 3 s -> admitido con UN aviso de desfase; 60 s -> sin aviso; expirado -> "
               "ticket_expired con 'exp - now = -7 s' en el log; exp a 600 s -> aviso (reloj del motor retrasado); "
               "ninguna de las " + std::to_string( lines.size() ) + " líneas de log contiene el secreto ni ninguno de los " +
               std::to_string( g_tickets.size() ) + " tickets" );
    }

    // ---------------------------------------------------------------- 12
    step = 12;
    watchdog.arm( step, 90 );
    {
        NetServer dummy;
        std::atomic<int> calls{ 0 };
        gate_options oe = base_options( url, world, cap );
        oe.fault_injector = [&calls]( const admission_request & ) {
            if( calls.fetch_add( 1 ) == 0 ) {
                throw std::runtime_error( "fallo inyectado por el autotest" );
            }
        };
        admission_gate ge( dummy, oe );
        if( !ge.start( err ) ) {
            return at_fail( step, "ge.start: " + err );
        }
        std::vector<admission_event> eve;
        for( uint32_t id = 80001; id <= 80002; ++id ) {
            ge.on_net_connect( fake_info( id ) );
            const std::vector<uint8_t> f = ticket_frame( make_ticket( acc[9], world, std::nullopt, valid_exp() ) );
            ge.on_net_message( id, f.data(), f.size() );
            if( !wait_until( [&]() {
            collect( eve, ge.tick() );
                return count_events( eve, admission_event::kind::admitted, id ) +
                       count_events( eve, admission_event::kind::rejected, id ) == 1;
            }, 15000 ) ) {
                return at_fail( step, "sin respuesta para " + std::to_string( id ) );
            }
        }
        const admission_event *bad = find_event( eve, admission_event::kind::rejected, 80001 );
        const admission_event *good = find_event( eve, admission_event::kind::admitted, 80002 );
        const gate_stats se = ge.stats();
        audits.add( se );
        ge.stop();
        if( bad == nullptr || bad->code != NetReject::unavailable || good == nullptr || se.worker_errors != 1 ||
            !se.worker_alive ) {
            return at_fail( step, std::string( "excepción en el hilo: primera -> " ) +
                            ( bad != nullptr ? net_reject_name( bad->code ) : "sin rechazo" ) + ", segunda admitida=" +
                            ( good != nullptr ? "sí" : "no" ) + ", worker_errors=" + std::to_string( se.worker_errors ) +
                            ", vivo=" + ( se.worker_alive ? "sí" : "no" ) );
        }
        // Shutdown with requests pending: everything not applied gets
        // `unavailable`, the worker is joined, later handshakes are refused.
        worker_blocker blk;
        gate_options ox = base_options( url, world, cap );
        ox.fault_injector = blk.hook();
        admission_gate gx( dummy, ox );
        if( !gx.start( err ) ) {
            return at_fail( step, "gx.start: " + err );
        }
        for( uint32_t id = 81001; id <= 81004; ++id ) {
            gx.on_net_connect( fake_info( id ) );
            const std::vector<uint8_t> f = ticket_frame( make_ticket( acc[9], world, std::nullopt, valid_exp() ) );
            gx.on_net_message( id, f.data(), f.size() );
            if( id == 81001 && !blk.wait_entries( 1, 10000 ) ) {
                return at_fail( step, "el hilo no tomó la primera petición" );
            }
        }
        std::thread releaser( [&blk]() {
            at_sleep_ms( 300 );
            blk.open();
        } );
        std::vector<admission_event> evx;
        collect( evx, gx.stop() );
        releaser.join();
        std::vector<admission_event> late;
        gx.on_net_connect( fake_info( 81005 ) );
        {
            const std::vector<uint8_t> f = ticket_frame( make_ticket( acc[9], world, std::nullopt, valid_exp() ) );
            gx.on_net_message( 81005, f.data(), f.size() );
        }
        collect( late, gx.tick() );
        const gate_stats sx = gx.stats();
        audits.add( sx );
        size_t unavailable = 0;
        for( uint32_t id = 81001; id <= 81004; ++id ) {
            const admission_event *e = find_event( evx, admission_event::kind::rejected, id );
            unavailable += e != nullptr && e->code == NetReject::unavailable ? 1 : 0;
        }
        const admission_event *le = find_event( late, admission_event::kind::rejected, 81005 );
        const bool any_admitted = std::any_of( evx.begin(), evx.end(), []( const admission_event & e ) {
            return e.type == admission_event::kind::admitted;
        } );
        if( unavailable != 4 || any_admitted || le == nullptr || le->code != NetReject::unavailable || sx.worker_alive ) {
            return at_fail( step, "apagado con pendientes: unavailable=" + std::to_string( unavailable ) +
                            " de 4, admitidos=" + ( any_admitted ? "sí" : "no" ) + ", handshake tras stop -> " +
                            ( le != nullptr ? net_reject_name( le->code ) : "nada" ) + ", hilo vivo=" +
                            ( sx.worker_alive ? "sí" : "no" ) );
        }
    }
    at_ok( step, "una excepción en la parte de BD -> unavailable, worker_errors=1, el hilo sigue y la siguiente "
           "se admite; stop() con 1 en vuelo y 3 en cola -> las 4 reciben unavailable (ninguna se aplica), el hilo "
           "termina y un handshake posterior -> unavailable" );

    // ---------------------------------------------------------------- 13
    // Single-use tickets (Ruling 17).
    step = 13;
    watchdog.arm( step, 60 );
    {
        NetServer dummy;
        std::atomic<int64_t> clk{ wall_now() };
        gate_options orp = base_options( url, world, cap );
        orp.clock = [&clk]() {
            return clk.load();
        };
        admission_gate gr( dummy, orp );
        if( !gr.start( err ) ) {
            return at_fail( step, "gr.start: " + err );
        }
        std::vector<admission_event> evr;
        auto answered = [&]( uint32_t id ) {
            return wait_until( [&]() {
                collect( evr, gr.tick() );
                return count_events( evr, admission_event::kind::admitted, id ) +
                       count_events( evr, admission_event::kind::rejected, id ) == 1;
            }, 15000 );
        };
        const int64_t t0 = clk.load();
        const std::string t1 = make_ticket( acc[2], world, std::nullopt, t0 + 60 );
        fake_submit( gr, 91001, t1 );
        if( !answered( 91001 ) || count_events( evr, admission_event::kind::admitted, 91001 ) != 1 ) {
            return at_fail( step, "primer uso del ticket: no admitido" );
        }
        const gate_stats s0 = gr.stats();
        const size_t log_from = cap.size();
        fake_submit( gr, 91002, t1 );
        collect( evr, gr.tick() );
        const admission_event *rep = find_event( evr, admission_event::kind::rejected, 91002 );
        const gate_stats s1 = gr.stats();
        if( rep == nullptr || rep->code != NetReject::ticket_signature ) {
            return at_fail( step, std::string( "segundo uso del MISMO ticket: " ) +
                            ( rep != nullptr ? net_reject_name( rep->code ) : "sin rechazo inmediato" ) +
                            " (se esperaba ticket_signature)" );
        }
        if( s1.enqueued != s0.enqueued || s1.db_parts_run != s0.db_parts_run || s1.repo_calls != s0.repo_calls ||
            s1.db_connect_attempts != s0.db_connect_attempts || s1.replays_rejected != s0.replays_rejected + 1 ||
            cap.count_from( log_from, "ticket ya usado" ) != 1 || s1.used_tickets != 1 ) {
            return at_fail( step, "repetición: encolados +" + std::to_string( s1.enqueued - s0.enqueued ) + ", partes de BD +" +
                            std::to_string( s1.db_parts_run - s0.db_parts_run ) + ", llamadas +" +
                            std::to_string( s1.repo_calls - s0.repo_calls ) + ", repeticiones +" +
                            std::to_string( s1.replays_rejected - s0.replays_rejected ) + ", líneas 'ticket ya usado'=" +
                            std::to_string( cap.count_from( log_from, "ticket ya usado" ) ) + ", en caché=" +
                            std::to_string( s1.used_tickets ) + " (se esperaban 0, 0, 0, 1, 1, 1)" );
        }
        fake_submit( gr, 91003, make_ticket( acc[2], world, std::nullopt, t0 + 61 ) );
        if( !answered( 91003 ) || count_events( evr, admission_event::kind::admitted, 91003 ) != 1 ||
            count_events( evr, admission_event::kind::replaced, 91001 ) != 1 || gr.stats().used_tickets != 2 ) {
            return at_fail( step, "un ticket DISTINTO de la misma cuenta debía admitirse (y reemplazar al primero), 2 en caché" );
        }
        // One second before t1's exp the entry must still be there.
        clk.store( t0 + 59 );
        collect( evr, gr.tick() );
        fake_submit( gr, 91005, t1 );
        collect( evr, gr.tick() );
        const admission_event *early = find_event( evr, admission_event::kind::rejected, 91005 );
        if( gr.stats().used_tickets != 2 || early == nullptr || early->code != NetReject::ticket_signature ) {
            return at_fail( step, "en exp-1 la caché debía conservar el ticket (en caché=" +
                            std::to_string( gr.stats().used_tickets ) + ") y su reuso dar ticket_signature" );
        }
        clk.store( t0 + 62 );
        collect( evr, gr.tick() );
        if( gr.stats().used_tickets != 0 ) {
            return at_fail( step, "tras pasar exp la caché no se purgó: " + std::to_string( gr.stats().used_tickets ) );
        }
        fake_submit( gr, 91004, t1 );
        collect( evr, gr.tick() );
        const admission_event *late = find_event( evr, admission_event::kind::rejected, 91004 );
        if( late == nullptr || late->code != NetReject::ticket_expired ) {
            return at_fail( step, "el ticket purgado debía seguir rechazándose (ticket_expired) al reutilizarlo" );
        }
        audits.add( gr.stats() );
        gr.stop();
    }
    at_ok( step, "mismo ticket dos veces -> la segunda ticket_signature al instante, 0 peticiones/llamadas/conexiones a "
           "la BD y una línea 'ticket ya usado'; otro ticket de la misma cuenta -> admitido; con el reloj inyectado "
           "pasado exp la caché queda vacía y el ticket viejo -> ticket_expired" );

    // ---------------------------------------------------------------- 14
    // Connection slot caps and immediate drop of mute peers (Ruling 18).
    step = 14;
    watchdog.arm( step, 90 );
    {
        NetServer srvc;
        srvc.set_peer_reserve( 8 );
        if( !srvc.start( 0, 2, "127.0.0.1" ) ) {
            return at_fail( step, "NetServer del paso 14 no arranca" );
        }
        gate_options oc = base_options( url, world, cap );
        oc.max_unadmitted = 4;
        oc.max_unadmitted_per_ip = 100;
        oc.handshake_timeout = std::chrono::milliseconds( 1500 );
        admission_gate gc( srvc, oc );
        if( !gc.start( err ) ) {
            return at_fail( step, "gc.start: " + err );
        }
        tick_loop loopc( srvc, &gc );
        loopc.start();
        const uint16_t portc = srvc.bound_port();
        std::vector<std::unique_ptr<NetTicketClient>> idle;
        const long long t_open = at_now_ms();
        for( size_t i = 0; i < 6; ++i ) {
            idle.push_back( std::make_unique<NetTicketClient>() );
            if( !idle.back()->open( "127.0.0.1", portc, 3000, err ) ) {
                return at_fail( step, "conexión ociosa " + std::to_string( i ) + ": " + err );
            }
            if( !wait_until( [&]() {
            return loopc.locked( [&]() {
                    return loopc.connects.size() == i + 1;
                } );
            }, 3000 ) ) {
                return at_fail( step, "el servidor no vio la conexión ociosa " + std::to_string( i ) );
            }
        }
        for( auto &c : idle ) {
            c->pump( 200 );
        }
        std::string dropped;
        for( size_t i = 0; i < idle.size(); ++i ) {
            if( idle[i]->disconnected_by_server() ) {
                dropped += std::to_string( i ) + "(dato " + std::to_string( idle[i]->disconnect_data() ) + ") ";
            }
        }
        const bool caps_ok = loopc.locked( [&]() {
            return srvc.client_count() == 4 && srvc.active_peer_count() == 4;
        } );
        if( dropped != "4(dato 8) 5(dato 8) " || !caps_ok || gc.stats().capped_unadmitted != 2 ) {
            return at_fail( step, "tope de no admitidas (4): cerradas '" + dropped + "' (se esperaban las dos más nuevas, "
                            "4 y 5, con dato 8), clientes/pares = " +
                            loopc.locked( [&]() {
                                return std::to_string( srvc.client_count() ) + "/" + std::to_string( srvc.active_peer_count() );
                            } ) + " (4/4), capped_unadmitted=" + std::to_string( gc.stats().capped_unadmitted ) );
        }
        idle[0]->disconnect( 1000 );
        if( !wait_until( [&]() {
        return loopc.locked( [&]() {
                return srvc.client_count() == 3;
            } );
        }, 3000 ) ) {
            return at_fail( step, "la desconexión voluntaria no liberó la plaza" );
        }
        NetTicketClient legit;
        NetHandshakeTicketAck al;
        if( !wire_admit( legit, portc, make_ticket( acc[3], world, std::nullopt, valid_exp() ), al, err ) ||
            al.accepted != 1 ) {
            return at_fail( step, "un cliente legítimo con ticket no entró con 3 ociosas: " + err + " " + describe_ack( al ) );
        }
        const uint32_t pid_legit = al.player_id;
        // The 3 idle ones time out (1500 ms) and are dropped AT ONCE (not
        // after ENet's ~30 s disconnect timeout).
        if( !wait_until( [&]() {
        return loopc.locked( [&]() {
                size_t n = 0;
                for( const admission_event &e : loopc.events ) {
                    n += e.type == admission_event::kind::timed_out ? 1 : 0;
                }
                return n == 3 && srvc.client_count() == 1 && srvc.active_peer_count() == 1 &&
                       srvc.is_client_authenticated( pid_legit );
            } );
        }, 5000 ) ) {
            return at_fail( step, "las ociosas no se cerraron de verdad al vencer: clientes/pares = " +
                            loopc.locked( [&]() {
                                return std::to_string( srvc.client_count() ) + "/" + std::to_string( srvc.active_peer_count() );
                            } ) + " (se esperaba 1/1, el legítimo)" );
        }
        const long long freed_ms = at_now_ms() - t_open;
        legit.disconnect( 1000 );
        loopc.stop();
        audits.add( gc.stats() );
        gc.stop();
        srvc.stop();

        // Per-IP cap.
        NetServer srvp;
        if( !srvp.start( 0, 8, "127.0.0.1" ) ) {
            return at_fail( step, "NetServer del tope por IP no arranca" );
        }
        gate_options op = base_options( url, world, cap );
        op.max_unadmitted = 100;
        op.max_unadmitted_per_ip = 2;
        admission_gate gp( srvp, op );
        if( !gp.start( err ) ) {
            return at_fail( step, "gp.start: " + err );
        }
        tick_loop loopp( srvp, &gp );
        loopp.start();
        std::vector<std::unique_ptr<NetTicketClient>> same_ip;
        for( size_t i = 0; i < 3; ++i ) {
            same_ip.push_back( std::make_unique<NetTicketClient>() );
            if( !same_ip.back()->open( "127.0.0.1", srvp.bound_port(), 3000, err ) ) {
                return at_fail( step, "tope por IP, conexión " + std::to_string( i ) + ": " + err );
            }
            if( !wait_until( [&]() {
            return loopp.locked( [&]() {
                    return loopp.connects.size() == i + 1;
                } );
            }, 3000 ) ) {
                return at_fail( step, "tope por IP: el servidor no vio la conexión " + std::to_string( i ) );
            }
        }
        for( auto &c : same_ip ) {
            c->pump( 200 );
        }
        const bool ip_ok = !same_ip[0]->disconnected_by_server() && !same_ip[1]->disconnected_by_server() &&
                           same_ip[2]->disconnected_by_server() && gp.stats().capped_per_ip == 1 &&
        loopp.locked( [&]() {
            return srvp.client_count() == 2;
        } );
        loopp.stop();
        audits.add( gp.stats() );
        gp.stop();
        srvp.stop();
        if( !ip_ok ) {
            return at_fail( step, "tope por IP (2): se esperaba cerrar SOLO la tercera conexión de 127.0.0.1 (capped_per_ip=" +
                            std::to_string( gp.stats().capped_per_ip ) + ")" );
        }
        at_ok( step, "tope de 4 no admitidas: 6 conexiones sin ticket -> las 2 más nuevas cerradas al instante (dato 8), "
               "quedan 4 clientes y 4 pares ENet; tras liberar una, un cliente con ticket entra; las 3 ociosas vencen "
               "(1500 ms) y se cierran de verdad (1 cliente y 1 par ENet, a los " + std::to_string( freed_ms ) +
               " ms de abrir); tope por IP 2 -> solo la tercera cerrada" );
    }

    // ---------------------------------------------------------------- 15
    // Late result of a client that left while pending; admission_timeout.
    step = 15;
    watchdog.arm( step, 60 );
    {
        NetServer dummy;
        worker_blocker blk;
        blk.open();
        gate_options ol = base_options( url, world, cap );
        ol.fault_injector = blk.hook();
        admission_gate gl( dummy, ol );
        if( !gl.start( err ) ) {
            return at_fail( step, "gl.start: " + err );
        }
        std::vector<admission_event> evl;
        fake_submit( gl, 92001, make_ticket( acc[4], world, std::nullopt, valid_exp() ) );
        if( !wait_until( [&]() {
        collect( evl, gl.tick() );
            return count_events( evl, admission_event::kind::admitted, 92001 ) == 1;
        }, 15000 ) ) {
            return at_fail( step, "la conexión viva de la cuenta no se admitió" );
        }
        blk.close();
        fake_submit( gl, 92002, make_ticket( acc[4], world, std::nullopt, valid_exp() ) );
        if( !blk.wait_entries( 2, 10000 ) ) {
            return at_fail( step, "el hilo no tomó la petición del cliente que se irá" );
        }
        gl.on_net_disconnect( 92002 );
        const gate_stats sl0 = gl.stats();
        blk.open();
        const bool discarded = wait_until( [&]() {
            collect( evl, gl.tick() );
            return gl.stats().results_discarded == sl0.results_discarded + 1;
        }, 10000 );
        const size_t replaced_any = static_cast<size_t>( std::count_if( evl.begin(), evl.end(), []( const admission_event & e ) {
            return e.type == admission_event::kind::replaced;
        } ) );
        if( !discarded || count_events( evl, admission_event::kind::admitted, 92002 ) != 0 || replaced_any != 0 ||
            gl.client_of_account( acc[4] ) != 92001 || !gl.is_admitted( 92001 ) ) {
            return at_fail( step, std::string( "resultado tardío de un cliente ido: descartado=" ) + ( discarded ? "sí" : "no" ) +
                            ", admitted del ido=" + std::to_string( count_events( evl, admission_event::kind::admitted, 92002 ) ) +
                            ", replaced=" + std::to_string( replaced_any ) + ", la cuenta apunta a " +
                            std::to_string( gl.client_of_account( acc[4] ) ) + " (se esperaba 92001, intacta)" );
        }
        audits.add( gl.stats() );
        gl.stop();

        NetServer dummy2;
        worker_blocker blk2;
        gate_options ot = base_options( url, world, cap );
        ot.fault_injector = blk2.hook();
        ot.admission_timeout = std::chrono::milliseconds( 300 );
        admission_gate gt( dummy2, ot );
        if( !gt.start( err ) ) {
            return at_fail( step, "gt.start: " + err );
        }
        std::vector<admission_event> evt;
        fake_submit( gt, 92101, make_ticket( acc[4], world, std::nullopt, valid_exp() ) );
        if( !blk2.wait_entries( 1, 10000 ) ) {
            return at_fail( step, "el hilo no tomó la petición del caso de plazo" );
        }
        at_sleep_ms( 450 );
        collect( evt, gt.tick() );
        const admission_event *to = find_event( evt, admission_event::kind::timed_out, 92101 );
        const bool timed = to != nullptr && to->code == NetReject::unavailable && gt.stats().admission_timeouts == 1;
        blk2.open();
        const bool late_dropped = wait_until( [&]() {
            collect( evt, gt.tick() );
            return gt.stats().results_discarded == 1;
        }, 10000 );
        audits.add( gt.stats() );
        gt.stop();
        if( !timed || !late_dropped || count_events( evt, admission_event::kind::admitted, 92101 ) != 0 ) {
            return at_fail( step, std::string( "admission_timeout de 300 ms: vencida=" ) + ( timed ? "sí" : "no" ) +
                            ", resultado tardío descartado=" + ( late_dropped ? "sí" : "no" ) );
        }
    }
    at_ok( step, "un cliente que se va estando pendiente: su resultado tardío se descarta (results_discarded +1), sin "
           "admitted ni replaced y la conexión viva de la cuenta sigue registrada; admission_timeout 300 ms -> "
           "timed_out unavailable y el resultado tardío se descarta" );

    // ---------------------------------------------------------------- 16
    // Non-canonical uuids in admit_db_part; worker death.
    step = 16;
    watchdog.arm( step, 60 );
    {
        const int64_t now = wall_now();
        uint64_t calls1 = 0;
        uint64_t calls2 = 0;
        const admission_result rc1 = direct_admit( *dbt, payload_of( missing + "x", world, std::nullopt, now + 60 ), world,
                                     now, 9301, &calls1 );
        const admission_result rc2 = direct_admit( *dbt, payload_of( acc[1], world, std::string( "NO-ES-UN-UUID" ),
                                     now + 60 ), world, now, 9302, &calls2 );
        if( rc1.ok || rc1.code != NetReject::ticket_malformed || calls1 != 0 || rc1.audit_rejected_rows != 0 ||
            rc2.ok || rc2.code != NetReject::ticket_malformed || calls2 != 0 || rc2.audit_ok_rows != 0 ) {
            return at_fail( step, "uuid no canónico en admit_db_part: " + describe_result( rc1 ) + " llamadas=" +
                            std::to_string( calls1 ) + " / " + describe_result( rc2 ) + " llamadas=" + std::to_string( calls2 ) +
                            " (se esperaba ticket_malformed sin consultas ni auditoría)" );
        }
        NetServer dummy;
        std::atomic<bool> abort_worker{ true };
        gate_options od = base_options( url, world, cap );
        od.admission_timeout = std::chrono::milliseconds( 300 );
        od.fault_injector = [&abort_worker]( const admission_request & ) {
            if( abort_worker.load() ) {
                throw server_admission::worker_abort_for_test();
            }
        };
        admission_gate gd( dummy, od );
        if( !gd.start( err ) ) {
            return at_fail( step, "gd.start: " + err );
        }
        std::vector<admission_event> evd;
        fake_submit( gd, 93001, make_ticket( acc[1], world, std::nullopt, valid_exp() ) );
        if( !wait_until( [&]() {
        return !gd.stats().worker_alive;
        }, 5000 ) ) {
            return at_fail( step, "el hilo de admisión no murió con el aborto inyectado" );
        }
        const gate_stats sd0 = gd.stats();
        fake_submit( gd, 93002, make_ticket( acc[1], world, std::nullopt, valid_exp() ) );
        collect( evd, gd.tick() );
        const admission_event *dead = find_event( evd, admission_event::kind::rejected, 93002 );
        const bool lost_timed = wait_until( [&]() {
            collect( evd, gd.tick() );
            return find_event( evd, admission_event::kind::timed_out, 93001 ) != nullptr;
        }, 3000 );
        const gate_stats sd1 = gd.stats();
        audits.add( sd1 );
        gd.stop();
        if( dead == nullptr || dead->code != NetReject::unavailable || sd1.enqueued != sd0.enqueued || !lost_timed ) {
            return at_fail( step, std::string( "hilo muerto: handshake posterior -> " ) +
                            ( dead != nullptr ? net_reject_name( dead->code ) : "sin rechazo inmediato" ) +
                            ", encolados +" + std::to_string( sd1.enqueued - sd0.enqueued ) +
                            ", petición perdida vencida=" + ( lost_timed ? "sí" : "no" ) );
        }
    }
    at_ok( step, "admit_db_part con cuenta o chr no canónicos -> ticket_malformed sin consultas ni auditoría; hilo de "
           "admisión muerto -> el siguiente handshake recibe unavailable al instante sin encolar y la petición "
           "perdida vence por admission_timeout" );

    // ---------------------------------------------------------------- 17
    // deny() of an admitted client (for Task 10).
    step = 17;
    watchdog.arm( step, 60 );
    {
        NetServer dummy;
        admission_gate gn( dummy, base_options( url, world, cap ) );
        if( !gn.start( err ) ) {
            return at_fail( step, "gn.start: " + err );
        }
        std::vector<admission_event> evn;
        fake_submit( gn, 94001, make_ticket( acc[5], world, std::nullopt, valid_exp() ) );
        if( !wait_until( [&]() {
        collect( evn, gn.tick() );
            return count_events( evn, admission_event::kind::admitted, 94001 ) == 1;
        }, 15000 ) ) {
            return at_fail( step, "no se admitió al cliente que se va a negar" );
        }
        const bool denied = gn.deny( 94001, NetReject::unavailable );
        collect( evn, gn.tick() );
        const admission_event *de = find_event( evn, admission_event::kind::denied, 94001 );
        const bool again = gn.deny( 94001, NetReject::unavailable ) || gn.deny( 123456, NetReject::unavailable );
        const gate_stats sn = gn.stats();
        const bool unregistered = gn.client_of_account( acc[5] ) == 0 && !gn.is_admitted( 94001 ) &&
                                  gn.registered_count() == 0;
        audits.add( sn );
        gn.stop();
        if( !denied || de == nullptr || de->code != NetReject::unavailable || de->account != acc[5] || again ||
            !unregistered || sn.denied != 1 ) {
            return at_fail( step, std::string( "deny: devuelto=" ) + ( denied ? "true" : "false" ) + ", evento=" +
                            ( de != nullptr ? net_reject_name( de->code ) : "ninguno" ) + ", segunda/inexistente=" +
                            ( again ? "true" : "false" ) + ", desregistrado=" + ( unregistered ? "sí" : "no" ) );
        }
    }
    {
        // A handshake from a client id the gate never saw is ignored and counted.
        NetServer dummy;
        admission_gate gu( dummy, base_options( url, world, cap ) );
        if( !gu.start( err ) ) {
            return at_fail( step, "gu.start: " + err );
        }
        const gate_stats su0 = gu.stats();
        const std::vector<uint8_t> f = ticket_frame( make_ticket( acc[5], world, std::nullopt, valid_exp() ) );
        const bool consumed = gu.on_net_message( 999999, f.data(), f.size() );
        const std::vector<admission_event> evu = gu.tick();
        const gate_stats su1 = gu.stats();
        gu.stop();
        if( !consumed || !evu.empty() || su1.ignored_unauthenticated != su0.ignored_unauthenticated + 1 ||
            su1.enqueued != su0.enqueued ) {
            return at_fail( step, "handshake de un id desconocido: debía ignorarse y contarse (eventos=" +
                            std::to_string( evu.size() ) + ")" );
        }
    }
    {
        // max_admitted = 1: another account -> server_full on the tick thread
        // (no DB); the SAME account replaces; two pending for different
        // accounts -> the second is refused when its result is applied.
        NetServer dummy;
        gate_options om = base_options( url, world, cap );
        om.max_admitted = 1;
        admission_gate gm( dummy, om );
        if( !gm.start( err ) ) {
            return at_fail( step, "gm.start: " + err );
        }
        std::vector<admission_event> evm;
        auto answered = [&]( uint32_t id ) {
            return wait_until( [&]() {
                collect( evm, gm.tick() );
                return count_events( evm, admission_event::kind::admitted, id ) +
                       count_events( evm, admission_event::kind::rejected, id ) == 1;
            }, 15000 );
        };
        fake_submit( gm, 95001, make_ticket( acc[5], world, std::nullopt, valid_exp() ) );
        if( !answered( 95001 ) || count_events( evm, admission_event::kind::admitted, 95001 ) != 1 ) {
            return at_fail( step, "max_admitted=1: el primero no se admitió" );
        }
        const gate_stats sm0 = gm.stats();
        fake_submit( gm, 95002, make_ticket( acc[6], world, std::nullopt, valid_exp() ) );
        collect( evm, gm.tick() );
        const admission_event *full = find_event( evm, admission_event::kind::rejected, 95002 );
        const gate_stats sm1 = gm.stats();
        if( full == nullptr || full->code != NetReject::server_full || sm1.enqueued != sm0.enqueued ||
            sm1.rejected_admitted_cap != 1 ) {
            return at_fail( step, std::string( "max_admitted=1: otra cuenta debía dar server_full al instante sin BD (" ) +
                            ( full != nullptr ? net_reject_name( full->code ) : "sin rechazo inmediato" ) + ", encolados +" +
                            std::to_string( sm1.enqueued - sm0.enqueued ) + ")" );
        }
        fake_submit( gm, 95003, make_ticket( acc[5], world, std::nullopt, valid_exp() ) );
        if( !answered( 95003 ) || count_events( evm, admission_event::kind::admitted, 95003 ) != 1 ||
            count_events( evm, admission_event::kind::replaced, 95001 ) != 1 ) {
            return at_fail( step, "max_admitted=1: un reemplazo de la MISMA cuenta debía admitirse" );
        }
        audits.add( gm.stats() );
        gm.stop();

        NetServer dummy2;
        worker_blocker blk;
        gate_options om2 = base_options( url, world, cap );
        om2.max_admitted = 1;
        om2.fault_injector = blk.hook();
        admission_gate gm2( dummy2, om2 );
        if( !gm2.start( err ) ) {
            return at_fail( step, "gm2.start: " + err );
        }
        std::vector<admission_event> ev2;
        fake_submit( gm2, 96001, make_ticket( acc[5], world, std::nullopt, valid_exp() ) );
        fake_submit( gm2, 96002, make_ticket( acc[6], world, std::nullopt, valid_exp() ) );
        if( !blk.wait_entries( 1, 10000 ) ) {
            return at_fail( step, "max_admitted (aplicación): el hilo no tomó la petición" );
        }
        blk.open();
        if( !wait_until( [&]() {
        collect( ev2, gm2.tick() );
            return count_events( ev2, admission_event::kind::admitted, 96001 ) +
                   count_events( ev2, admission_event::kind::rejected, 96002 ) == 2;
        }, 15000 ) ) {
            return at_fail( step, "max_admitted (aplicación): la segunda cuenta pendiente no se rechazó al aplicar" );
        }
        const admission_event *late_full = find_event( ev2, admission_event::kind::rejected, 96002 );
        const bool ok2 = late_full->code == NetReject::server_full && gm2.registered_count() == 1;
        audits.add( gm2.stats() );
        gm2.stop();
        if( !ok2 ) {
            return at_fail( step, std::string( "max_admitted (aplicación): código " ) + net_reject_name( late_full->code ) );
        }
    }
    at_ok( step, "deny() de un admitido -> true, evento denied (código y cuenta), desregistrado y no admitido; deny "
           "repetido o de un cliente desconocido -> false; handshake de un id desconocido ignorado y contado; "
           "max_admitted=1: otra cuenta -> server_full al instante sin BD, la misma cuenta reemplaza, y dos pendientes "
           "de cuentas distintas -> la segunda server_full al aplicar" );

    // ---------------------------------------------------------------- 18
    // Closing peers count in the caps and are dropped after a short grace
    // (real NetServer: a mute peer would otherwise hold its ENet slot).
    step = 18;
    watchdog.arm( step, 90 );
    {
        NetServer srvr;
        srvr.set_peer_reserve( 2 );
        if( !srvr.start( 0, 2, "127.0.0.1" ) ) {
            return at_fail( step, "NetServer del paso 18 no arranca" );
        }
        gate_options orr = base_options( url, world, cap );
        orr.max_unadmitted = 100;
        orr.max_unadmitted_per_ip = 3;
        orr.closing_grace = std::chrono::milliseconds( 1500 );
        admission_gate grr( srvr, orr );
        if( !grr.start( err ) ) {
            return at_fail( step, "grr.start: " + err );
        }
        tick_loop loopr( srvr, &grr );
        loopr.start();
        const uint16_t portr = srvr.bound_port();
        std::vector<uint8_t> bad = ticket_frame( make_ticket( acc[8], world, std::nullopt, valid_exp() ) );
        bad.resize( 100 );
        // 4 x "connect + wrong-size handshake + silence" from one IP (cap 3,
        // 4 ENet peers in total). The clients are never serviced again, so
        // they never acknowledge the server's disconnection.
        std::vector<std::unique_ptr<NetTicketClient>> mute;
        for( size_t i = 0; i < 4; ++i ) {
            mute.push_back( std::make_unique<NetTicketClient>() );
            if( !mute.back()->open( "127.0.0.1", portr, 3000, err ) ) {
                return at_fail( step, "conexión muda " + std::to_string( i ) + ": " + err );
            }
            if( !wait_until( [&]() {
            return loopr.locked( [&]() {
                    return loopr.connects.size() == i + 1;
                } );
            }, 3000 ) ) {
                return at_fail( step, "el servidor no vio la conexión muda " + std::to_string( i ) );
            }
            mute.back()->send_raw( bad.data(), bad.size(), true );
            if( i < 3 && !wait_until( [&]() {
            return grr.stats().rejected_malformed == i + 1;
            }, 3000 ) ) {
                return at_fail( step, "el saludo erróneo " + std::to_string( i ) + " no se rechazó" );
            }
        }
        const long long t_last = at_now_ms();
        const gate_stats sr = grr.stats();
        if( sr.capped_per_ip != 1 || sr.rejected_malformed != 3 ) {
            return at_fail( step, "las conexiones closing no cuentan en el tope por IP: capped_per_ip=" +
                            std::to_string( sr.capped_per_ip ) + " rechazos=" + std::to_string( sr.rejected_malformed ) +
                            " (se esperaba que la cuarta se cerrara por el tope 3)" );
        }
        if( !wait_until( [&]() {
        return loopr.locked( [&]() {
                return srvr.active_peer_count() == 0 && srvr.client_count() == 0;
            } );
        }, 3500 ) ) {
            return at_fail( step, "tras la gracia (1,5 s) las plazas de los pares mudos no se liberaron: clientes/pares = " +
                            loopr.locked( [&]() {
                                return std::to_string( srvr.client_count() ) + "/" + std::to_string( srvr.active_peer_count() );
                            } ) + " (se esperaba 0/0 en < 3,5 s; sin la gracia ENet los retiene >= 5 s)" );
        }
        const long long freed_ms = at_now_ms() - t_last;
        // Only now are the mute clients serviced: the grace drop must carry
        // the ORIGINAL reject code (2 = ticket_malformed) for the three
        // rejected ones, and 8 (server_full) for the one dropped by the cap.
        std::string codes;
        for( auto &c : mute ) {
            uint32_t data = 0;
            codes += c->wait_disconnect( 2000, data ) ? std::to_string( data ) : std::string( "-" );
            codes += " ";
        }
        if( codes != "2 2 2 8 " ) {
            return at_fail( step, "código de desconexión visto por los clientes mudos: '" + codes +
                            "' (se esperaba '2 2 2 8 ': el código original del rechazo, también en el cierre por gracia)" );
        }
        NetTicketClient legit;
        NetHandshakeTicketAck al;
        if( !wire_admit( legit, portr, make_ticket( acc[8], world, std::nullopt, valid_exp() ), al, err ) ||
            al.accepted != 1 ) {
            return at_fail( step, "tras liberar las plazas un cliente legítimo no entró: " + err + " " + describe_ack( al ) );
        }
        const gate_stats sr2 = grr.stats();
        legit.disconnect( 1000 );
        loopr.stop();
        audits.add( grr.stats() );
        grr.stop();
        srvr.stop();
        at_ok( step, "una IP repite 'conectar + saludo de 100 bytes + silencio' 4 veces con tope 3: las closing cuentan "
               "(la cuarta se cierra por el tope), y a los " + std::to_string( freed_ms ) + " ms las plazas quedan libres "
               "(0 clientes, 0 pares ENet; closing_dropped=" + std::to_string( sr2.closing_dropped ) + "); los clientes "
               "mudos ven el código original al procesar ('" + codes + "'); un cliente con ticket entra" );
    }

    // ---------------------------------------------------------------- 19
    // Late `ok` for a connection that still exists as `closing` (real
    // NetServer), and deny() on the wire.
    step = 19;
    watchdog.arm( step, 90 );
    {
        NetServer srvl;
        if( !srvl.start( 0, 8, "127.0.0.1" ) ) {
            return at_fail( step, "NetServer del paso 19 no arranca" );
        }
        worker_blocker blk;
        blk.open();
        gate_options olt = base_options( url, world, cap );
        olt.fault_injector = blk.hook();
        olt.admission_timeout = std::chrono::milliseconds( 300 );
        olt.closing_grace = std::chrono::milliseconds( 4000 );
        admission_gate glt( srvl, olt );
        if( !glt.start( err ) ) {
            return at_fail( step, "glt.start: " + err );
        }
        tick_loop loopl( srvl, &glt );
        loopl.start();
        const uint16_t portl = srvl.bound_port();
        NetTicketClient live;
        NetHandshakeTicketAck alive;
        if( !wire_admit( live, portl, make_ticket( acc[9], world, std::nullopt, valid_exp() ), alive, err ) ||
            alive.accepted != 1 ) {
            return at_fail( step, "la conexión viva no se admitió: " + err );
        }
        const uint32_t pid_live = alive.player_id;
        blk.close();
        // The second client of the same account: its request times out
        // (300 ms) while the worker is blocked; the client is not serviced,
        // so its connection stays `closing` when the late `ok` arrives.
        NetTicketClient late;
        if( !late.open( "127.0.0.1", portl, 3000, err ) ||
            !late.send_ticket( make_ticket( acc[9], world, std::nullopt, valid_exp() ) ) ) {
            return at_fail( step, "segundo cliente: " + err );
        }
        uint32_t pid_late = 0;
        if( !wait_until( [&]() {
        return loopl.locked( [&]() {
                for( const admission_event &e : loopl.events ) {
                    if( e.type == admission_event::kind::timed_out && e.code == NetReject::unavailable ) {
                        pid_late = e.client_id;
                    }
                }
                return pid_late != 0 && srvl.has_client( pid_late );
            } );
        }, 5000 ) ) {
            return at_fail( step, "la petición del segundo cliente no venció (o su conexión ya no existe)" );
        }
        const uint64_t discarded0 = glt.stats().results_discarded;
        blk.open();
        if( !wait_until( [&]() {
        return glt.stats().results_discarded == discarded0 + 1;
        }, 10000 ) ) {
            return at_fail( step, "el ok tardío de una conexión closing no se descartó" );
        }
        at_sleep_ms( 100 );
        std::string why;
        loopl.locked( [&]() {
            if( count_events( loopl.events, admission_event::kind::admitted, pid_late ) != 0 ) {
                why = "la conexión closing fue admitida";
            } else if( count_events( loopl.events, admission_event::kind::replaced, pid_live ) != 0 ) {
                why = "la conexión viva fue expulsada (replaced)";
            } else if( glt.client_of_account( acc[9] ) != pid_live || !srvl.is_client_authenticated( pid_live ) ) {
                why = "la cuenta ya no apunta a la conexión viva";
            }
            return 0;
        } );
        if( !why.empty() ) {
            return at_fail( step, "ok tardío de una conexión closing: " + why );
        }
        // deny() on the wire: the client gets the ack with the code and the
        // disconnection; no spurious `disconnected` event afterwards.
        const bool denied = loopl.locked( [&]() {
            return glt.deny( pid_live, NetReject::unavailable );
        } );
        NetHandshakeTicketAck dack;
        NetHandshakeAck dleg;
        std::memset( &dack, 0, sizeof( dack ) );
        const bool got_ack = live.wait_ack( 5000, dack, dleg ) == NetTicketClient::ack_kind::ticket;
        if( got_ack ) {
            g_acks.push_back( dack );
        }
        uint32_t ddata = 0;
        const bool got_disc = live.wait_disconnect( 5000, ddata );
        const bool gone = wait_until( [&]() {
            return loopl.locked( [&]() {
                return !srvl.has_client( pid_live );
            } );
        }, 5000 );
        at_sleep_ms( 100 );
        const bool clean = loopl.locked( [&]() {
            return glt.client_of_account( acc[9] ) == 0 && glt.registered_count() == 0 &&
                   count_events( loopl.events, admission_event::kind::denied, pid_live ) == 1 &&
                   count_events( loopl.events, admission_event::kind::disconnected, pid_live ) == 0;
        } );
        loopl.stop();
        audits.add( glt.stats() );
        glt.stop();
        srvl.stop();
        if( !denied || !got_ack || dack.accepted != 0 || dack.reject_code != NetReject::unavailable || !got_disc ||
            ddata != static_cast<uint32_t>( NetReject::unavailable ) || !gone || !clean ) {
            return at_fail( step, std::string( "deny en el cable: devuelto=" ) + ( denied ? "true" : "false" ) + " ack=" +
                            ( got_ack ? describe_ack( dack ) : std::string( "ninguno" ) ) + " desconexión=" +
                            ( got_disc ? std::to_string( ddata ) : std::string( "no" ) ) + " limpio=" +
                            ( clean ? "sí" : "no" ) );
        }
    }
    at_ok( step, "NetServer real: una petición vencida deja la conexión closing y su ok tardío de la misma cuenta se "
           "descarta (la viva sigue registrada y autenticada, sin admitted ni replaced); deny() en el cable -> el "
           "cliente recibe el ack unavailable y la desconexión (dato 7), registro vacío, evento denied y ningún "
           "disconnected" );

    // ---------------------------------------------------------------- 20
    step = 20;
    watchdog.arm( step, 60 );
    {
        loop.stop();
        const std::vector<admission_event> all = loop.locked( [&]() {
            return loop.events;
        } );
        for( const admission_event &e : all ) {
            if( e.type == admission_event::kind::admitted || e.type == admission_event::kind::rejected ) {
                note_result( e.result );
            }
        }
        const gate_stats sm = gate.stats();
        audits.add( sm );
        std::vector<admission_event> tail = gate.stop();
        ( void )tail;
        audits.ok += g_direct_audits.ok;
        audits.rejected += g_direct_audits.rejected;
        audits.mismatch += g_direct_audits.mismatch;
        for( const std::string &s : g_sqlstates ) {
            if( s == "42501" ) {
                return at_fail( step, "un resultado llevó SQLSTATE 42501 (permiso denegado al rol del motor)" );
            }
        }
        if( sm.audit_failures != 0 ) {
            return at_fail( step, "fallos de auditoría en la puerta principal: " + std::to_string( sm.audit_failures ) );
        }
        for( const NetHandshakeTicketAck &a : g_acks ) {
            const std::string reason( a.reject_reason, strnlen( a.reject_reason, sizeof( a.reject_reason ) ) );
            if( reason.size() > 63 || reason != net_reject_reason_text( a.reject_code ) ) {
                return at_fail( step, "reject_reason no es el texto fijo de su código: " + describe_ack( a ) );
            }
            for( const char *leak : {
                     "postgres", "5433", "cdda", "SQLSTATE", "127.0.0.1", "password", "contrase"
                 } ) {
                if( reason.find( leak ) != std::string::npos ) {
                    return at_fail( step, std::string( "reject_reason filtra '" ) + leak + "': " + describe_ack( a ) );
                }
            }
        }
        srv.stop();
    }
    at_ok( step, "ningún SQLSTATE 42501 en " + std::to_string( g_sqlstates.size() ) + " fallos registrados, 0 fallos de "
           "auditoría; los " + std::to_string( g_acks.size() ) + " acks recibidos llevan el texto fijo de su código "
           "(<= 63 bytes, sin DSN/SQL)" );

    watchdog.disarm();
    at_line( "step 21: la limpieza (personajes, cuentas, auditoría) y la verificación de audit_log las hace "
             "infra/engine-admission.sh" );
    at_line( "AUDIT-EXPECT admission_chr_mismatch=" + std::to_string( audits.mismatch ) + " admission_ok=" +
             std::to_string( audits.ok ) + " admission_rejected=" + std::to_string( audits.rejected ) + " other=0" );
    std::printf( "RESULT: PASS\n" );
    std::fflush( stdout );
    return 0;
}

} // namespace

namespace server_admission
{

int run_admission_selftest()
{
    int step = 0;
    try {
        return run_impl( step );
    } catch( const std::exception &e ) {
        return at_fail( step, std::string( "excepción: " ) + e.what() );
    } catch( ... ) {
        return at_fail( step, "excepción desconocida" );
    }
}

} // namespace server_admission
