#pragma once
#ifndef CATA_SRC_SERVER_ZONE_H
#define CATA_SRC_SERVER_ZONE_H

#include <cstdint>
#include <string>

#include "coords_fwd.h"

class game;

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
// Exceptions propagate (the caller catches, as with server_world::step()):
// `g` is restored by the zone_scope, the clock has already advanced and the
// zones after the failing one are not processed in that turn.
// Throws std::logic_error if init() was not called.
bool step_all();

// Number of registered zones (0 before init()).
int count();
// The game of zone `id`, or nullptr if there is no such zone.
game *get( zone_id id );

// Frees every zone other than 0 WITHOUT unloading or saving anything, puts the
// anchor back into `g` and empties the registry. For server_headless::shutdown(),
// before MAPBUFFER/overmap_buffer are cleared. Safe to call without init().
void release_all();

} // namespace server_zone

#endif // CATA_SRC_SERVER_ZONE_H
