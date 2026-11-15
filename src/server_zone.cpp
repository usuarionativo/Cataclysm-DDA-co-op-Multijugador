#include "server_zone.h"

#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "avatar.h"
#include "coordinates.h"
#include "creature_tracker.h"
#include "faction.h"
#include "game.h"
#include "json.h"
#include "json_loader.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "monster.h"
#include "npc.h"
#include "point.h"
#include "server_headless.h"
#include "server_world_step.h"
#include "weather.h"
#include "worldfactory.h"

// What a zone owns and what it shares (delivery-1 gate, Task 1).
//
// PER ZONE (members of `game`, reached through `g`): the reality bubble map
// (`game::m` / current_map), the avatar (`game::u`), the creature tracker
// (active monsters and NPCs), scent map, weather_manager, timed events,
// event_bus with its subscribers (stats, kill tracker, memorial, achievements,
// spell/EOC events), faction_manager, power networks, global_variables (EOC
// "global" variables!), unique_npcs, scenario pointer, gamemode, the
// next_npc_id / next_mission_id / next_item_uid counters and the weather seed.
//
// SHARED (process globals, NOT duplicated): MAPBUFFER (submaps), overmap_buffer
// (overmaps, hordes, despawned monsters, NPCs), calendar::turn,
// world_generator (active world, save paths), static/core data and mods,
// options, zone_manager (player zones), mission:: storage, Messages, sounds,
// uistate.
//
// Copied from the anchor when a zone is created (they then diverge; only the
// anchor's copy is written to master.gsav by game::save()): the weather seed
// and the faction_manager contents.
//
// The engine traps handled here (plan "Hechos verificados"):
// - TRAP 1: game::game() ends with `world_generator = make_unique<worldfactory>()`.
//   create() moves the global out before constructing the zone and moves it
//   back right after, discarding the empty worldfactory the constructor made.
// - TRAP 2: the id counters are per game and start at 1. create() gives every
//   zone its own disjoint range (PROVISIONAL, see zone_counters(); Task 3 of
//   the plan decides the final mechanism and tests it).

namespace server_zone
{

namespace
{

struct zone_entry {
    // The zone's game. Never null while the zone is registered.
    game *instance = nullptr;
    // Owns the game while it is NOT the one in `g`; null for the zone in `g`.
    std::unique_ptr<game> parked;
};

std::map<zone_id, zone_entry> zones;
// Zone whose game is currently held by `g` (-1 before init()).
zone_id active = -1;
// Ids are never reused inside a process (they also select the id ranges).
zone_id next_zone_id = 1;
// Live zone_scope objects that switched or pinned a zone.
int scope_depth = 0;
// Bumped by release_all(): scopes from an older registry do nothing.
std::uint64_t registry_generation = 1;

// PROVISIONAL id ranges (TRAP 2): zone k starts its npc/mission counters at
// k * 10,000,000 and its item uids at k << 40. The anchor keeps the engine's
// own counters (saved in master.gsav), far below the first range. Zone ids are
// never reused inside a process, but ranges ARE reused across restarts.
constexpr int id_range = 10000000;
constexpr zone_id max_zone_id = std::numeric_limits<int>::max() / id_range - 1;

// Moves the game of zone `id` into `g` and parks the current one. noexcept:
// only unique_ptr moves on registry entries that must exist.
void switch_to( zone_id id ) noexcept
{
    const auto from = zones.find( active );
    const auto to = zones.find( id );
    if( from == zones.end() || to == zones.end() || from == to ) {
        return;
    }
    // g <-> slot of the target zone, then the previous game goes to its own slot.
    std::swap( g, to->second.parked );
    from->second.parked = std::move( to->second.parked );
    active = id;
}

// Destroys a zone's game that is not in `g`. It is moved into `g` and released
// with g.reset(), so ~game() runs exactly as in server_headless::shutdown():
// with `g` null. The zone's map is the reality bubble of its own game, so its
// "main map cleanup" (which touches reality_bubble() and g->load_npcs()) is
// disabled first.
void free_game( std::unique_ptr<game> victim ) noexcept
{
    if( !victim ) {
        return;
    }
    std::unique_ptr<game> keep = std::move( g );
    g = std::move( victim );
    get_map().main_cleanup_override( false );
    g.reset();
    g = std::move( keep );
}

std::string zone_master_json( zone_id id, unsigned int seed, const std::string &factions )
{
    const long long base = static_cast<long long>( id ) * id_range;
    const long long item_base = static_cast<long long>( id ) << 40;
    return "{\"seed\":" + std::to_string( seed ) +
           ",\"next_npc_id\":" + std::to_string( base ) +
           ",\"next_mission_id\":" + std::to_string( base ) +
           ",\"next_item_uid\":" + std::to_string( item_base ) +
           ",\"factions\":" + factions + "}";
}

// Per-zone part of the new-world bootstrap (server_headless start_fresh_state()),
// run with `g` = the new zone. No static/core/mod data is loaded again (global,
// loaded once by boot()) and the shared calendar is not restarted.
bool setup_zone( zone_id id, const std::string &avatar_name, const tripoint_abs_ms &avatar_pos,
                 unsigned int seed, const std::string &factions, std::string &err )
{
    g->new_game = true;
    // Counters, seed and factions through the public master-data reader
    // (game.h must not change); only the keys present are read.
    g->unserialize_master( json_loader::from_string( zone_master_json( id, seed, factions ) ) );

    avatar &u = get_avatar();
    if( !u.create( character_type::NOW ) ) {
        err = "avatar::create( NOW ) falló";
        return false;
    }
    u.setID( g->assign_npc_id(), false );
    u.name = avatar_name;

    // As game::start_game(): the avatar's submap is the centre of the bubble.
    const tripoint_abs_sm centre = project_to<coords::sm>( avatar_pos );
    g->load_map( centre - point( HALF_MAPSIZE, HALF_MAPSIZE ) );

    map &here = get_map();
    const tripoint_bub_ms wanted = here.get_bub( avatar_pos );
    std::optional<tripoint_bub_ms> spot;
    for( const tripoint_bub_ms &p : closest_points_first( wanted, SEEX * 2 ) ) {
        if( p.z() == wanted.z() && server_headless::internal::good_start_tile( here, p ) ) {
            spot = p;
            break;
        }
    }
    u.setpos( here, spot ? *spot : server_headless::internal::pick_start_tile( here ) );
    if( !here.inbounds( u.pos_abs() ) ) {
        err = "el avatar quedó fuera del mapa de la zona";
        return false;
    }

    const int level = here.get_abs_sub().z();
    here.invalidate_map_cache( level );
    here.build_map_cache( level );
    g->load_npcs();
    // Static monsters plus the monsters stored in overmap_buffer for these
    // submaps (despawned by an earlier zone or by the anchor moving away).
    // Unlike game::start_game(), monsters near the avatar are NOT removed: in
    // a persistent shared world that would delete real creatures.
    here.spawn_monsters( true );
    get_weather().update_weather();
    return true;
}

} // namespace

bool init( std::string &err )
{
    if( !g ) {
        err = "no hay instancia de game (¿boot() no se llamó?)";
        return false;
    }
    if( !zones.empty() ) {
        if( zones.size() == 1 && active == 0 && zones.begin()->second.instance == g.get() ) {
            return true;
        }
        err = "server_zone ya está inicializado con " + std::to_string( zones.size() ) + " zonas";
        return false;
    }
    zones[0] = zone_entry{ g.get(), nullptr };
    active = 0;
    return true;
}

zone_id create( const std::string &avatar_name, const tripoint_abs_ms &avatar_pos,
                std::string &err )
{
    if( zones.empty() || !g ) {
        err = "server_zone::init() no se llamó";
        return -1;
    }
    if( active != 0 ) {
        err = "create() debe llamarse con g = zona 0 (fuera de un zone_scope de otra zona)";
        return -1;
    }
    if( next_zone_id > max_zone_id ) {
        err = "se agotaron los rangos de ids de zona";
        return -1;
    }
    const zone_id id = next_zone_id++;
    try {
        // Anchor state copied into the zone.
        const unsigned int seed = g->get_seed();
        std::ostringstream factions;
        {
            JsonOut jsout( factions );
            g->faction_manager_ptr->serialize( jsout );
        }

        // TRAP 1: keep the global world_generator (active world, save paths).
        std::unique_ptr<worldfactory> keep = std::move( world_generator );
        std::unique_ptr<game> zone;
        try {
            zone = std::make_unique<game>();
        } catch( ... ) {
            world_generator = std::move( keep );
            throw;
        }
        // Discards the empty worldfactory made by game::game().
        world_generator = std::move( keep );
        // avatar::create() and the save paths dereference
        // world_generator->active_world: without the restoration above the
        // process segfaults there (observed), so check it before going on.
        if( !world_generator || world_generator->active_world == nullptr ) {
            free_game( std::move( zone ) );
            err = "world_generator sin mundo activo tras construir la zona (TRAMPA 1)";
            return -1;
        }

        game *const instance = zone.get();
        zones[id] = zone_entry{ instance, std::move( zone ) };
        bool ok = false;
        try {
            zone_scope scope( id );
            ok = setup_zone( id, avatar_name, avatar_pos, seed, factions.str(), err );
        } catch( const std::exception &e ) {
            err = std::string( "excepción al preparar la zona: " ) + e.what();
        }
        if( !ok ) {
            const auto it = zones.find( id );
            std::unique_ptr<game> victim = std::move( it->second.parked );
            zones.erase( it );
            free_game( std::move( victim ) );
            return -1;
        }
    } catch( const std::exception &e ) {
        const auto it = zones.find( id );
        if( it != zones.end() ) {
            std::unique_ptr<game> victim = std::move( it->second.parked );
            zones.erase( it );
            free_game( std::move( victim ) );
        }
        err = std::string( "excepción al crear la zona: " ) + e.what();
        return -1;
    }
    return id;
}

bool destroy( zone_id id, std::string &err )
{
    if( id == 0 ) {
        err = "la zona 0 (ancla) no se puede destruir";
        return false;
    }
    const auto it = zones.find( id );
    if( it == zones.end() ) {
        err = "la zona " + std::to_string( id ) + " no existe";
        return false;
    }
    if( scope_depth > 0 ) {
        err = "no se puede destruir una zona dentro de un zone_scope";
        return false;
    }
    try {
        zone_scope scope( id );
        avatar &u = get_avatar();
        map &here = get_map();
        // Engine path for leaving a reality bubble: game::place_player_overmap()
        // (src/game.cpp) does unload_npcs(), despawn_monster() for every
        // monster and unboards the avatar; game::save_maps() then does
        // here.save(). game::unload_npcs() is private, so its body (on_unload()
        // for every active NPC, then clear_npcs()) is repeated here through the
        // public API. NPCs live on in overmap_buffer; despawned monsters are
        // stored in their overmap's hordes (overmapbuffer::despawn_monster) and
        // come back through map::spawn_monsters() when a bubble loads them.
        if( u.in_vehicle ) {
            here.unboard_vehicle( u.pos_bub() );
        }
        for( npc &guy : g->all_npcs() ) {
            guy.on_unload();
        }
        g->critter_tracker->clear_npcs();
        for( monster &critter : g->all_monsters() ) {
            g->despawn_monster( critter );
        }
        here.save();
    } catch( const std::exception &e ) {
        err = std::string( "excepción al descargar la zona: " ) + e.what();
        return false;
    }
    std::unique_ptr<game> victim = std::move( it->second.parked );
    zones.erase( it );
    free_game( std::move( victim ) );
    return true;
}

zone_scope::zone_scope( zone_id id )
{
    if( active < 0 || zones.find( id ) == zones.end() ) {
        return;
    }
    generation = registry_generation;
    previous = active;
    entered = id;
    ++scope_depth;
    switch_to( id );
}

zone_scope::~zone_scope()
{
    if( entered < 0 || generation != registry_generation ) {
        return;
    }
    --scope_depth;
    switch_to( previous );
}

bool step_all()
{
    if( zones.empty() ) {
        throw std::logic_error( "server_zone::step_all() sin server_zone::init()" );
    }
    // Snapshot of the ids: process_zone() never creates or destroys zones,
    // but the loop must not depend on that.
    std::vector<zone_id> ids;
    ids.reserve( zones.size() );
    for( const auto &entry : zones ) {
        ids.push_back( entry.first );
    }
    server_world::advance_world_clock();
    bool keep_running = true;
    for( const zone_id id : ids ) {
        if( zones.find( id ) == zones.end() ) {
            continue;
        }
        zone_scope scope( id );
        if( !server_world::process_zone() ) {
            keep_running = false;
        }
    }
    return keep_running;
}

int count()
{
    return static_cast<int>( zones.size() );
}

game *get( zone_id id )
{
    const auto it = zones.find( id );
    return it == zones.end() ? nullptr : it->second.instance;
}

void release_all()
{
    if( zones.empty() ) {
        return;
    }
    switch_to( 0 );
    for( auto &entry : zones ) {
        if( entry.first != 0 ) {
            free_game( std::move( entry.second.parked ) );
        }
    }
    zones.clear();
    active = -1;
    scope_depth = 0;
    ++registry_generation;
}

} // namespace server_zone
