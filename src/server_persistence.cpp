// Character persistence of the dedicated server (I3, Task 10). See
// server_persistence.h for the contract and docs/infra.md (section I3,
// "Persistencia en el servidor dedicado") for the flow.
//
// Only compiled into cataclysm-server with -DDB=ON (SERVER_DB_SOURCES): this
// file includes engine headers, but it is not part of the engine object
// library, so nothing of the engine is rebuilt for it.

#include "server_persistence.h"

#include "avatar.h"
#include "bodypart.h"
#include "calendar.h"
#include "character_id.h"
#include "coordinates.h"
#include "creature_tracker.h"
#include "current_avatar.h"
#include "enums.h"
#include "game.h"
#include "item.h"
#include "item_location.h"
#include "json.h"
#include "json_loader.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "memory_fast.h"
#include "mission.h"
#include "monster.h"
#include "net_protocol_ticket.h"
#include "net_server.h"
#include "npc.h"
#include "player_activity.h"
#include "pocket_type.h"
#include "server_admission.h"
#include "server_characters.h"
#include "server_db.h"
#include "server_db_writer.h"
#include "server_headless.h"
#include "server_zone.h"
#include "skill.h"
#include "type_id.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace server_persistence
{
namespace
{

using steady = std::chrono::steady_clock;
using server_admission::admission_event;
using server_admission::admission_gate;
using server_admission::gate_options;

const itype_id itype_backpack( "backpack" );
const itype_id itype_9mm( "9mm" );
const itype_id itype_rock( "rock" );
const skill_id skill_survival( "survival" );
const activity_id ACT_REPAIR_ITEM( "ACT_REPAIR_ITEM" );
const efftype_id effect_riding( "riding" );

// Largest characters.data the server accepts to load: a fresh avatar is
// ~45-55 KB, so 2 MiB leaves ~40x room for a long game while bounding the
// parse/deserialize work a hostile or corrupt row can cost the tick thread.
constexpr size_t max_data_bytes = 2u * 1024u * 1024u;
// Same bound as the preflight query (^[0-9]{1,9}$): larger stored ids are
// refused (they would push next_npc_id towards INT_MAX).
constexpr int max_stored_character_id = 999999999;
// next_item_uid is raised to (max uid + 1): a stored uid at/above this is
// refused (no signed overflow, and the counter keeps a huge margin).
constexpr int64_t max_stored_item_uid = static_cast<int64_t>( 1 ) << 62;
// A death stays remembered this long after the writer forgot the character,
// so an admission read just before mark_dead landed cannot resurrect it.
constexpr int recent_death_s = 60;

void plog( const std::string &line )
{
    std::printf( "[persistence] %s\n", line.c_str() );
    std::fflush( stdout );
}

uint64_t fnv1a64( const std::string &s )
{
    uint64_t h = 1469598103934665603ULL;
    for( const char ch : s ) {
        h ^= static_cast<unsigned char>( ch );
        h *= 1099511628211ULL;
    }
    return h;
}

// JSON string literal (the values put in audit payloads are uuids, ascii
// codes and engine ids; escaped anyway).
std::string jstr( const std::string &s )
{
    std::string out = "\"";
    for( const char ch : s ) {
        const unsigned char u = static_cast<unsigned char>( ch );
        if( ch == '"' || ch == '\\' ) {
            out += '\\';
            out += ch;
        } else if( u < 0x20 ) {
            out += ' ';
        } else {
            out += ch;
        }
    }
    return out + "\"";
}

int64_t current_turn()
{
    return static_cast<int64_t>( to_turn<int>( calendar::turn ) );
}

// What the engine's save code does for "player": JsonOut + avatar::serialize
// (the same text the jsonb spike round-tripped).
std::string store_text( const avatar &a )
{
    std::ostringstream os;
    JsonOut jo( os );
    a.serialize( jo );
    return os.str();
}

// savegame_loading_version is a process global that the loaders read
// (savegame_json.cpp); pinned to the row's stamp for one load and restored
// afterwards, also on exceptions (Task 7 finding, Ruling 12).
class loading_version_pin
{
    public:
        explicit loading_version_pin( int v ) : saved_( savegame_loading_version ) {
            savegame_loading_version = v;
        }
        ~loading_version_pin() {
            savegame_loading_version = saved_;
        }
        loading_version_pin( const loading_version_pin & ) = delete;
        loading_version_pin &operator=( const loading_version_pin & ) = delete;
    private:
        int saved_;
};

// Shape check of a stored character before it is ever handed to the engine
// loader (Task 7: id > 0, name, location [x,y,z], body {..}, skills {}).
bool validate_stored( const std::string &json, int &id, std::string &err )
{
    if( json.size() < 2 || json.size() > max_data_bytes ) {
        err = "tamaño de data fuera de rango (" + std::to_string( json.size() ) + " bytes)";
        return false;
    }
    try {
        JsonValue jv = json_loader::from_string( json );
        if( !jv.test_object() ) {
            err = "data no es un objeto JSON";
            return false;
        }
        JsonObject jo = jv.get_object();
        jo.allow_omitted_members();
        if( !jo.has_int( "id" ) || jo.get_int( "id" ) <= 0 ||
            jo.get_int( "id" ) > max_stored_character_id ) {
            err = "data.id ausente o fuera de 1.." + std::to_string( max_stored_character_id );
            return false;
        }
        id = jo.get_int( "id" );
        if( !jo.has_string( "name" ) || jo.get_string( "name" ).empty() ) {
            err = "data.name ausente o vacío";
            return false;
        }
        if( !jo.has_array( "location" ) ) {
            err = "data.location ausente";
            return false;
        }
        JsonArray loc = jo.get_array( "location" );
        if( loc.size() != 3 || !loc.has_int( 0 ) || !loc.has_int( 1 ) || !loc.has_int( 2 ) ) {
            err = "data.location no es [x, y, z] de enteros";
            return false;
        }
        for( size_t i = 0; i < 3; ++i ) {
            static_cast<void>( loc.get_int( i ) );
        }
        if( !jo.has_object( "body" ) ) {
            err = "data.body ausente o no es un objeto";
            return false;
        }
        JsonObject body = jo.get_object( "body" );
        body.allow_omitted_members();
        if( body.size() == 0 ) {
            err = "data.body vacío";
            return false;
        }
        if( !jo.has_object( "skills" ) ) {
            err = "data.skills ausente o no es un objeto";
            return false;
        }
        jo.get_object( "skills" ).allow_omitted_members();
        return true;
    } catch( const std::exception &e ) {
        err = std::string( "data no se puede leer: " ) + e.what();
        return false;
    }
}

// Free tile for an avatar: same z, good_start_tile (passable, no deep water,
// no creature known to the tracker) and no registered avatar on it (the
// creature tracker only knows the current avatar).
std::optional<tripoint_bub_ms> free_tile_near( map &here, const tripoint_bub_ms &centre, int min_dist,
        int max_dist )
{
    const std::vector<avatar *> avatars = g->all_avatars();
    for( const tripoint_bub_ms &p : closest_points_first( centre, max_dist ) ) {
        if( p.z() != centre.z() || rl_dist( p, centre ) < min_dist ||
            !server_headless::internal::good_start_tile( here, p ) ) {
            continue;
        }
        const bool taken = std::any_of( avatars.begin(), avatars.end(), [&p]( const avatar * a ) {
            return a->pos_bub() == p;
        } );
        if( !taken ) {
            return p;
        }
    }
    return std::nullopt;
}

// Mission references of a stored avatar are filtered IN THE JSON, before the
// engine loader runs: only ids of world missions assigned to this character
// (data.id) survive in active_missions / completed_missions /
// failed_missions, and active_mission becomes -1 unless it survived. Nothing
// is done to world_missions (avatar::remove_active_mission would ERASE an
// in-progress world mission and leave other holders with dangling
// pointers). Works on the jsonb text of PostgreSQL ("key": [1, 2]) and on
// the compact text of JsonOut ("key":[1,2]); arrays of integers only.
// Returns how many references were dropped.
int filter_mission_refs( std::string &json, int data_id )
{
    const auto own = [data_id]( long long id ) {
        const mission *m = mission::find( static_cast<int>( id ), true );
        return m != nullptr && m->get_assigned_player_id().get_value() == data_id;
    };
    // Position right after `"key"` and the colon (skipping spaces), or npos.
    const auto value_at = [&json]( const std::string &key ) {
        const size_t k = json.find( "\"" + key + "\"" );
        if( k == std::string::npos ) {
            return std::string::npos;
        }
        size_t p = k + key.size() + 2;
        while( p < json.size() && json[p] == ' ' ) {
            ++p;
        }
        if( p >= json.size() || json[p] != ':' ) {
            return std::string::npos;
        }
        ++p;
        while( p < json.size() && json[p] == ' ' ) {
            ++p;
        }
        return p;
    };
    int dropped = 0;
    std::vector<long long> kept_active;
    for( const char *key : {
             "active_missions", "completed_missions", "failed_missions"
         } ) {
        const size_t p = value_at( key );
        if( p == std::string::npos || json[p] != '[' ) {
            continue;
        }
        const size_t end = json.find( ']', p );
        if( end == std::string::npos ) {
            continue;
        }
        std::vector<long long> kept;
        size_t i = p + 1;
        while( i < end ) {
            if( json[i] == '-' || ( json[i] >= '0' && json[i] <= '9' ) ) {
                size_t j = i + 1;
                while( j < end && json[j] >= '0' && json[j] <= '9' ) {
                    ++j;
                }
                const long long id = std::strtoll( json.substr( i, j - i ).c_str(), nullptr, 10 );
                if( own( id ) ) {
                    kept.push_back( id );
                } else {
                    ++dropped;
                }
                i = j;
            } else {
                ++i;
            }
        }
        std::string arr = "[";
        for( size_t n = 0; n < kept.size(); ++n ) {
            arr += ( n ? ", " : "" ) + std::to_string( kept[n] );
        }
        arr += "]";
        json.replace( p, end + 1 - p, arr );
        if( std::string( key ) == "active_missions" ) {
            kept_active = kept;
        }
    }
    const size_t p = value_at( "active_mission" );
    if( p != std::string::npos && ( json[p] == '-' || ( json[p] >= '0' && json[p] <= '9' ) ) ) {
        size_t j = p + 1;
        while( j < json.size() && json[j] >= '0' && json[j] <= '9' ) {
            ++j;
        }
        const long long id = std::strtoll( json.substr( p, j - p ).c_str(), nullptr, 10 );
        if( id != -1 && std::find( kept_active.begin(), kept_active.end(), id ) == kept_active.end() ) {
            json.replace( p, j - p, "-1" );
            ++dropped;
        }
    }
    return dropped;
}

int64_t max_item_uid( const avatar &a )
{
    int64_t m = 0;
    for( const item *it : a.items_with( []( const item & ) {
    return true;
} ) ) {
        m = std::max( m, it->uid().get_value() );
    }
    return m;
}

// ---------------------------------------------------------------------------
// Row reader: one thread with its own server_db; re-reads characters rows
// after a version conflict (the tick never queries the database).
// ---------------------------------------------------------------------------
class row_reader
{
    public:
        struct result {
            std::string id;
            bool found = false;
            std::string status;
            int version = 0;
        };

        ~row_reader() {
            stop();
        }

        void start( const std::string &conninfo ) {
            std::lock_guard<std::mutex> lk( m_ );
            if( started_ ) {
                return;
            }
            started_ = true;
            thread_ = std::thread( [this, conninfo]() {
                run( conninfo );
            } );
        }

        void request( const std::string &id ) {
            std::lock_guard<std::mutex> lk( m_ );
            queue_.push_back( id );
            cv_.notify_one();
        }

        std::vector<result> poll() {
            std::lock_guard<std::mutex> lk( m_ );
            std::vector<result> out;
            out.swap( out_ );
            return out;
        }

        void stop() {
            {
                std::lock_guard<std::mutex> lk( m_ );
                stop_ = true;
                cv_.notify_all();
            }
            if( thread_.joinable() ) {
                thread_.join();
            }
        }

    private:
        void run( std::string conninfo ) {
            std::unique_ptr<server_db> db;
            try {
                for( ;; ) {
                    std::string id;
                    {
                        std::unique_lock<std::mutex> lk( m_ );
                        cv_.wait( lk, [this]() {
                            return stop_ || !queue_.empty();
                        } );
                        if( stop_ ) {
                            return;
                        }
                        id = queue_.front();
                    }
                    std::string err;
                    bool ok = false;
                    result r;
                    r.id = id;
                    if( !db ) {
                        db = server_db::connect( conninfo, err );
                    } else if( !db->ensure_connected( err ) ) {
                        db.reset();
                    }
                    if( db ) {
                        const db_result q = db->query( "select status, version from characters where id = $1::uuid",
                        { id } );
                        if( q.ok ) {
                            ok = true;
                            if( !q.rows.empty() ) {
                                r.found = true;
                                r.status = q.value( 0, 0 );
                                r.version = std::atoi( q.value( 0, 1 ).c_str() );
                            }
                        }
                    }
                    std::unique_lock<std::mutex> lk( m_ );
                    if( ok ) {
                        queue_.pop_front();
                        out_.push_back( r );
                    } else {
                        // Retry the same row after a pause (stop interrupts it).
                        cv_.wait_for( lk, std::chrono::seconds( 2 ), [this]() {
                            return stop_;
                        } );
                    }
                }
            } catch( ... ) {
                plog( "AVISO: el lector de filas terminó por una excepción (los conflictos ya no se resuelven)" );
            }
        }

        std::mutex m_;
        std::condition_variable cv_;
        std::deque<std::string> queue_;
        std::vector<result> out_;
        bool stop_ = false;
        bool started_ = false;
        std::thread thread_;
};

} // namespace

bool preflight( const options &opt, boot_info &out, std::string &err )
{
    if( opt.conninfo.empty() ) {
        err = "falta DATABASE_URL en el entorno";
        return false;
    }
    if( !server_characters::is_valid_slug( opt.world_slug ) ) {
        err = "--world-slug inválido (se espera ^[a-z0-9-]{1,64}$)";
        return false;
    }
    std::unique_ptr<server_db> db = server_db::connect( opt.conninfo, err );
    if( !db ) {
        err = "no se pudo conectar a PostgreSQL: " + err;
        return false;
    }
    if( !server_characters::world_id_by_slug( *db, opt.world_slug, out.world_id, err ) ) {
        err = "mundo '" + opt.world_slug + "': " + err;
        return false;
    }
    // Rows whose data.id is not a plain integer (or '{}') do not count; a
    // single bad row must not stop the server from booting.
    const db_result q = db->query(
                            "select coalesce(max(case when jsonb_typeof(data->'id') = 'number' and "
                            "(data->>'id') ~ '^[0-9]{1,9}$' then (data->>'id')::int end), 0) "
                            "from characters where world_id = $1::uuid", { out.world_id } );
    if( !q.ok ) {
        err = "no se pudo leer el id máximo de personaje: " + q.sqlstate + " " + q.error;
        return false;
    }
    out.max_character_id = std::atoi( q.value( 0, 0 ).c_str() );
    return true;
}

struct runtime::impl {
    struct session {
        uint32_t client_id = 0;
        std::string account;
        std::string character_id;
        avatar *av = nullptr;
        std::string source; // "new", "row", "handoff"
        uint64_t last_hash = 0;
        bool has_hash = false;
        std::vector<std::pair<bodypart_id, int>> hp_snapshot;
    };
    struct handoff {
        std::string json;
        steady::time_point departed;
    };
    struct death {
        std::string cause;
        steady::time_point at;
        bool forgotten = false;
        steady::time_point forgotten_at;
        int retries = 0;
    };

    explicit impl( NetServer &s ) : server( s ) {}

    NetServer &server;
    options opt;
    boot_info info;
    std::unique_ptr<admission_gate> gate;
    db_writer writer;
    row_reader reader;
    std::map<uint32_t, session> sessions;
    std::map<std::string, handoff> handoffs;
    std::map<std::string, death> deaths;
    std::map<std::string, steady::time_point> awaiting_reads;
    // Re-reads deferred until the writer drained a character's old jobs.
    std::map<std::string, steady::time_point> retry_reads;
    // Characters to forget in the writer once their jobs are gone (kicked
    // after a conflict or a permanent save failure).
    std::set<std::string> to_forget;
    uint64_t saves_failed = 0;
    std::shared_ptr<std::atomic<bool>> db_down = std::make_shared<std::atomic<bool>>( false );
    // TEST HOOK "hold_admissions": pump() leaves the gate's tick() alone until
    // then (default: the past, i.e. inert; only handle_test() moves it).
    steady::time_point hold_admissions_until{};
    int steps_since_batch = 0;
    steady::time_point last_purge = steady::now();
    bool started = false;
    bool shut = false;

    // Counters (heartbeat and test hooks).
    uint64_t saves_enqueued = 0;
    uint64_t saves_skipped = 0;
    uint64_t saves_refused = 0;
    uint64_t clock_enqueued = 0;
    uint64_t batches = 0;
    uint64_t conflicts = 0;
    uint64_t deaths_count = 0;
    uint64_t denials = 0;
    uint64_t loads = 0;
    uint64_t creations = 0;

    // ---------------------------------------------------------------- helpers
    void audit( const std::string &account, const std::string &event, const std::string &payload ) {
        if( !writer.enqueue_audit( info.world_id, account, event, payload ) ) {
            plog( "AVISO: auditoría '" + event + "' no encolada" );
        }
    }

    session *session_of_character( const std::string &id ) {
        for( auto &kv : sessions ) {
            if( kv.second.character_id == id ) {
                return &kv.second;
            }
        }
        return nullptr;
    }

    // Serializes on the tick thread and enqueues the versioned save.
    bool enqueue_session_save( session &s, bool only_if_changed ) {
        const std::string json = store_text( *s.av );
        const uint64_t h = fnv1a64( json );
        if( only_if_changed && s.has_hash && h == s.last_hash ) {
            ++saves_skipped;
            return false;
        }
        const tripoint_abs_ms p = s.av->pos_abs();
        if( writer.enqueue_save( s.character_id, json, p.x(), p.y(), p.z(), savegame_version ) ) {
            s.last_hash = h;
            s.has_hash = true;
            ++saves_enqueued;
            return true;
        }
        ++saves_refused;
        plog( "AVISO: guardado de " + s.character_id + " rechazado por el escritor (detenido, "
              "bloqueado tras un conflicto o personaje muerto)" );
        return false;
    }

    void batch() {
        for( auto &kv : sessions ) {
            enqueue_session_save( kv.second, true );
        }
        if( writer.enqueue_clock( info.world_id, current_turn() ) ) {
            ++clock_enqueued;
        }
        steps_since_batch = 0;
        ++batches;
    }

    void send_died( uint32_t cid, const std::string &character_id ) {
        NetCharacterDied m;
        std::memset( &m, 0, sizeof( m ) );
        m.header.type = NET_MSG_CHARACTER_DIED;
        std::strncpy( m.character_id, character_id.c_str(), sizeof( m.character_id ) - 1 );
        server.send_to( cid, &m, sizeof( m ), true );
    }

    // Removes the avatar of a session from the game (no save).
    void drop_session( std::map<uint32_t, session>::iterator it ) {
        if( it->second.av != nullptr ) {
            g->remove_avatar( *it->second.av );
        }
        sessions.erase( it );
    }

    // ------------------------------------------------------------- lifecycle
    void depart( uint32_t cid, const char *event ) {
        auto it = sessions.find( cid );
        if( it == sessions.end() ) {
            return;
        }
        session &s = it->second;
        std::string json;
        try {
            json = store_text( *s.av );
            const tripoint_abs_ms p = s.av->pos_abs();
            if( writer.enqueue_save( s.character_id, json, p.x(), p.y(), p.z(), savegame_version ) ) {
                ++saves_enqueued;
            } else {
                ++saves_refused;
                plog( "AVISO: guardado final de " + s.character_id + " rechazado por el escritor" );
            }
        } catch( const std::exception &e ) {
            plog( "ERROR: no se pudo serializar " + s.character_id + " al salir: " + e.what() );
        }
        audit( s.account, event, "{\"character\":" + jstr( s.character_id ) + ",\"client\":" +
               std::to_string( cid ) + "}" );
        if( !json.empty() ) {
            handoffs[s.character_id] = handoff{ json, steady::now() };
        }
        plog( std::string( event ) + ": cliente " + std::to_string( cid ) + " personaje " +
              s.character_id + " guardado y retirado" );
        drop_session( it );
    }

    void deny( uint32_t cid, const std::string &account, const std::string &character,
               const std::string &reason, const std::string &detail ) {
        gate->deny( cid, NetReject::unavailable );
        ++denials;
        audit( account, "character_load_denied", "{\"character\":" + jstr( character ) + ",\"reason\":" +
               jstr( reason ) + "}" );
        plog( "admisión NEGADA tras admitir: cliente " + std::to_string( cid ) + " personaje " + character +
              " motivo " + reason + ( detail.empty() ? "" : " (" + detail + ")" ) + "; la fila no se toca" );
    }

    // Builds an avatar from stored JSON on the tick thread (the server-side
    // extension of add_extra_avatar for a loaded character).
    avatar *build_loaded( const std::string &json, int loading_version, int data_id,
                          std::string &reason, std::string &err ) {
        std::unique_ptr<avatar> fresh = std::make_unique<avatar>();
        std::string text = json;
        const int dropped_missions = filter_mission_refs( text, data_id );
        if( dropped_missions > 0 ) {
            plog( "personaje con data.id " + std::to_string( data_id ) + ": " + std::to_string(
                      dropped_missions ) + " referencias a misiones ajenas o desconocidas descartadas antes de cargar" );
        }
        try {
            loading_version_pin pin( loading_version );
            swap_avatar as_loaded( *fresh );
            JsonValue jv = json_loader::from_string( text );
            JsonObject jo = jv.get_object();
            jo.allow_omitted_members();
            fresh->deserialize( jo );
        } catch( const std::exception &e ) {
            reason = "load_exception";
            err = e.what();
            return nullptr;
        }
        const int id = fresh->getID().get_value();
        if( id <= 0 || id != data_id ) {
            reason = "invariant";
            err = "id cargado " + std::to_string( id ) + " != data.id " + std::to_string( data_id );
            return nullptr;
        }
        if( fresh->name.empty() ) {
            reason = "invariant";
            err = "nombre vacío";
            return nullptr;
        }
        for( const bodypart_id &bp : fresh->get_all_body_parts() ) {
            if( fresh->get_part_hp_max( bp ) <= 0 ) {
                reason = "invariant";
                err = "parte del cuerpo con hp_max <= 0: " + bp.id().str();
                return nullptr;
            }
        }
        if( fresh->is_dead_state() ) {
            reason = "invariant";
            err = "el personaje guardado está en estado muerto";
            return nullptr;
        }
        // The stored id is KEPT (item locations, missions and followers
        // reference it); a live entity with the same id denies the admission.
        for( const avatar *a : g->all_avatars() ) {
            if( a->getID().get_value() == id ) {
                reason = "id_collision";
                err = "id " + std::to_string( id ) + " en uso por otro avatar";
                return nullptr;
            }
        }
        if( g->critter_by_id<npc>( fresh->getID() ) != nullptr ) {
            reason = "id_collision";
            err = "id " + std::to_string( id ) + " en uso por un NPC";
            return nullptr;
        }
        // Counters above the restored ids: NPCs, missions and items created
        // later never reuse them.
        const int64_t top_uid = max_item_uid( *fresh );
        if( top_uid < 0 || top_uid >= max_stored_item_uid ) {
            reason = "uid_out_of_range";
            err = "uid de objeto " + std::to_string( top_uid ) + " fuera de rango";
            return nullptr;
        }
        server_zone::id_counters want;
        want.next_npc_id = id + 1;
        want.next_item_uid = top_uid + 1;
        server_zone::raise_ids( want );

        map &here = get_map();
        const tripoint_abs_ms saved = fresh->pos_abs();
        std::optional<tripoint_bub_ms> spot;
        if( here.inbounds( saved ) ) {
            spot = free_tile_near( here, here.get_bub( saved ), 0, SEEX * 2 );
        }
        if( !spot ) {
            plog( "AVISO: la posición guardada " + std::to_string( saved.x() ) + "," + std::to_string(
                      saved.y() ) + "," + std::to_string( saved.z() ) + " está fuera de la burbuja o sin casilla "
                  "libre cerca: se coloca junto al avatar primario" );
            spot = free_tile_near( here, g->all_avatars().front()->pos_bub(), 1, SEEX * 2 );
        }
        if( !spot ) {
            reason = "no_free_tile";
            err = "sin casilla libre";
            return nullptr;
        }
        fresh->setpos( here, *spot );
        sanitize_loaded( *fresh );
        return &g->add_avatar( std::move( fresh ) );
    }

    // References that only make sense in the session that saved them are
    // dropped (the vehicle, mount and target of then are not there now):
    // riding/mount, vehicle presence and control, grab, last target. An
    // activity with any target that does not resolve is cancelled (targets
    // inside containers or on an extra avatar never resolve after a load:
    // Task 7); the activity backlog and the destination activity are always
    // cleared (they chain from the dropped context). Missions are NOT touched
    // here: avatar::remove_active_mission would erase the world mission
    // (use-after-free for its other holders); foreign or unknown mission ids
    // were already filtered out of the JSON before loading
    // (filter_mission_refs).
    void sanitize_loaded( avatar &a ) {
        swap_avatar as_a( a );
        a.remove_effect( effect_riding );
        a.mounted_creature = nullptr;
        a.mounted_creature_id = 0;
        a.in_vehicle = false;
        a.controlling_vehicle = false;
        a.grab( object_type::NONE );
        a.last_target.reset();
        a.last_target_pos = std::nullopt;
        bool unresolved = false;
        for( const item_location &t : a.activity.targets ) {
            unresolved = unresolved || !t || t.get_item() == nullptr;
        }
        if( a.activity && unresolved ) {
            a.cancel_activity();
        }
        a.backlog.clear();
        a.clear_destination_activity();
    }

    void admit( const admission_event &e ) {
        const server_characters::stored_character &row = e.result.character;
        const uint32_t cid = e.client_id;
        const std::string &account = e.account;
        // One tick() can hand over several results of an account: a later one
        // replaced this connection in the same batch. It is already closing
        // (no `disconnected` will follow), so nothing may be built for it: no
        // avatar, session or writer entry, and its handoff stays for the
        // newer connection.
        if( !gate->is_admitted( cid ) ) {
            plog( "admisión obsoleta ignorada: cliente " + std::to_string( cid ) + " personaje " + row.id +
                  " ya no está admitido (reemplazado en el mismo tick)" );
            return;
        }
        if( deaths.count( row.id ) != 0 ) {
            deny( cid, account, row.id, "death_pending", "su muerte aún no está escrita" );
            return;
        }
        if( session_of_character( row.id ) != nullptr ) {
            deny( cid, account, row.id, "already_in_game", "el personaje ya tiene un avatar" );
            return;
        }
        std::string json;
        std::string source;
        int loading_version = savegame_version;
        bool is_new = false;
        if( awaiting_reads.count( row.id ) != 0 ) {
            // A conflict of this character is being resolved: neither its
            // in-memory state nor the row can be trusted until the re-read.
            deny( cid, account, row.id, "conflict_pending", "relectura tras un conflicto en curso" );
            return;
        }
        auto h = handoffs.find( row.id );
        if( h != handoffs.end() && writer.expected_version( row.id ).has_value() ) {
            // Departed recently and still registered in the writer: its
            // in-memory state is at least as new as anything queued or
            // written (the row the gate read may predate the final save).
            json = h->second.json;
            source = "handoff";
            handoffs.erase( h );
        } else {
            if( h != handoffs.end() ) {
                handoffs.erase( h );
            }
            // The row path re-registers the character with the row's version:
            // only on a CLEAN writer entry. With jobs of an earlier session
            // still pending (or in flight) a re-registration would re-enable
            // them against the new version and an old save could land on the
            // newer row: refuse until the writer drained them.
            if( writer.expected_version( row.id ).has_value() && !writer.forget_character( row.id ) ) {
                deny( cid, account, row.id, "writer_busy",
                      "el escritor aún tiene trabajos de una sesión anterior" );
                return;
            }
            if( !row.savegame_version.has_value() ) {
                if( row.data != "{}" ) {
                    deny( cid, account, row.id, "null_version_with_data",
                          "savegame_version NULL con data no vacía" );
                    return;
                }
                is_new = true;
                source = "new";
            } else if( *row.savegame_version > savegame_version ) {
                deny( cid, account, row.id, "newer_version", "savegame_version " +
                      std::to_string( *row.savegame_version ) + " > motor " + std::to_string( savegame_version ) );
                return;
            } else if( row.data == "{}" ) {
                deny( cid, account, row.id, "version_without_data", "savegame_version sin data" );
                return;
            } else {
                json = row.data;
                source = "row";
                loading_version = *row.savegame_version;
            }
        }
        avatar *av = nullptr;
        std::string err;
        if( is_new ) {
            av = server_headless::add_extra_avatar( row.name, err );
            if( av == nullptr ) {
                deny( cid, account, row.id, "create_failed", err );
                return;
            }
        } else {
            int data_id = 0;
            if( !validate_stored( json, data_id, err ) ) {
                deny( cid, account, row.id, "invalid_data", err );
                return;
            }
            std::string reason;
            av = build_loaded( json, loading_version, data_id, reason, err );
            if( av == nullptr ) {
                deny( cid, account, row.id, reason, err );
                return;
            }
        }
        if( source != "handoff" ) {
            // The writer is idle for this character here (never registered,
            // forgotten after its jobs drained, or blocked by a conflict):
            // the version comes from the row the gate just read.
            writer.register_character( row.id, row.version );
        }
        to_forget.erase( row.id );
        session s;
        s.client_id = cid;
        s.account = account;
        s.character_id = row.id;
        s.av = av;
        s.source = source;
        session &ref = sessions[cid] = s;
        ++loads;
        if( is_new ) {
            ++creations;
            enqueue_session_save( ref, false ); // saved at once on creation
            audit( account, "character_created", "{\"character\":" + jstr( row.id ) + ",\"client\":" +
                   std::to_string( cid ) + "}" );
        } else {
            audit( account, "character_loaded", "{\"character\":" + jstr( row.id ) + ",\"client\":" +
                   std::to_string( cid ) + ",\"source\":" + jstr( source ) + ",\"version\":" +
                   std::to_string( row.version ) + "}" );
        }
        const tripoint_abs_ms p = av->pos_abs();
        plog( "avatar listo: cliente " + std::to_string( cid ) + " personaje " + row.id + " id " +
              std::to_string( av->getID().get_value() ) + " origen " + source + " en " + std::to_string( p.x() ) +
              "," + std::to_string( p.y() ) + "," + std::to_string( p.z() ) );
    }

    void die( uint32_t cid ) {
        auto it = sessions.find( cid );
        if( it == sessions.end() ) {
            return;
        }
        session &s = it->second;
        const std::string cause = "dead_state";
        if( !writer.enqueue_mark_dead( s.character_id, cause ) ) {
            plog( "AVISO: mark_dead de " + s.character_id + " rechazado: se relee la fila" );
            request_read( s.character_id );
        }
        deaths[s.character_id] = death{ cause, steady::now(), false, steady::time_point(), 0 };
        handoffs.erase( s.character_id );
        ++deaths_count;
        audit( s.account, "character_death", "{\"character\":" + jstr( s.character_id ) + ",\"cause\":" +
               jstr( cause ) + ",\"turn\":" + std::to_string( current_turn() ) + "}" );
        send_died( cid, s.character_id );
        gate->deny( cid, NetReject::none );
        plog( "MUERTE: cliente " + std::to_string( cid ) + " personaje " + s.character_id +
              " (mark_dead encolado; no se guarda nada más)" );
        drop_session( it );
    }

    void check_deaths() {
        std::vector<uint32_t> dead;
        for( const auto &kv : sessions ) {
            if( kv.second.av->is_dead_state() ) {
                dead.push_back( kv.first );
            }
        }
        for( const uint32_t cid : dead ) {
            die( cid );
        }
    }

    void request_read( const std::string &id ) {
        if( awaiting_reads.count( id ) == 0 ) {
            awaiting_reads[id] = steady::now();
            reader.request( id );
        }
    }

    // A version conflict (or a job skipped after one): never overwrite;
    // re-read the row and decide (on_read).
    void on_conflict( const std::string &id, const std::string &job, bool real_conflict = true ) {
        if( real_conflict ) {
            ++conflicts;
        }
        plog( std::string( real_conflict ? "CONFLICTO de versión" : "trabajo saltado tras un conflicto" ) +
              " en '" + job + "' de " + id + ": se relee la fila" );
        request_read( id );
    }

    void on_read( const row_reader::result &r ) {
        awaiting_reads.erase( r.id );
        auto d = deaths.find( r.id );
        const bool alive = r.found && r.status == "alive";
        if( d != deaths.end() ) {
            if( alive ) {
                // The death was skipped: enqueue it again with the row's
                // version, on a CLEAN writer entry only (older saves of the
                // character still pending would otherwise be re-enabled
                // against the new version). Busy: read again a bit later.
                if( writer.expected_version( r.id ).has_value() && !writer.forget_character( r.id ) ) {
                    retry_reads[r.id] = steady::now() + std::chrono::seconds( 1 );
                    plog( "muerte de " + r.id + ": el escritor aún tiene trabajos viejos; se relee luego" );
                    return;
                }
                writer.register_character( r.id, r.version );
                writer.enqueue_mark_dead( r.id, d->second.cause );
                plog( "muerte de " + r.id + " reencolada tras el conflicto (version " +
                      std::to_string( r.version ) + ")" );
            } else {
                plog( "muerte de " + r.id + " ya reflejada en la fila (" + r.status + ")" );
            }
            return;
        }
        handoffs.erase( r.id );
        for( auto it = sessions.begin(); it != sessions.end(); ++it ) {
            if( it->second.character_id != r.id ) {
                continue;
            }
            // Someone else wrote this row (or it is dead/missing): the
            // in-memory avatar is no longer authoritative. The client is
            // closed WITHOUT saving; its next admission loads the row.
            const uint32_t cid = it->first;
            audit( it->second.account, "character_conflict", "{\"character\":" + jstr( r.id ) +
                   ",\"version\":" + std::to_string( r.version ) + ",\"reason\":" +
                   jstr( alive ? "row_changed" : "row_not_alive" ) + "}" );
            gate->deny( cid, NetReject::unavailable );
            plog( "conflicto: cliente " + std::to_string( cid ) + " expulsado SIN guardar; la fila (" +
                  ( r.found ? r.status : std::string( "ausente" ) ) + ", version " + std::to_string( r.version ) +
                  ") manda" );
            drop_session( it );
            break;
        }
        // The writer entry stays blocked until its jobs are gone; it is
        // forgotten then (purge), so the next admission registers cleanly.
        to_forget.insert( r.id );
    }

    // A save that failed PERMANENTLY (e.g. 22P05/22021: the avatar JSON
    // cannot be stored): playing on would be playing without persistence,
    // so the player is closed (unavailable) without another save; the row
    // keeps the last good save. A departed character keeps its in-memory
    // state (handoff) until the retention purge.
    void on_save_failed( const std::string &id, const std::string &sqlstate ) {
        for( auto it = sessions.begin(); it != sessions.end(); ++it ) {
            if( it->second.character_id != id ) {
                continue;
            }
            const uint32_t cid = it->first;
            ++saves_failed;
            audit( it->second.account, "character_save_failed", "{\"character\":" + jstr( id ) +
                   ",\"reason\":" + jstr( sqlstate.empty() ? "permanent" : sqlstate ) + "}" );
            gate->deny( cid, NetReject::unavailable );
            plog( "guardado fallido de forma permanente: cliente " + std::to_string( cid ) + " personaje " + id +
                  " motivo save_failed (SQLSTATE " + sqlstate + "): expulsado sin guardar; la fila conserva el "
                  "último guardado bueno" );
            drop_session( it );
            to_forget.insert( id );
            return;
        }
        ++saves_failed;
        plog( "AVISO: guardado de " + id + " (sin sesión) falló de forma permanente (SQLSTATE " + sqlstate +
              "); su estado solo sigue en memoria hasta la purga" );
    }

    void handle_writer_events() {
        for( const db_event &e : writer.poll_events() ) {
            switch( e.kind ) {
                case db_event_kind::conflict:
                case db_event_kind::skipped:
                    if( !e.character_id.empty() ) {
                        on_conflict( e.character_id, e.job, e.kind == db_event_kind::conflict );
                    }
                    break;
                case db_event_kind::permanent_failure:
                    if( e.job == "mark_dead" && !e.character_id.empty() ) {
                        auto d = deaths.find( e.character_id );
                        if( d != deaths.end() && ++d->second.retries <= 3 ) {
                            writer.enqueue_mark_dead( e.character_id, d->second.cause );
                        }
                    }
                    if( e.job == "save" && !e.character_id.empty() ) {
                        on_save_failed( e.character_id, e.sqlstate );
                    }
                    plog( "ERROR permanente del escritor en '" + e.job + "' " + e.character_id + " " +
                          e.sqlstate + ": " + e.message );
                    break;
                case db_event_kind::stalled:
                case db_event_kind::worker_error:
                case db_event_kind::recovered:
                    plog( std::string( "escritor: " ) + db_event_kind_name( e.kind ) + " " + e.job + " " +
                          e.character_id + " " + e.sqlstate );
                    break;
            }
        }
    }

    // Frees what is no longer needed (writer entries, handoffs, deaths).
    void purge( bool force_handoffs ) {
        const steady::time_point now = steady::now();
        for( auto it = to_forget.begin(); it != to_forget.end(); ) {
            if( session_of_character( *it ) != nullptr ) {
                it = to_forget.erase( it ); // admitted again meanwhile
            } else if( writer.forget_character( *it ) || !writer.expected_version( *it ) ) {
                it = to_forget.erase( it );
            } else {
                ++it;
            }
        }
        for( auto it = retry_reads.begin(); it != retry_reads.end(); ) {
            if( now >= it->second ) {
                request_read( it->first );
                it = retry_reads.erase( it );
            } else {
                ++it;
            }
        }
        for( auto it = handoffs.begin(); it != handoffs.end(); ) {
            const bool old = now - it->second.departed >= std::chrono::seconds( opt.handoff_retention_s );
            if( ( old || force_handoffs ) && writer.forget_character( it->first ) ) {
                it = handoffs.erase( it );
            } else if( ( old || force_handoffs ) && !writer.expected_version( it->first ) ) {
                it = handoffs.erase( it );
            } else {
                ++it;
            }
        }
        for( auto it = deaths.begin(); it != deaths.end(); ) {
            if( awaiting_reads.count( it->first ) == 0 && !it->second.forgotten &&
                writer.forget_character( it->first ) ) {
                it->second.forgotten = true;
                it->second.forgotten_at = now;
            }
            if( it->second.forgotten && now - it->second.forgotten_at >= std::chrono::seconds(
                    recent_death_s ) ) {
                it = deaths.erase( it );
            } else {
                ++it;
            }
        }
    }

    void process_events( const std::vector<admission_event> &events ) {
        // Departures FIRST (replaced/disconnected): a `replaced` of the old
        // connection and the `admitted` of the new one can come in the same
        // batch; the old avatar is saved and removed (its state handed off)
        // before the new avatar is built.
        for( const admission_event &e : events ) {
            if( e.type == admission_event::kind::replaced ) {
                depart( e.client_id, "character_replaced" );
            } else if( e.type == admission_event::kind::disconnected ) {
                depart( e.client_id, "character_disconnect" );
            }
        }
        for( const admission_event &e : events ) {
            if( e.type == admission_event::kind::admitted ) {
                admit( e );
            }
        }
    }

    // ------------------------------------------------------------ test hooks
    std::string status_of( const session &s ) {
        const avatar &a = *s.av;
        const tripoint_abs_ms p = a.pos_abs();
        const bodypart_id arm_l( "arm_l" );
        long long ammo = 0;
        for( const item *it : a.items_with( []( const item & ) {
        return true;
    } ) ) {
            if( it->typeId() == itype_9mm ) {
                ammo += it->charges;
            }
        }
        const SkillLevel &sk = a.get_skill_level_object( skill_survival );
        bool target_ok = false;
        std::string act = "none";
        if( a.activity ) {
            act = a.activity.id().str();
            if( !a.activity.targets.empty() ) {
                const item_location &t = a.activity.targets.front();
                target_ok = static_cast<bool>( t ) && t.get_item() != nullptr;
            }
        }
        const std::optional<int> wv = writer.expected_version( s.character_id );
        const std::string dangling = std::string( " in_vehicle=" ) + ( a.in_vehicle ? "1" : "0" ) +
                                     " controlling=" + ( a.controlling_vehicle ? "1" : "0" ) + " grab=" +
                                     ( a.grab_point == tripoint_rel_ms::zero ? "0" : "1" ) + " riding=" +
                                     ( a.has_effect( effect_riding ) ? "1" : "0" ) + " mounted=" +
                                     ( a.mounted_creature ? "1" : "0" ) + " last_target=" +
                                     ( a.last_target.lock() ? "1" : "0" ) + " backlog=" + std::to_string( a.backlog.size() ) +
                                     " destination=" + ( a.has_destination_activity() ? "1" : "0" ) +
                                     " missions=" + std::to_string( a.get_active_missions().size() ) + " active_mission=" +
                                     std::to_string( a.get_active_mission() ? a.get_active_mission()->get_id() : -1 );
        return "ok" + dangling + " uuid=" + s.character_id + " id=" + std::to_string( a.getID().get_value() ) + " x=" +
               std::to_string( p.x() ) + " y=" + std::to_string( p.y() ) + " z=" + std::to_string( p.z() ) +
               " hp_arm_l=" + std::to_string( a.get_part_hp_cur( arm_l ) ) + " hpmax_arm_l=" + std::to_string(
                   a.get_part_hp_max( arm_l ) ) + " ammo=" + std::to_string( ammo ) + " skill=" + std::to_string(
                   sk.level() ) + " exercise=" + std::to_string( sk.exercise( true ) ) + " sv=" + std::to_string(
                   savegame_version ) + " avatars=" + std::to_string( g->all_avatars().size() ) + " conflicts=" +
               std::to_string( conflicts ) + " turn=" + std::to_string( current_turn() ) + " source=" + s.source +
               " activity=" + act + " target_ok=" + ( target_ok ? "1" : "0" ) + " version=" + ( wv ?
                       std::to_string( *wv ) : std::string( "none" ) ) + " saves=" + std::to_string( saves_enqueued ) +
               " skipped=" + std::to_string( saves_skipped ) + " batches=" + std::to_string( batches );
    }

    bool move_avatar( avatar &a, int min_dist, int max_dist ) {
        map &here = get_map();
        const std::optional<tripoint_bub_ms> p = free_tile_near( here, a.pos_bub(), min_dist, max_dist );
        if( !p ) {
            return false;
        }
        a.setpos( here, *p );
        return true;
    }

    std::string handle_test( uint32_t cid, const std::string &text ) {
        std::istringstream is( text );
        std::string cmd;
        std::string arg;
        is >> cmd >> arg;
        if( cmd == "stop" ) {
            if( opt.request_stop ) {
                opt.request_stop();
            }
            return "ok";
        }
        if( cmd == "db_down" ) {
            db_down->store( arg == "1" );
            return std::string( "ok db_down=" ) + ( db_down->load() ? "1" : "0" );
        }
        if( cmd == "purge_handoff" ) {
            purge( true );
            return "ok remaining_for=" + std::to_string( handoffs.size() );
        }
        if( cmd == "hold_admissions" || cmd == "gate_stats" ) {
            // Stalls the application of admission results (the network keeps
            // being served), so several finished admissions reach one tick.
            // Seconds, 0 releases; it expires by itself after at most 20 s.
            if( cmd == "hold_admissions" ) {
                hold_admissions_until = steady::now() + std::chrono::seconds(
                                            std::clamp( std::atoi( arg.c_str() ), 0, 20 ) );
            }
            const server_admission::gate_stats gs = gate->stats();
            return "ok enqueued=" + std::to_string( gs.enqueued ) + " queued=" + std::to_string( gs.queued ) +
                   " in_flight=" + ( gs.in_flight ? "1" : "0" ) + " avatars=" + std::to_string(
                       g->all_avatars().size() );
        }
        if( cmd == "force_conflict" ) {
            // As if the writer had reported a version conflict for `arg`.
            on_conflict( arg, "save(test)" );
            return "ok";
        }
        auto it = sessions.find( cid );
        if( it == sessions.end() ) {
            return "err sin avatar para este cliente";
        }
        session &s = it->second;
        avatar &a = *s.av;
        if( cmd == "status" ) {
            return status_of( s );
        }
        if( cmd == "mutate" ) {
            if( !move_avatar( a, 3, 8 ) ) {
                return "err sin casilla para mover";
            }
            const bodypart_id arm_l( "arm_l" );
            a.set_part_hp_cur( arm_l, std::max( 1, a.get_part_hp_max( arm_l ) - 7 ) );
            item bp( itype_backpack );
            const ret_val<void> r1 = bp.put_in( item( itype_9mm, calendar::turn, 23 ), pocket_type::CONTAINER );
            const ret_val<void> r2 = bp.put_in( item( itype_rock ), pocket_type::CONTAINER );
            if( !r1.success() || !r2.success() ) {
                return "err no se pudo llenar la mochila";
            }
            {
                swap_avatar as_a( a );
                if( !a.wear_item( bp, false ) ) {
                    return "err wear_item(backpack)";
                }
            }
            a.set_skill_level( skill_survival, 3 );
            a.get_skill_level_object( skill_survival ).set_exercise( 1234, true );
            return status_of( s );
        }
        if( cmd == "move" ) {
            if( !move_avatar( a, 2, 8 ) ) {
                return "err sin casilla para mover";
            }
            return status_of( s );
        }
        if( cmd == "save_batch" ) {
            const uint64_t e0 = saves_enqueued;
            const uint64_t s0 = saves_skipped;
            batch();
            return "ok enqueued=" + std::to_string( saves_enqueued - e0 ) + " skipped=" + std::to_string(
                       saves_skipped - s0 );
        }
        if( cmd == "hash_check" ) {
            const bool det = store_text( a ) == store_text( a );
            batch();
            const uint64_t e0 = saves_enqueued;
            const uint64_t s0 = saves_skipped;
            batch();
            return std::string( "ok deterministic=" ) + ( det ? "1" : "0" ) + " second_enqueued=" +
                   std::to_string( saves_enqueued - e0 ) + " second_skipped=" + std::to_string(
                       saves_skipped - s0 ) + " clock_enqueued=" + std::to_string( clock_enqueued );
        }
        if( cmd == "save_world" ) {
            std::string err;
            return server_headless::save_world( err ) ? "ok" : "err " + err;
        }
        if( cmd == "spawn_npc" ) {
            shared_ptr_fast<npc> n = make_shared_fast<npc>();
            n->randomize();
            const server_zone::id_counters ids = server_zone::peek_ids();
            return "ok npc_id=" + std::to_string( n->getID().get_value() ) + " next_npc_id=" +
                   std::to_string( ids.next_npc_id ) + " next_item_uid=" + std::to_string( ids.next_item_uid ) +
                   " max_uid=" + std::to_string( max_item_uid( a ) );
        }
        if( cmd == "dangle" ) {
            // References that only make sense in the session that saved them.
            a.in_vehicle = true;
            a.controlling_vehicle = true;
            a.grab_point = tripoint_rel_ms( 1, 0, 0 );
            {
                swap_avatar as_a( a );
                a.add_effect( effect_riding, 1_turns, true );
            }
            return status_of( s );
        }
        if( cmd == "make_mission" ) {
            // A real IN-PROGRESS world mission assigned to THIS avatar (built
            // through the save-file reader: mission::assign needs an NPC).
            const int uid = g->assign_mission_id();
            mission m;
            const JsonValue jv = json_loader::from_string( "{\"type_id\":\"MISSION_NULL\",\"uid\":" +
                                 std::to_string( uid ) + ",\"target\":[0,0,0],\"npc_id\":-1,\"player_id\":" +
                                 std::to_string( a.getID().get_value() ) + "}" );
            m.deserialize( jv.get_object() );
            mission::add_existing( m );
            const mission *w = mission::find( uid, true );
            return "ok uid=" + std::to_string( uid ) + " in_progress=" + ( w && w->in_progress() ? "1" : "0" );
        }
        if( cmd == "mission_exists" ) {
            const mission *w = mission::find( std::atoi( arg.c_str() ), true );
            return std::string( "ok exists=" ) + ( w ? "1" : "0" ) + " assigned=" + std::to_string( w ?
                    w->get_assigned_player_id().get_value() : 0 ) + " in_progress=" + ( w && w->in_progress() ? "1" :
                            "0" );
        }
        if( cmd == "monster_tempid" ) {
            // Temporary id of a live monster in the bubble (what a save
            // writes for mounted_creature / last_target).
            for( monster &critter : g->all_monsters() ) {
                return "ok tempid=" + std::to_string( g->critter_tracker->temporary_id( critter ) );
            }
            return "err sin monstruos en la burbuja";
        }
        if( cmd == "poison_name" ) {
            // An embedded NUL: JsonOut writes \u0000, jsonb rejects it (22P05,
            // a permanent failure of the save).
            a.name = std::string( "perstest\0poison", 15 );
            return "ok";
        }
        if( cmd == "goto" ) {
            // Puts this avatar on the tile x,y,z (absolute) even if another
            // avatar's saved position is there (placement test).
            std::istringstream ps( text );
            std::string c0;
            int x = 0;
            int y = 0;
            int z = 0;
            ps >> c0 >> x >> y >> z;
            map &here = get_map();
            const tripoint_abs_ms p( x, y, z );
            if( !here.inbounds( p ) || !here.passable( here.get_bub( p ) ) ) {
                return "err casilla no válida";
            }
            a.setpos( here, here.get_bub( p ) );
            return status_of( s );
        }
        if( cmd == "kill" ) {
            for( const bodypart_id &bp : a.get_all_body_parts() ) {
                a.set_part_hp_cur( bp, 0 );
            }
            return "ok";
        }
        if( cmd == "activity" ) {
            // An activity whose target is an item INSIDE a worn container
            // (Task 7: nested uids change on every load).
            for( item_location &top : a.top_items_loc() ) {
                if( top->typeId() != itype_backpack ) {
                    continue;
                }
                for( item *in : top->all_items_top( pocket_type::CONTAINER ) ) {
                    if( in->typeId() != itype_9mm ) {
                        continue;
                    }
                    player_activity act( ACT_REPAIR_ITEM, 1000000 );
                    act.targets.emplace_back( top, in );
                    {
                        swap_avatar as_a( a );
                        a.assign_activity( act );
                    }
                    return status_of( s );
                }
            }
            return "err sin 9mm dentro de la mochila (usar mutate antes)";
        }
        return "err comando desconocido";
    }

    void reply_test( uint32_t cid, const std::string &text ) {
        std::string out = text.substr( 0, persist_test_max_text );
        std::vector<uint8_t> pkt( sizeof( NetHeader ) + out.size() );
        NetHeader h;
        h.type = NET_MSG_PERSIST_TEST;
        h.sequence = 0;
        std::memcpy( pkt.data(), &h, sizeof( h ) );
        std::memcpy( pkt.data() + sizeof( h ), out.data(), out.size() );
        server.send_to( cid, pkt.data(), pkt.size(), true );
    }
};

runtime::runtime( NetServer &server ) : p_( std::make_unique<impl>( server ) ) {}

runtime::~runtime()
{
    shutdown();
}

bool runtime::start( const options &opt, const boot_info &info, std::string &err )
{
    impl &p = *p_;
    if( p.started ) {
        err = "la persistencia ya estaba arrancada";
        return false;
    }
    if( opt.save_interval_s < 1 || opt.max_players < 1 ) {
        err = "--save-interval-sec y --players deben ser >= 1";
        return false;
    }
    p.opt = opt;
    p.info = info;
    // Ids stored in the database (characters the world files may not
    // account for, e.g. after a kill -9) are reserved before anything else
    // can create an NPC.
    server_zone::id_counters want;
    want.next_npc_id = info.max_character_id + 1;
    server_zone::raise_ids( want );

    db_writer_options wo;
    if( opt.test_hooks ) {
        std::shared_ptr<std::atomic<bool>> flag = p.db_down;
        wo.fault_injector = [flag]( const std::string &, const std::string & ) {
            return flag->load() ? db_writer_fault::transient_before : db_writer_fault::none;
        };
    }
    if( !p.writer.start( opt.conninfo, wo, err ) ) {
        err = "escritor de BD: " + err;
        return false;
    }
    p.reader.start( opt.conninfo );

    gate_options go;
    go.conninfo = opt.conninfo;
    go.secret = opt.secret;
    go.world_id = info.world_id;
    go.max_admitted = static_cast<size_t>( opt.max_players );
    // ENet peers beyond --players: connections not admitted yet (capped by
    // max_unadmitted) plus admitted ones still closing (replaced/denied, up
    // to admitted_close_grace): at most one per player.
    p.server.set_peer_reserve( static_cast<int>( go.max_unadmitted ) + opt.max_players );
    p.gate = std::make_unique<admission_gate>( p.server, go );
    if( !p.gate->start( err ) ) {
        err = "puerta de admisión: " + err;
        p.writer.stop( false, 0 );
        p.reader.stop();
        return false;
    }
    p.started = true;
    plog( "persistencia activa: mundo " + opt.world_slug + " (" + info.world_id + "), guardado por "
          "lotes cada " + std::to_string( opt.save_interval_s ) + " turnos, máximo " +
          std::to_string( opt.max_players ) + " jugadores, ids reservados hasta " +
          std::to_string( info.max_character_id ) + ( opt.test_hooks ? ", GANCHOS DE PRUEBA ACTIVOS" : "" ) );
    return true;
}

void runtime::on_connect( const NetClientInfo &info )
{
    if( p_->started && !p_->shut ) {
        p_->gate->on_net_connect( info );
    }
}

void runtime::on_disconnect( uint32_t client_id )
{
    if( p_->started && !p_->shut ) {
        p_->gate->on_net_disconnect( client_id );
    }
}

bool runtime::on_message( uint32_t client_id, const uint8_t *data, size_t len )
{
    impl &p = *p_;
    if( !p.started || p.shut ) {
        return true;
    }
    if( p.gate->on_net_message( client_id, data, len ) ) {
        return true;
    }
    // A PING of a client that is not admitted also comes back false: never a
    // player's message.
    if( !p.gate->is_admitted( client_id ) ) {
        return true;
    }
    if( len >= sizeof( NetHeader ) && data[0] == static_cast<uint8_t>( NET_MSG_PERSIST_TEST ) ) {
        if( p.opt.test_hooks ) {
            const std::string text( reinterpret_cast<const char *>( data ) + sizeof( NetHeader ),
                                    std::min( len - sizeof( NetHeader ), persist_test_max_text ) );
            std::string answer;
            try {
                answer = p.handle_test( client_id, text );
            } catch( const std::exception &e ) {
                answer = std::string( "err excepción: " ) + e.what();
            }
            p.reply_test( client_id, answer );
        }
        return true;
    }
    return false;
}

void runtime::pump()
{
    impl &p = *p_;
    if( !p.started || p.shut ) {
        return;
    }
    try {
        if( steady::now() >= p.hold_admissions_until ) {
            p.process_events( p.gate->tick() );
        }
        p.handle_writer_events();
        for( const row_reader::result &r : p.reader.poll() ) {
            p.on_read( r );
        }
        const steady::time_point now = steady::now();
        if( now - p.last_purge >= std::chrono::seconds( 1 ) ) {
            p.last_purge = now;
            p.purge( false );
        }
    } catch( const std::exception &e ) {
        plog( std::string( "ERROR en el bombeo de persistencia: " ) + e.what() );
    }
}

void runtime::before_step()
{
    impl &p = *p_;
    if( !p.started || p.shut ) {
        return;
    }
    try {
        p.check_deaths();
        // The provisional "uncontrolled" policy of server_world_step.cpp heals
        // every extra avatar to full HP at the start of each step; it would
        // wipe persistent damage. Snapshot here, revert the heal after.
        for( auto &kv : p.sessions ) {
            impl::session &s = kv.second;
            s.hp_snapshot.clear();
            for( const bodypart_id &bp : s.av->get_all_body_parts() ) {
                s.hp_snapshot.emplace_back( bp, s.av->get_part_hp_cur( bp ) );
            }
        }
    } catch( const std::exception &e ) {
        plog( std::string( "ERROR antes del paso: " ) + e.what() );
    }
}

void runtime::after_step()
{
    impl &p = *p_;
    if( !p.started || p.shut ) {
        return;
    }
    try {
        for( auto &kv : p.sessions ) {
            impl::session &s = kv.second;
            // hp after = max (provisional heal) + damage taken during the step.
            for( const auto &snap : s.hp_snapshot ) {
                const int mx = s.av->get_part_hp_max( snap.first );
                const int now = s.av->get_part_hp_cur( snap.first );
                const int corrected = std::clamp( snap.second + ( now - mx ), 0, mx );
                if( corrected != now ) {
                    s.av->set_part_hp_cur( snap.first, corrected );
                }
            }
            s.hp_snapshot.clear();
        }
        p.check_deaths();
        if( ++p.steps_since_batch >= p.opt.save_interval_s ) {
            p.batch();
        }
    } catch( const std::exception &e ) {
        plog( std::string( "ERROR después del paso: " ) + e.what() );
    }
}

void runtime::shutdown()
{
    impl &p = *p_;
    if( !p.started || p.shut ) {
        return;
    }
    p.shut = true;
    plog( "apagado: guardados finales de " + std::to_string( p.sessions.size() ) +
          " personajes conectados" );
    for( auto &kv : p.sessions ) {
        try {
            p.enqueue_session_save( kv.second, false );
            p.audit( kv.second.account, "character_shutdown_save", "{\"character\":" + jstr(
                         kv.second.character_id ) + ",\"client\":" + std::to_string( kv.first ) + "}" );
        } catch( const std::exception &e ) {
            plog( "ERROR: guardado final de " + kv.second.character_id + ": " + e.what() );
        }
    }
    if( p.writer.enqueue_clock( p.info.world_id, current_turn() ) ) {
        ++p.clock_enqueued;
    }
    // Stop admitting (joins the admission worker: up to ~16 s), then drain
    // the writer while the database answers (T + up to ~16 s).
    p.gate->stop();
    p.reader.stop();
    const db_writer_stop_result r = p.writer.stop( true, p.opt.writer_stop_timeout_ms );
    plog( "escritor detenido: lost=" + std::to_string( r.lost ) + " elapsed_ms=" +
          std::to_string( r.elapsed_ms ) + ( r.lost > 0 ? " (AVISO: trabajos perdidos)" : "" ) );
}

std::string runtime::heartbeat() const
{
    const impl &p = *p_;
    if( !p.started ) {
        return "[persistence] inactiva";
    }
    const db_writer_stats ws = p.writer.stats();
    return "[persistence] jugadores=" + std::to_string( p.sessions.size() ) + " cola=" + std::to_string(
               ws.queued ) + " escritos=" + std::to_string( ws.completed ) + " guardados_encolados=" +
           std::to_string( p.saves_enqueued ) + " sin_cambios=" + std::to_string( p.saves_skipped ) +
           " reintentos=" + std::to_string( ws.retries ) + " conflictos=" + std::to_string( p.conflicts ) +
           " muertes=" + std::to_string( p.deaths_count ) + " negadas=" + std::to_string( p.denials ) +
           " fallos_guardado=" + std::to_string( p.saves_failed ) +
           " bd=" + ( ws.connected ? "ok" : "caida" );
}

} // namespace server_persistence
