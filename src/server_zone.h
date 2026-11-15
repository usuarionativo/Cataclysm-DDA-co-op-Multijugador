#pragma once
#ifndef CATA_SRC_SERVER_ZONE_H
#define CATA_SRC_SERVER_ZONE_H

#include <cstdint>
#include <string>
#include <vector>

#include "coords_fwd.h"

class game;

// ============================================================================
// PROTOTYPE: NOT production-ready, NOT reachable from the real server loop.
// src/server_main.cpp never calls server_zone::init(); the zones are exercised
// only by the autotests --zones-selftest and --zones-measure.
// Whoever wires this module into the real loop inherits the following with no
// warning at the API (details: docs/superpowers/specs/2026-11-14-zones-gate-findings.md):
//  - With two or more zones the global sounds:: buffers are emptied at every
//    zone boundary: most combat noise produced after process_sounds() is lost,
//    in zone 0 as well.
//  - save_all() is a blocking 4-8 s pause with 2-4 zones (measured, n=1). That
//    meets ENet's default 5 s peer timeout floor and Windows' ~5 s close
//    window; the real loop services the network on the same thread.
//  - step_all() returns false (and so would stop the server) if any zone's
//    avatar dies; zone avatars nobody controls are not healed and take the
//    engine's game-over path.
//  - destroy() is a weaker copy of park_bubble(): no pre-materialisation of
//    pending horde entities, no dismount, no vehicle-cache drop; an exception
//    half-way leaves the zone registered half-unloaded; only std::exception
//    is caught.
//  - zone_scope does nothing, silently, when the zone id is unknown or lost:
//    `{ zone_scope s( id ); ... }` would then run against zone 0.
//  - Zones must never overlap (an NPC in an overlap strip was simulated by two
//    zones at once in the measurements).
//  - Factions, EOC global variables, unique_npcs, timed events, stats, kills
//    and achievements are per `game` and only zone 0's copy is saved; Messages,
//    uistate, player zones, autopickup and safemode are process-shared and are
//    written once, from zone 0.
// ============================================================================

// Several simulated zones in one headless server process (delivery 1 of the
// shared-world design). Each zone is its own `game` instance (reality bubble
// map, avatar, creature tracker, scent, weather, timed events, factions, event
// bus, stats...). The world storage stays shared: MAPBUFFER, overmap_buffer,
// calendar::turn, world_generator and the loaded static data.
//
// The engine reaches everything through the global `g`, so a zone is processed
// by making `g` point to it for a while (zone_scope). Outside any zone_scope,
// `g` is the anchor zone (zone 0, the game booted by server_headless::boot).
namespace server_zone
{

using zone_id = int;

// Registers the current `g` (the anchor game) as zone 0. Idempotent only while
// zone 0 is the only zone; fails (false + err) if `g` is null or other zones exist.
bool init( std::string &err );

// Builds a new game instance as a new zone (keeping the global world_generator
// and its active world), with an avatar created like "play now"
// (character_type::NOW) named `avatar_name`, a unique character id, the reality
// bubble centred on `avatar_pos` (the avatar stands on that tile, or on the
// closest free passable one) and the bubble's creatures loaded/spawned.
// Returns the new zone id, or -1 and fills `err`. `g` is unchanged on return.
zone_id create( const std::string &avatar_name, const tripoint_abs_ms &avatar_pos,
                std::string &err );

// Unloads the zone's creatures the way the engine does when the avatar leaves a
// reality bubble (NPCs on_unload, monsters despawned into overmap_buffer),
// saves its bubble submaps into MAPBUFFER and frees its game. Zone 0, an
// unknown zone and a zone currently inside a zone_scope cannot be destroyed.
// The zone's avatar is not persisted (accounts come in delivery 2).
bool destroy( zone_id id, std::string &err );

// While alive, `g` is the game of zone `id`; the destructor restores the
// previous one, also when the scope is left by an exception. Scopes nest.
// An unknown id leaves `g` unchanged (and the destructor does nothing).
class zone_scope
{
    public:
        explicit zone_scope( zone_id id );
        ~zone_scope();
        zone_scope( const zone_scope & ) = delete;
        zone_scope &operator=( const zone_scope & ) = delete;
        zone_scope( zone_scope && ) = delete;
        zone_scope &operator=( zone_scope && ) = delete;
    private:
        zone_id previous = -1;
        zone_id entered = -1;
        std::uint64_t generation = 0;
};

// One world turn for every zone: server_world::advance_world_clock() ONCE,
// then, for each registered zone in id order (zone 0 first), a zone_scope on it
// and server_world::process_zone(). Every zone is processed even if an earlier
// one reports game over; returns false if any zone did (true otherwise).
// With several zones it also empties the global sounds:: buffers before each
// zone (boundary_stats) and applies the weather policy (weather_policy).
// Exceptions propagate (the caller catches, as with server_world::step()):
// `g` is restored by the zone_scope, the clock has already advanced and the
// zones after the failing one are not processed in that turn.
// Throws std::logic_error if init() was not called.
bool step_all();

// The id counters of the game currently in `g`: the next character id (avatars
// and NPCs), mission id and item uid it will hand out. For zone 0 outside any
// zone_scope these are the values game::serialize_master() writes to
// master.gsav.
struct id_counters {
    int next_npc_id = 0;
    int next_mission_id = 0;
    std::int64_t next_item_uid = 0;
};
// Reads the counters of `g` without consuming any id. Requires `g`.
id_counters peek_ids();
// Raises the counters of `g` field by field to at least `at_least` (never
// lowers them, consumes no id). Ruling 2: after a reload, call it with g =
// zone 0 and the maximum ids found in the saved files that the engine does not
// account for (zone avatar files) plus one, BEFORE creating any zone.
void raise_ids( const id_counters &at_least );

// Saves the shared world with every zone alive (Task 4). Must be called with
// g = zone 0 outside any zone_scope. With only zone 0 it is exactly
// game::save(). With several zones, each other zone first leaves its reality
// bubble the way game::place_player_overmap() does (pending horde entities of
// its submaps are materialised first, then NPCs unloaded, monsters despawned
// into the overmap hordes, vehicles dropped from its caches, submaps saved
// into MAPBUFFER); then zone 0 runs game::save() (its avatar file with zone
// 0's active monsters, master.gsav with the shared id counters, overmaps with
// the hordes, MAPBUFFER); then every other zone reloads its bubble from the
// storage just written, reloads its NPCs and takes its monsters back from the
// hordes of its submaps. Why the round trip: game::save() ends in
// MAPBUFFER.save(), which frees every submap outside get_map() (zone 0's
// bubble), i.e. the submaps the other zones' maps point to; and the engine
// keeps a bubble's active monsters only in the avatar file of the game being
// saved. Zone avatars are NOT saved here (accounts: delivery 2).
//
// The zones are reloaded whatever happened to the save. Each reload starts
// from a fresh map (all grid pointers null), so the engine never reads the
// freed submaps, and after game::load_map() every submap of the bubble must be
// in MAPBUFFER. A zone that fails that (or throws while reloading) is LOST: it
// is freed at once, without unloading or saving anything more, and its id is
// unregistered, so zone_scope, step_all(), save_all(), destroy() and get()
// treat it as an unknown zone. Not fatal: what the save wrote stays valid
// (its creatures are already in the hordes and its submaps on disk; only
// what it had taken back before failing is lost from memory) and the other
// zones are intact.
struct save_report {
    // game::save() wrote the world (map, overmaps, MAPBUFFER, master.gsav).
    bool disk_ok = false;
    // Zones lost while reloading after the save (now unregistered).
    std::vector<zone_id> lost_zones;
    // Empty when disk_ok and no zone was lost.
    std::string err;
    bool ok() const {
        return disk_ok && lost_zones.empty();
    }
};
save_report save_all();

// Test hooks (autotest only).
namespace testing
{
// The next save_all() fails to reload zone `id` at the very start of the
// reload, before its map is reset or loaded (a throw before anything is read),
// so the lost-zone path can be checked.
void fail_next_reload( zone_id id );
// In the next reload of zone `id`, the post-load check treats submap `sm` as
// missing from MAPBUFFER after game::load_map() (what map::loadn() leaves when
// it fails to generate a quad, which cannot be provoked from outside).
void fail_submap_check( zone_id id, const tripoint_abs_sm &sm );
} // namespace testing

// World weather across zones (game::weather is per instance and computed at
// the zone avatar's position, with its own random change times, so zones
// drift apart). copy_anchor (the default, design "una zona maestra lo calcula
// y las demás lo copian cada turno"): in step_all() every other zone gets zone
// 0's world-level weather (type, temperature, wind, lightning, precise point,
// overrides, next change time) before and after its turn. per_zone: each zone
// keeps the engine's own computation (used by the autotest to measure).
enum class weather_policy : int {
    per_zone,
    copy_anchor
};
void set_weather_policy( weather_policy policy );
weather_policy get_weather_policy();

// What step_all() found at zone boundaries in the process-global sounds::
// buffers (the monster-sound list, as sounds::get_monster_sounds() reports
// it) and dropped instead of letting the next zone consume it. Counted only
// when there are several zones. Process lifetime totals.
// Also counts the weather-change side effects step_all() replays in the zones
// that receive the anchor's weather under copy_anchor (cache invalidations
// when sight_penalty changes, EOC reactivations when the weather type changes).
struct boundary_stats {
    std::int64_t boundaries = 0;
    std::int64_t boundaries_with_sounds = 0;
    std::int64_t sound_events_dropped = 0;
    std::int64_t weather_sight_replays = 0;
    std::int64_t weather_eoc_reactivations = 0;
};
boundary_stats get_boundary_stats();

// Number of registered zones (0 before init()).
int count();
// The game of zone `id`, or nullptr if there is no such zone. A raw,
// non-owning pointer that is valid until the zone is destroyed (or
// release_all()); the game may be PARKED (not the one in `g`). Use it only to
// identify the zone (e.g. compare with g.get()). NEVER assign ids through it
// (assign_npc_id(), assign_mission_id(), assign_item_uid(), creating NPCs or
// items through it): a parked game holds a stale copy of the id counters
// (they travel with `g`) and would hand out ids that already exist. Ids are
// assigned only through `g`, i.e. inside a zone_scope on that zone. The same
// applies to anything else reached through the engine's `g`-based accessors.
game *get( zone_id id );

// Frees every zone other than 0 WITHOUT unloading or saving anything, puts the
// anchor back into `g` and empties the registry. For server_headless::shutdown(),
// before MAPBUFFER/overmap_buffer are cleared. Safe to call without init().
void release_all();

} // namespace server_zone

#endif // CATA_SRC_SERVER_ZONE_H
