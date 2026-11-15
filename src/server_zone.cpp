#include "server_zone.h"

#include <algorithm>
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
#include "calendar.h"
#include "coordinates.h"
#include "creature_tracker.h"
#include "effect_on_condition.h"
#include "faction.h"
#include "game.h"
#include "json.h"
#include "json_loader.h"
#include "line.h"
#include "map.h"
#include "map_scale_constants.h"
#include "mapbuffer.h"
#include "monster.h"
#include "npc.h"
#include "overmapbuffer.h"
#include "path_info.h"
#include "point.h"
#include "server_headless.h"
#include "server_world_step.h"
#include "sounds.h"
#include "type_id.h"
#include "units.h"
#include "vpart_position.h"
#include "weather.h"
#include "weather_gen.h"
#include "weather_type.h"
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
// Per-instance state that this module TREATS AS SHARED (Task 3):
// - id counters (next_npc_id, next_mission_id, next_item_uid): one process
//   sequence that travels with `g` (see switch_to()).
// - world weather: zone 0 computes it and step_all() copies it into the other
//   zones every turn (weather_policy::copy_anchor, the default).
// Process globals that leaked between zones and are now cut at zone
// boundaries in step_all(): the sounds:: buffers (see drop_boundary_sounds()).
// NOT shared, observed and reported only (gate findings): faction_manager,
// global_variables (EOC "global" variables), unique_npcs, timed events, the
// explosion_handler queue (process global, absolute positions: not cut).
//
// Saving with several zones (Task 4): save_all(). game::save() of zone 0
// alone would lose the other zones' active monsters (the engine writes a
// bubble's monsters only into the avatar file of the game being saved) and
// its MAPBUFFER.save() frees every submap outside zone 0's bubble, which the
// other zones' maps still point to. See park_bubble() / reload_bubble().
//
// The engine traps handled here (plan "Hechos verificados"):
// - TRAP 1: game::game() ends with `world_generator = make_unique<worldfactory>()`.
//   create() moves the global out before constructing the zone and moves it
//   back right after, discarding the empty worldfactory the constructor made.
// - TRAP 2: the id counters are per game and start at 1. They are handed from
//   game to game on every zone switch, so all the zones share one sequence.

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
// Zone ids are never reused inside a process.
zone_id next_zone_id = 1;
// Live zone_scope objects that switched or pinned a zone.
int scope_depth = 0;
// Bumped by release_all(): scopes from an older registry do nothing.
std::uint64_t registry_generation = 1;

weather_policy current_weather_policy = weather_policy::copy_anchor;
boundary_stats stats;

// Reads the id counters of the game in `g` through the public assign_*()
// calls. The values returned have NOT been given to anybody: they are the next
// ids of the sequence, and the caller hands them on (give_ids()) as the next
// ids of the entering game (or back to the same game in peek_ids()). Only the
// stale copy left in the leaving game is incremented; the sequence itself has
// no gap.
id_counters take_ids()
{
    id_counters c;
    c.next_npc_id = g->assign_npc_id().get_value();
    c.next_mission_id = g->assign_mission_id();
    c.next_item_uid = g->assign_item_uid();
    return c;
}

// Sets the id counters of the game in `g` (game.h must not change: the public
// master-data reader is the only setter; it reads only the keys present).
void give_ids( const id_counters &c )
{
    g->unserialize_master( json_loader::from_string(
                               "{\"next_npc_id\":" + std::to_string( c.next_npc_id ) +
                               ",\"next_mission_id\":" + std::to_string( c.next_mission_id ) +
                               ",\"next_item_uid\":" + std::to_string( c.next_item_uid ) + "}" ) );
}

// Moves the game of zone `id` into `g` and parks the current one.
//
// ONE ID SEQUENCE FOR THE WHOLE PROCESS (TRAP 2, Review Focus 3): the
// next_npc_id / next_mission_id / next_item_uid counters travel with `g`.
// Every id in the engine is handed out through `g` (g->assign_npc_id(),
// g->assign_mission_id(), generate_next_item_uid() -> g->assign_item_uid()),
// and only one game is in `g` at a time (single thread), so the counters of
// the game in `g` are the authoritative ones and the counters of parked games
// are stale and never read. On every switch the leaving game's counters are
// read (take_ids()) and given unchanged to the entering game, so the entering
// game's next ids are exactly the ones the leaving game would have handed out
// next: the sequence has NO gaps (take_ids() only advances the leaving game's
// copy, which is stale from then on and overwritten when that game is entered
// again). Ids are then unique across all the zones alive in the
// process, with no ranges and no limit on the number of zones.
// Restart (Ruling 2): outside any zone_scope `g` is zone 0, so the counters
// that game::serialize_master() writes to master.gsav are the shared ones,
// above every id any zone has handed out so far; after a reload zone 0 reads
// them back and every zone created later receives them on its first switch.
// What is NOT covered here (Task 4): an avatar file saved AFTER master.gsav
// (or not saved by the same save_all()) could carry an id >= the saved
// counter; the reload must raise the counters above the ids of the avatars
// it reads (give_ids() with the max + 1) before creating zones.
//
// noexcept: unique_ptr moves on registry entries that must exist, plus the
// counter hand-off; give_ids() can only throw on allocation failure (a fixed
// small JSON document), which terminates the process like any other
// out-of-memory condition inside a noexcept destructor path.
void switch_to( zone_id id ) noexcept
{
    const auto from = zones.find( active );
    const auto to = zones.find( id );
    if( from == zones.end() || to == zones.end() || from == to ) {
        return;
    }
    const id_counters ids = take_ids();
    // g <-> slot of the target zone, then the previous game goes to its own slot.
    std::swap( g, to->second.parked );
    from->second.parked = std::move( to->second.parked );
    active = id;
    give_ids( ids );
}

// World weather as computed by the anchor zone (weather_policy::copy_anchor).
// Only the world-level fields: NOT temperature_cache (keyed by bubble
// coordinates, cleared every turn by each zone) and NOT snow_depth_map (per
// overmap tile, updated by each zone around its own avatar).
struct weather_snapshot {
    units::temperature temperature = 0_K;
    bool lightning_active = false;
    weather_type_id weather_id = WEATHER_NULL;
    int winddirection = 0;
    int windspeed = 0;
    bool weather_changed = false;
    std::optional<units::temperature> forced_temperature;
    w_point precise;
    std::optional<int> wind_direction_override;
    std::optional<int> windspeed_override;
    weather_type_id weather_override = WEATHER_NULL;
    time_point nextweather;
};

weather_snapshot take_weather()
{
    const weather_manager &w = get_weather();
    weather_snapshot s;
    s.temperature = w.temperature;
    s.lightning_active = w.lightning_active;
    s.weather_id = w.weather_id;
    s.winddirection = w.winddirection;
    s.windspeed = w.windspeed;
    s.weather_changed = w.weather_changed;
    s.forced_temperature = w.forced_temperature;
    s.precise = *w.weather_precise;
    s.wind_direction_override = w.wind_direction_override;
    s.windspeed_override = w.windspeed_override;
    s.weather_override = w.weather_override;
    s.nextweather = w.nextweather;
    return s;
}

// Copies the snapshot into the weather of the zone in `g`. With
// `replay_change_effects`, if this changes the zone's weather type it also
// runs, in this zone, the side effects that weather_manager::update_weather()
// (weather.cpp:1058-1066) runs when the type changes, which the zone never
// runs itself under copy_anchor (it always receives the anchor's future
// nextweather, so its update_weather() never takes the recompute branch):
//  - sight_penalty changed: transparency caches dirty on every z level and
//    seen cache dirty (same calls, same arguments as the engine);
//  - weather type changed (weather_changed): effect_on_conditions::
//    process_reactivate(), the no-argument version, which uses this zone's
//    get_avatar() and g->inactive/queued global EOCs, as in the engine.
// sfx::do_ambient() and the distraction query are UI only and not replayed.
void apply_weather( const weather_snapshot &s, bool replay_change_effects )
{
    weather_manager &w = get_weather();
    const weather_type_id previous = w.weather_id;
    w.temperature = s.temperature;
    w.lightning_active = s.lightning_active;
    w.weather_id = s.weather_id;
    w.winddirection = s.winddirection;
    w.windspeed = s.windspeed;
    w.weather_changed = s.weather_changed;
    w.forced_temperature = s.forced_temperature;
    *w.weather_precise = s.precise;
    w.wind_direction_override = s.wind_direction_override;
    w.windspeed_override = s.windspeed_override;
    w.weather_override = s.weather_override;
    w.nextweather = s.nextweather;
    if( !replay_change_effects || previous == s.weather_id ) {
        return;
    }
    if( previous.is_valid() && s.weather_id.is_valid() &&
        previous->sight_penalty != s.weather_id->sight_penalty ) {
        map &here = get_map();
        for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; z++ ) {
            here.set_transparency_cache_dirty( z );
        }
        here.set_seen_cache_dirty( tripoint_bub_ms::zero );
        ++stats.weather_sight_replays;
    }
    effect_on_conditions::process_reactivate();
    ++stats.weather_eoc_reactivations;
}

// sounds:: keeps its buffers in file-static globals keyed by bubble
// coordinates (sounds.cpp: recent_sounds, sounds_since_last_turn,
// sound_markers), shared by every game in the process. Whatever a zone leaves
// there after its own sounds::process_sounds() (monmove(), u.process_turn()...)
// or whatever is emitted between step_all() calls would be consumed by the
// NEXT zone processed, at the same bubble coordinates in another part of the
// world (phantom sounds; it also signals hordes at the wrong place). The
// buffers cannot be saved and restored per zone without changing sounds.cpp,
// so with several zones they are emptied at every zone boundary: each zone
// hears only the sounds made during its own processing up to its
// process_sounds(). Cost (documented for the gate): late-turn sounds are lost
// instead of being heard on the next turn. With one zone nothing changes.
void drop_boundary_sounds()
{
    const std::size_t left = sounds::get_monster_sounds().first.size();
    ++stats.boundaries;
    stats.sound_events_dropped += static_cast<std::int64_t>( left );
    if( left > 0 ) {
        ++stats.boundaries_with_sounds;
    }
    sounds::reset_sounds();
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

// Per-zone part of the new-world bootstrap (server_headless start_fresh_state()),
// run with `g` = the new zone. No static/core/mod data is loaded again (global,
// loaded once by boot()) and the shared calendar is not restarted. The id
// counters are NOT set here: the zone_scope that runs this already handed the
// process-wide counters to the new zone (switch_to()).
bool setup_zone( const std::string &avatar_name, const tripoint_abs_ms &avatar_pos,
                 unsigned int seed, const std::string &factions, std::string &err )
{
    g->new_game = true;
    // Seed and factions through the public master-data reader (game.h must
    // not change); only the keys present are read.
    g->unserialize_master( json_loader::from_string( "{\"seed\":" + std::to_string( seed ) +
                           ",\"factions\":" + factions + "}" ) );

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

// Pulls into the zone in `g` every horde entity stored in the overmaps for
// the submaps of its bubble (all z levels): the first line of
// map::spawn_monsters_submap(), overmap_buffer.spawn_monster(), and nothing
// else (no mongroup and no submap spawn point is spawned here, so saving does
// not add creatures). Entities that cannot be placed stay in the hordes.
void restore_bubble_monsters()
{
    map &here = get_map();
    const tripoint_abs_sm origin = here.get_abs_sub();
    const int size = here.getmapsize();
    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; ++z ) {
        for( int x = 0; x < size; ++x ) {
            for( int y = 0; y < size; ++y ) {
                overmap_buffer.spawn_monster( tripoint_abs_sm( origin.x() + x, origin.y() + y, z ), false );
            }
        }
    }
}

// save_all(), before the shared save: the zone in `g` leaves its reality
// bubble as in game::place_player_overmap() (src/game.cpp), without moving.
//  - Pending horde entities of its submaps are materialised first: the hordes
//    hold one entity per tile (horde_map::spawn_entity() refuses, and drops,
//    a monster whose tile is already taken), and in a zone other than 0 they
//    are never materialised by the engine (Task 2 finding), so a live monster
//    could stand on the tile of a pending entity.
//  - The avatar dismounts (as the engine does) and leaves its vehicle:
//    the mount is despawned like any monster and the vehicle object is about
//    to be freed.
//  - NPCs: on_unload() + clear_npcs() (game::unload_npcs() is private); they
//    live on in overmap_buffer, which game::save() writes.
//  - Monsters: game::despawn_monster() stores each one with its full data in
//    its overmap's hordes, which game::save() writes.
//  - Vehicles: dropped from the map caches (vehicle lists, dirty list), since
//    MAPBUFFER.save() is about to free the submaps that own them.
//  - map::save(): the bubble submaps go into MAPBUFFER (on_unload, last_touched).
// Returns whether the avatar was in a vehicle.
bool park_bubble()
{
    static const efftype_id effect_riding( "riding" );
    static const efftype_id effect_ridden( "ridden" );
    avatar &u = get_avatar();
    map &here = get_map();
    restore_bubble_monsters();
    if( u.is_mounted() ) {
        u.remove_effect( effect_riding );
        u.mounted_creature->remove_effect( effect_ridden );
        u.mounted_creature = nullptr;
    }
    for( npc &guy : g->all_npcs() ) {
        guy.on_unload();
    }
    g->critter_tracker->clear_npcs();
    for( monster &critter : g->all_monsters() ) {
        g->despawn_monster( critter );
    }
    const bool was_in_vehicle = u.in_vehicle;
    if( u.in_vehicle ) {
        here.unboard_vehicle( u.pos_bub() );
    }
    for( const wrapped_vehicle &v : here.get_vehicles() ) {
        here.remove_vehicle_from_cache( v.v );
    }
    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; ++z ) {
        here.clear_vehicle_list( z );
    }
    here.dirty_vehicle_list.clear();
    here.rebuild_vehicle_level_caches();
    here.save();
    return was_in_vehicle;
}

// save_all(), after the shared save: the zone in `g` loads its bubble again
// at the same place from the storage just written (game::load_map(), the
// second half of game::place_player_overmap()), rebuilds its map cache,
// reloads its NPCs and takes its monsters back from the hordes.
//
// Its map still points to submaps (and their vehicles) freed by
// MAPBUFFER.save(). map::load() overwrites a grid pointer only in loadn()
// (setsubmap), and loadn() returns BEFORE that when it fails to generate a
// missing quad (map.cpp "failed to generate a submap"); map::load() then runs
// actualize() on every grid cell, which reads the grid pointer and walks its
// vehicles (map.cpp map::load / map::actualize). So the zone first gets a
// FRESH map (every grid pointer null, map::map()), as server_headless's
// start_fresh_state() does: after any early return the cell is null, and
// actualize() checks null before using it, so nothing freed can be read.
// A pre-check with MAPBUFFER.submap_exists() before load_map() is NOT used:
// MAPBUFFER.save() frees all-uniform quads without writing them (mapbuffer.cpp
// save_quad "Nothing to save"), so they are legitimately missing on disk until
// loadn() regenerates them, and such a check would lose every zone.
//
// testing hooks: zone whose next reload fails before loading (-1 = none), and
// a (zone, submap) that the post-load check treats as missing.
zone_id fail_reload_of = -1;
zone_id fail_submap_zone = -1;
tripoint_abs_sm fail_submap_at;

// Throws (the zone is then lost, see save_all()) if the bubble could not be
// reloaded: the first hook, or, after game::load_map(), a submap of the bubble
// missing from MAPBUFFER (what loadn()'s early return leaves; with the fresh
// map the cell is null, not freed memory) or the second hook.
void reload_bubble( zone_id id, bool was_in_vehicle )
{
    if( fail_reload_of == id ) {
        fail_reload_of = -1;
        throw std::runtime_error( "fallo de recarga forzado por testing::fail_next_reload()" );
    }
    map &here = get_map();
    const tripoint_abs_sm origin = here.get_abs_sub();
    here = map();
    g->load_map( origin );
    const int size = here.getmapsize();
    const bool hooked = fail_submap_zone == id;
    fail_submap_zone = hooked ? -1 : fail_submap_zone;
    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; ++z ) {
        for( int x = 0; x < size; ++x ) {
            for( int y = 0; y < size; ++y ) {
                const tripoint_abs_sm sm( origin.x() + x, origin.y() + y, z );
                if( ( hooked && sm == fail_submap_at ) || !MAPBUFFER.submap_exists( sm ) ) {
                    throw std::runtime_error( "el submapa " + sm.to_string() +
                                              " de la burbuja no está en MAPBUFFER tras recargar" );
                }
            }
        }
    }
    here.invalidate_map_cache( origin.z() );
    here.build_map_cache( origin.z() );
    g->load_npcs();
    restore_bubble_monsters();
    avatar &u = get_avatar();
    if( was_in_vehicle && here.veh_at( u.pos_bub() ).part_with_feature( "BOARDABLE", true ) ) {
        here.board_vehicle( u.pos_bub(), &u );
    }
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
    if( next_zone_id == std::numeric_limits<zone_id>::max() ) {
        err = "se agotaron los ids de zona";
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
            ok = setup_zone( avatar_name, avatar_pos, seed, factions.str(), err );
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
    const bool several = ids.size() > 1;
    // Zone 0 is always first (std::map order): its weather after its turn is
    // the world weather for the other zones in this turn.
    std::optional<weather_snapshot> anchor_weather;
    bool keep_running = true;
    for( const zone_id id : ids ) {
        if( zones.find( id ) == zones.end() ) {
            continue;
        }
        zone_scope scope( id );
        const bool copy_weather = id != 0 && anchor_weather &&
                                  current_weather_policy == weather_policy::copy_anchor;
        if( several ) {
            drop_boundary_sounds();
        }
        // Before: the zone simulates this turn with the world weather (its own
        // update_weather() does not fire, nextweather is the anchor's, which
        // is already in the future). After: undoes the recomputation the
        // engine does on a zone's first turn (g->new_game -> set_nextweather()
        // at this zone's avatar position).
        if( copy_weather ) {
            apply_weather( *anchor_weather, true );
        }
        if( !server_world::process_zone() ) {
            keep_running = false;
        }
        if( copy_weather ) {
            apply_weather( *anchor_weather, false );
        }
        if( id == 0 ) {
            anchor_weather = take_weather();
        }
    }
    return keep_running;
}

void set_weather_policy( weather_policy policy )
{
    current_weather_policy = policy;
}

weather_policy get_weather_policy()
{
    return current_weather_policy;
}

boundary_stats get_boundary_stats()
{
    return stats;
}

id_counters peek_ids()
{
    const id_counters c = take_ids();
    give_ids( c );
    return c;
}

void raise_ids( const id_counters &at_least )
{
    id_counters c = take_ids();
    c.next_npc_id = std::max( c.next_npc_id, at_least.next_npc_id );
    c.next_mission_id = std::max( c.next_mission_id, at_least.next_mission_id );
    c.next_item_uid = std::max( c.next_item_uid, at_least.next_item_uid );
    give_ids( c );
}

save_report save_all()
{
    save_report report;
    if( zones.empty() || !g ) {
        report.err = "server_zone::init() no se llamó";
        return report;
    }
    if( active != 0 || scope_depth > 0 ) {
        report.err = "save_all() debe llamarse con g = zona 0, fuera de cualquier zone_scope";
        return report;
    }
    // Zones that left their bubble (also partially): all of them are
    // reloaded below, whatever happens in between.
    std::vector<std::pair<zone_id, bool>> parked;
    bool parked_all = true;
    std::string save_err;
    for( const auto &entry : zones ) {
        if( entry.first == 0 ) {
            continue;
        }
        try {
            zone_scope scope( entry.first );
            parked.emplace_back( entry.first, false );
            parked.back().second = park_bubble();
        } catch( const std::exception &e ) {
            save_err = "excepción al descargar la zona " + std::to_string( entry.first ) + ": " +
                       e.what() + "; no se guardó nada";
            parked_all = false;
            break;
        }
    }
    if( parked_all ) {
        try {
            // Zone 0 (outside any zone_scope): its avatar file with its active
            // monsters, master.gsav with the shared id counters (they travel
            // with `g`), overmaps with the hordes, MAPBUFFER (which frees every
            // submap outside zone 0's bubble).
            if( g->save() ) {
                report.disk_ok = true;
            } else {
                save_err = "game::save() falló (ver " + PATH_INFO::debug().generic_u8string() + ")";
            }
        } catch( const std::exception &e ) {
            save_err = std::string( "excepción al guardar: " ) + e.what();
        }
    }
    std::string lost_err;
    for( const std::pair<zone_id, bool> &p : parked ) {
        std::string why;
        try {
            zone_scope scope( p.first );
            reload_bubble( p.first, p.second );
            continue;
        } catch( const std::exception &e ) {
            why = e.what();
        }
        // Lost zone: `g` is zone 0 again (the scope restored it). Its map may
        // point at freed submaps, so it is freed now without unloading or
        // saving anything (map cleanup disabled in free_game()).
        const auto it = zones.find( p.first );
        if( it != zones.end() ) {
            std::unique_ptr<game> victim = std::move( it->second.parked );
            zones.erase( it );
            free_game( std::move( victim ) );
        }
        report.lost_zones.push_back( p.first );
        lost_err += ( lost_err.empty() ? "" : "; " ) + std::string( "la zona " ) + std::to_string(
                        p.first ) + " no pudo recargar su burbuja y se liberó (inutilizable): " + why;
    }
    report.err = save_err;
    if( !lost_err.empty() ) {
        report.err += ( report.err.empty() ? std::string( report.disk_ok ? "disco OK; " : "" ) :
                        std::string( "; " ) ) + lost_err;
    }
    return report;
}

namespace testing
{
void fail_next_reload( zone_id id )
{
    fail_reload_of = id;
}

void fail_submap_check( zone_id id, const tripoint_abs_sm &sm )
{
    fail_submap_zone = id;
    fail_submap_at = sm;
}
} // namespace testing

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
