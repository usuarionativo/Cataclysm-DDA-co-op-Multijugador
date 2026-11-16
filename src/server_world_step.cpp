#include "server_world_step.h"

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "activity_type.h"
#include "avatar.h"
#include "bionics.h"
#include "bodypart.h"
#include "calendar.h"
#include "coordinates.h"
#include "creature.h"
#include "current_avatar.h"
#include "debug.h"
#include "enums.h"
#include "explosion.h"
#include "field.h"
#include "game.h"
#include "game_constants.h"
#include "gamemode.h"
#include "magic_enchantment.h"
#include "map.h"
#include "map_iterator.h"
#include "map_scale_constants.h"
#include "mapdata.h"
#include "messages.h"
#include "mission.h"
#include "monster.h"
#include "mtype.h"
#include "npc.h"
#include "options.h"
#include "overmapbuffer.h"
#include "player_activity.h"
#include "point.h"
#include "rng.h"
#include "scent_map.h"
#include "server_headless.h"
#include "simple_pathfinding.h"
#include "sounds.h"
#include "timed_event.h"
#include "translations.h"
#include "type_id.h"
#include "units.h"
#include "weather.h"
#include "weather_type.h"

static const activity_id ACT_MIGRATION_CANCEL( "ACT_MIGRATION_CANCEL" );
static const activity_id ACT_OPERATION( "ACT_OPERATION" );

static const bionic_id bio_alarm( "bio_alarm" );

static const efftype_id effect_controlled( "controlled" );
static const efftype_id effect_npc_suspend( "npc_suspend" );
static const efftype_id effect_ridden( "ridden" );
static const efftype_id effect_sleep( "sleep" );

static const json_character_flag json_flag_NO_SCENT( "NO_SCENT" );

static const trait_id trait_HAS_NEMESIS( "HAS_NEMESIS" );

#define dbg(x) DebugLog((x),D_GAME) << __FILE__ << ":" << __LINE__ << ": "

namespace server_world
{

namespace
{

// SYNC: verbatim copy of monmove() from src/do_turn.cpp:279-415 @ commit 81309a5
// (anonymous namespace there, so it cannot be called from here, and
// do_turn.cpp must stay untouched).
// MANTENER EN SINCRONÍA con do_turn.cpp: si esa función cambia, actualizar esta copia.
// TODO: merge both into one shared function once do_turn.cpp may be modified
// (Step 2 of the co-op project or later).
void monmove()
{
    g->cleanup_dead();
    map &m = get_map();
    avatar &u = get_avatar();

    for( monster &critter : g->all_monsters() ) {
        if( !m.inbounds( critter.pos_abs() ) ) {
            continue;
        }
        const tripoint_bub_ms critter_pos = critter.pos_bub( m );

        // Critters in impassable tiles get pushed away, unless it's not impassable for them
        if( !critter.is_dead() && ( m.impassable( critter_pos ) &&
                                    !m.get_impassable_field_at( critter_pos ).has_value() ) &&
            !critter.can_move_to( critter_pos ) ) {
            dbg( D_ERROR ) << "server_world:monmove: " << critter.name()
                           << " can't move to its location!  (" << critter_pos.x()
                           << ":" << critter_pos.y() << ":" << critter_pos.z() << "), "
                           << m.tername( critter_pos );
            add_msg_debug( debugmode::DF_MONSTER, "%s can't move to its location!  (%d,%d,%d), %s",
                           critter.name(),
                           critter_pos.x(), critter_pos.y(), critter_pos.z(), m.tername( critter_pos ) );
            bool okay = false;
            for( const tripoint_bub_ms &dest : m.points_in_radius( critter_pos, 3 ) ) {
                if( critter.can_move_to( dest ) && g->is_empty( dest ) ) {
                    critter.setpos( m, dest );
                    okay = true;
                    break;
                }
            }
            if( !okay ) {
                // die of "natural" cause (overpopulation is natural)
                critter.die( &m, nullptr );
            }
        }

        if( !critter.is_dead() ) {
            critter.process_turn();
        }

        m.creature_in_field( critter );
        if( calendar::once_every( 1_days ) ) {
            if( critter.has_flag( mon_flag_MILKABLE ) ) {
                critter.refill_udders();
            }
            critter.try_biosignature();
            critter.try_reproduce();
        }
        while( critter.get_moves() > 0 && !critter.is_dead() && !critter.has_effect( effect_ridden ) ) {
            critter.made_footstep = false;
            // Controlled critters don't make their own plans
            if( !critter.has_effect( effect_controlled ) ) {
                // Formulate a path to follow
                critter.plan();
            } else {
                critter.set_moves( 0 );
                break;
            }
            critter.move(); // Move one square, possibly hit u
            critter.process_triggers();
            m.creature_in_field( critter );
        }

        if( !critter.is_dead() && !critter.is_hallucination() &&
            rl_dist( u.pos_abs(), critter.pos_abs() ) < u.enchantment_cache->modify_value(
                enchant_vals::mod::MOTION_ALARM, 0 ) ) {
            if( u.has_active_bionic( bio_alarm ) ) {
                u.mod_power_level( -bio_alarm->power_trigger );
                add_msg( m_warning, _( "Your motion alarm goes off!" ) );
                g->cancel_activity_or_ignore_query( distraction_type::motion_alarm,
                                                    _( "Your motion alarm goes off!" ) );
            } else {
                add_msg( m_warning, _( "You suddenly feel alerted!" ) );
                g->cancel_activity_or_ignore_query( distraction_type::motion_alarm,
                                                    _( "Your instincts warn you for danger!" ) );
            }
            if( u.has_effect( effect_sleep ) ) {
                u.wake_up();
            }
        }
    }

    g->cleanup_dead();

    // The remaining monsters are all alive, but may be outside of the reality bubble.
    // If so, despawn them. This is not the same as dying, they will be stored for later and the
    // monster::die function is not called.
    g->despawn_nonlocal_monsters();

    // Now, do active NPCs.
    for( npc &guy : g->all_npcs() ) {
        int turns = 0;
        int real_count = 0;
        const int count_limit = std::max( 10, guy.get_moves() / 64 );
        if( guy.is_mounted() ) {
            guy.check_mount_is_spooked();
        }
        m.creature_in_field( guy );
        if( !guy.has_effect( effect_npc_suspend ) ) {
            guy.process_turn();
        }
        while( !guy.is_dead() && ( !guy.in_sleep_state() ||
                                   guy.activity.id() == ACT_OPERATION || guy.activity.id() == ACT_MIGRATION_CANCEL ) &&
               guy.get_moves() > 0 && turns < 10 ) {
            const int moves = guy.get_moves();
            const bool has_destination = guy.has_destination_activity();
            guy.move();
            if( moves == guy.get_moves() ) {
                // Count every time we exit npc::move() without spending any moves.
                real_count++;
                if( has_destination == guy.has_destination_activity() || real_count > count_limit ) {
                    turns++;
                }
            }
            // Turn on debug mode when in infinite loop
            // It has to be done before the last turn, otherwise
            // there will be no meaningful debug output.
            if( turns == 9 ) {
                debugmsg( "NPC '%s' entered infinite loop, npc activity id: '%s'",
                          guy.get_name(), guy.activity.id().str() );
            }
        }

        // If we spun too long trying to decide what to do (without spending moves),
        // Invoke cognitive suspension to prevent an infinite loop.
        if( turns == 10 ) {
            add_msg( _( "%s faints!" ), guy.get_name() );
            guy.reboot();
        }

        if( !guy.is_dead() ) {
            guy.npc_update_body();
        }
    }
    g->cleanup_dead();
}

// SYNC: verbatim copy of overmap_npc_move() from src/do_turn.cpp:417-462 @ commit
// 81309a5 (same reason as monmove()).
// MANTENER EN SINCRONÍA con do_turn.cpp: si esa función cambia, actualizar esta copia.
// TODO: merge both into one shared function once do_turn.cpp may be modified
// (Step 2 of the co-op project or later).
void overmap_npc_move()
{
    avatar &u = get_avatar();
    std::vector<npc *> travelling_npcs;
    static constexpr int move_search_radius = 600;
    for( auto &elem : overmap_buffer.get_npcs_near_player( move_search_radius ) ) {
        if( !elem ) {
            continue;
        }
        npc *npc_to_add = elem.get();
        if( ( !npc_to_add->is_active() || rl_dist( u.pos_bub(), npc_to_add->pos_bub() ) > SEEX * 2 ) &&
            npc_to_add->mission == NPC_MISSION_TRAVELLING ) {
            travelling_npcs.push_back( npc_to_add );
        }
    }
    bool npcs_need_reload = false;
    for( npc *&elem : travelling_npcs ) {
        if( elem->has_omt_destination() ) {
            if( !elem->omt_path.empty() ) {
                if( rl_dist( elem->omt_path.back(), elem->pos_abs_omt() ) > 2 ) {
                    // recalculate path, we got distracted doing something else probably
                    elem->omt_path.clear();
                } else if( elem->omt_path.back() == elem->pos_abs_omt() ) {
                    elem->omt_path.pop_back();
                }
            }
            if( elem->omt_path.empty() ) {
                elem->omt_path = overmap_buffer.get_travel_path( elem->pos_abs_omt(), elem->goal,
                                 overmap_path_params::for_npc() ).points;
                if( elem->omt_path.empty() ) { // goal is unreachable, or already reached goal, reset it
                    elem->goal = npc::no_goal_point;
                }
            } else {
                elem->travel_overmap( elem->omt_path.back() );
                npcs_need_reload = true;
            }
        }
        if( !elem->has_omt_destination() && calendar::once_every( 1_hours ) && one_in( 3 ) ) {
            // travelling destination is reached/not set, try different one
            elem->set_omt_destination();
        }
    }
    if( npcs_need_reload ) {
        g->reload_npcs();
    }
}

} // namespace

// SYNC: step() below is the mirror of do_turn() from src/do_turn.cpp:468-797 @
// commit 81309a5, same order, with the input/UI/sound/autosave/screenshot parts
// left out (the only later do_turn.cpp commit, 0c535f2, swapped test_mode for
// ui_disabled() at presentation sites, none of them mirrored here). Since
// stage-1 Task 4 the blocks of the single avatar run per avatar
// (process_avatar(), table below). Since delivery 1 (multi-zone gate, Task 2) the world turn is split
// in two:
//   - advance_world_clock(): do_turn.cpp:488 (calendar::turn += 1_turns), the
//     only once-per-world-turn part (classification below);
//   - process_zone(): everything else of the mirror (do_turn.cpp:470-487 and
//     490-788) on the zone in `g`, without the clock.
// Both still run from the single body of step(), which keeps the do_turn()
// order: step() calls advance_world_clock() at the do_turn.cpp:488 position
// unless process_zone() asked it to skip the clock (step_skips_clock). The
// body cannot move to another function: src/game.h only befriends
// server_world::step() (game::is_game_over(), gamemode and npcs_dirty are
// private) and editing game.h would rebuild ~500 objects.
// server_zone::step_all() = advance_world_clock() once + process_zone() for
// every zone.
// MANTENER EN SINCRONÍA con do_turn.cpp: si esa función cambia, actualizar esta copia.
// TODO: merge both into one shared function once do_turn.cpp may be modified
// (Step 2 of the co-op project or later).
//
// WHAT IS ONCE PER WORLD TURN AND WHAT IS PER ZONE (delivery-1 gate, Task 2).
// Criterion: what each callee actually reads and mutates. A call goes to
// advance_world_clock() only if it touches process-wide state alone; if it
// reads or writes anything reached through `g` (map, avatar, creature
// tracker, weather, scent, timed events...) it stays per zone, even when it
// also writes shared storage.
//
//   ONCE PER WORLD TURN (advance_world_clock):
//     calendar::turn += 1_turns           process global; nothing else.
//
//   PER ZONE, but writes SHARED storage (overmap_buffer / mission storage):
//     overmap_buffer.process_mongroups()  overmapbuffer.cpp:714: only the
//         overmaps within MAPSIZE*2 submaps of get_player_character() = g->u.
//         Run once with the anchor avatar, the overmaps around the other
//         zones would never be processed. Cost: an overmap near two zones
//         gets its dying groups decayed twice on that day (not guarded).
//     overmap_buffer.move_hordes()        overmapbuffer.cpp:724 /
//         overmap.cpp:1566: same avatar-centred overmap selection, and a
//         horde entity stepping into the bubble is placed with
//         g->place_critter_around() on get_map(), i.e. into THIS zone.
//         Double movement is guarded per entity (overmap.cpp:1577,
//         last_processed == calendar::turn), so no entity moves twice. But
//         the order is fixed (step_all(): zone 0 first) and nearby zones pick
//         the same overmaps (40 submaps apart, as in the autotest, is well
//         inside one overmap's reach): the FIRST zone processes every horde
//         entity of those overmaps every turn, and its get_map().inbounds()
//         (overmap.cpp:1612) is false for the other zone's bubble, so horde
//         entities walking into zone B's bubble are NEVER placed into B (B's
//         call always finds them already processed). PERSISTENT effect, not
//         a one-turn delay: hordes only materialise in the first zone.
//         PENDING POLICY.
//     overmap_buffer.move_nemesis()       gated by the zone avatar's
//         HAS_NEMESIS trait; walks every overmap (overmapbuffer.cpp:736), so
//         it runs once per zone whose avatar has the trait.
//     overmap_npc_move()                  NPCs travelling within 600 submaps
//         of THIS zone's avatar (get_npcs_near_player, overmapbuffer.cpp:1599)
//         that are inactive or farther than SEEX*2 from it. npc::is_active()
//         (npc.cpp:2909-2911) looks the NPC up in the creature tracker of the
//         CURRENT `g`, so zone A treats a travelling NPC that is alive in zone
//         B's bubble as inactive and may call npc::travel_overmap() on it
//         (spawn_at_omt + overmap move) while B simulates it, putting B's
//         tracker out of sync; only the zone that moved it calls
//         g->reload_npcs() on its own `g`, not B. (The distance test itself
//         is consistent: both pos_bub() go through the same current map,
//         creature.cpp:205-207.) Both zones also pass the same
//         once_every(time_between_npc_OM_moves) turn, so an NPC in range of
//         two avatars is moved twice. PENDING POLICY.
//     overmap_buffer.set_scent()          this zone's avatar scent.
//     mission::process_all()              walks ALL world_missions (process
//         global, mission.cpp:128-133) in EVERY zone. mission::fail()
//         (mission.cpp:339-350) notifies get_avatar() only if it owns the
//         mission; the first zone (zone 0) that sees an expired deadline
//         fails it and later zones skip it (status guard), so an owner in
//         another zone is never notified. For giver-less missions,
//         is_complete() (mission.cpp:482-497...) judges against the CURRENT
//         zone's get_avatar(), and zone 0 goes first: zone A's avatar can
//         complete zone B's missions, and wrap_up() (mission.cpp:383-394)
//         then gives A the reward, after a debugmsg about the player
//         mismatch. Neither "once" nor "per zone" is right: it needs a
//         filter by mission::player_id against the zone's avatar. PENDING
//         POLICY.
//     g->perhaps_add_random_npc()         spawn chance around THIS avatar
//         (game.cpp:10358), inserted into overmap_buffer, with its lone-wolf
//         faction added to THIS zone's faction_manager and g->load_npcs():
//         the hourly spawn rate scales with the number of zones.
//
//   PER ZONE (game instance state): g->is_game_over(),
//     g->new_game weather setup, g->gamemode, swapping_dimensions, weather
//     (temperature_cache, update_weather, handle_weather_effects),
//     g->load_npcs(), get_timed_events() (game::timed_events), light
//     level, lightmap/floor/map/visibility caches, scent map, falling,
//     vehicles, fields, items, monmove() (monsters + active NPCs), furniture
//     and terrain field emission; and, PER AVATAR of the zone (below), the
//     blocks that belong to one avatar.
//
// PER AVATAR vs WORLD inside a zone (stage-1 gate, Task 4). The SYNC mirror
// of do_turn() is still a manual copy; what changed is that the blocks that
// do_turn() runs on its single local `u` now run for every avatar of
// game::all_avatars() through process_avatar( a, phase ), each phase at the
// position the block had (so with one avatar the calls and their order are
// the pre-registry ones: checked at run time by --avatars-selftest step 8).
// A non-current avatar is processed inside swap_avatar( a ) because the
// callees read the current avatar (get_avatar()/get_player_character():
// update_body, activities, handle_liquid, sounds, glare, ...). game::
// update_map() is never called for a non-primary avatar (it moves the
// primary), so the reality bubble stays centred on the primary.
// The world blocks run once per step and the ones the engine centres on "the"
// avatar are centred on the world anchor (`u` = get_avatar() at entry).
// "Verified" = callee read for what it touches; "not verified" = classified
// by name/call site only.
//
//   phase / block                          class      notes
//   uncontrolled: heal + set_moves( 0 )    PER AVATAR provisional policy:
//       placeholder primary (as before) and every extra avatar (nobody
//       controls them yet); primaries of other zones untouched (as before).
//   is_game_over, new_game weather,        WORLD      is_game_over() reads
//       gamemode, clock, dimensions,                  the member `u` (primary)
//       temperature_cache, load_npcs,                 only (inventory §6).
//       timed events, missions,
//       mongroups, hordes
//   move_nemesis (HAS_NEMESIS trait)       WORLD      gated by the ANCHOR's
//       trait only, as before (not verified what it does with 2 avatars).
//   body: update_body()                    PER AVATAR verified
//       (character_body.cpp:224-239: needs, stamina, stomach, all on *this;
//       reads weather/map state, no world mutation).
//   update_weather, reset_light_level,     WORLD      verified (map/weather).
//       lightmap dirty
//   perhaps_add_random_npc                 WORLD      spawn chance around the
//       anchor (game.cpp:10358); once, or the spawn rate would scale with
//       the avatar count.
//   activity: activity.do_turn( a )        PER AVATAR uncontrolled avatars
//       have 0 moves, so it is a no-op until avatars get input (not verified
//       per activity type; liquid paths verified under swap, selftest step 6).
//   NPC process_sound_markers (by          WORLD      NPC-side; gated by the
//       distance to the anchor)                       distance to the ANCHOR
//       (running it per avatar would process an NPC's markers twice).
//   sounds: process_sound_markers( &a )    PER AVATAR verified: clears
//       sounds_since_last_turn for ANY avatar (sounds.cpp:770-772), so only
//       the first avatar processed (the primary) hears this turn's sounds.
//       Engine fix needed (sounds.cpp), listed in the Task 4 report.
//   sounds::reset_markers()                WORLD      verified (global markers).
//   scent: scent.set + overmap set_scent   PER AVATAR verified (scent_map.cpp:
//       108-121: one tile per avatar; `typescent` is map-wide, last avatar
//       wins).
//   scent.update( anchor, m )              WORLD      verified: diffusion over
//       a SCENT_RADIUS square around the centre (scent_map.cpp:169-194); run
//       per avatar it would diffuse twice. B's trail outside that square
//       does not diffuse.
//   floor caches, falling, vehmove,        WORLD      verified (map-wide).
//       fields, map items, explosions
//   field: creature_in_field( a )          PER AVATAR verified (one creature).
//   process_sounds, build_map_cache,       WORLD      build_map_cache builds
//       monmove(), overmap_npc_move,                  the single seen_cache
//       furniture/terrain emission                    from the anchor
//       (inventory §4, Task 5). monmove()'s motion-alarm block (per-avatar
//       in nature: u's bio_alarm) stays on the anchor: not split (Task 5).
//   turn: process_turn()                   PER AVATAR verified (character.cpp:
//       2254-2300: effects, items carried, suffer, moves, scent; on *this).
//   turn: handle_weather_effects           MIXED      verified (weather.cpp:
//       459-493): the world half (funnels, decay_fields_and_scent, passive
//       weather effect on ALL creatures, lightning reset) must run once, the
//       character half (wet_character, glare) per avatar. The anchor gets the
//       whole call (as before); other avatars get avatar_weather_effects().
//   invalidate_visibility_cache            WORLD      verified.
//   conditions: bodytemp, wetness, wet     PER AVATAR not verified line by
//       morale, update_morale (1 min)                 line (Character methods
//       on *this; under swap for any accessor read).
//   NPC morale (1 min)                     WORLD      NPC-side.
//   end: check_and_recover_morale (9 t),   PER AVATAR on *this.
//       volume = 0, power balance
//   NOT IN THE MIRROR (pre-existing omission since 81309a5, unchanged here so
//   that one avatar keeps today's calls): do_turn.cpp:508-525 vehicle theft
//   check, stagger out of walls, mount spook. All per avatar if added.
//
//   PROCESS GLOBAL BUFFERS used per zone (NOT moved, NOT made per zone):
//     sounds:: (recent_sounds and sounds_since_last_turn are global and keyed
//     by tripoint_bub_ms) and the explosion_handler queue (global, absolute
//     positions). Whatever one zone leaves in them after its own
//     process_sounds()/process_explosions() is consumed by the next zone
//     processed. Listed in the Task 2 report for the gate.
namespace
{

// True only while process_zone() runs step(): step() then leaves the clock to
// the caller (server_zone::step_all()).
bool step_skips_clock = false;

// Test hooks (server_world_step.h): complete per-avatar passes by character
// id, and the optional execution trace of step().
std::map<int, int> process_avatar_counts;
std::vector<std::string> *step_trace = nullptr;

void trace_world( const char *group )
{
    if( step_trace != nullptr ) {
        step_trace->emplace_back( std::string( "W:" ) + group );
    }
}

const char *phase_name( avatar_phase phase )
{
    switch( phase ) {
        case avatar_phase::uncontrolled:
            return "uncontrolled";
        case avatar_phase::body:
            return "body";
        case avatar_phase::activity:
            return "activity";
        case avatar_phase::sounds:
            return "sounds";
        case avatar_phase::scent:
            return "scent";
        case avatar_phase::field:
            return "field";
        case avatar_phase::turn:
            return "turn";
        case avatar_phase::conditions:
            return "conditions";
        case avatar_phase::end:
            return "end";
    }
    return "?";
}

// SYNC: the per-character half of handle_weather_effects() from
// src/weather.cpp:459-493 @ 680dc75 (rain wetting the character and glare),
// without the world half (fill_water_collectors, decay_fields_and_scent,
// passive weather field effect on all creatures, lightning_active reset),
// which handle_weather_effects() runs once for the world anchor.
// MANTENER EN SINCRONÍA con weather.cpp: si esa función cambia, actualizar esta copia.
// Runs inside swap_avatar( a ): glare() reads get_player_character().
void avatar_weather_effects( avatar &a, const weather_type_id &w )
{
    map &here = get_map();
    if( w->rains && w->precip != precip_class::none ) {
        int wetness = 0;
        if( w->precip == precip_class::very_light ) {
            wetness = 5;
        } else if( w->precip == precip_class::light ) {
            wetness = 30;
        } else if( w->precip == precip_class::heavy ) {
            wetness = 60;
        }
        if( calendar::once_every( 6_seconds ) && !here.is_roofed( a.pos_bub() ) ) {
            wet_character( a, wetness );
        }
    }
    glare( w );
}

// The body of one phase for one avatar (see the table above step()).
void run_avatar_phase( avatar &a, avatar_phase phase, const avatar_step_info &info )
{
    switch( phase ) {
        case avatar_phase::uncontrolled:
            // TEMPORARY - delete in Step 2 of the co-op plan, when avatars get
            // real input. Nobody controls the placeholder nor (yet) any extra
            // avatar: keep them alive (full HP, so the engine's death path -
            // bury_screen(), DEATHCAM query, game over - is never reached for
            // the placeholder) and make them pass their turn (no input, so
            // their moves would otherwise grow without bound). Provisional
            // policy, as in the previous gate.
            // An avatar CAN still die inside a step (e.g. a zombie hit in
            // monmove()); that is not undone: its killer, time_died and any
            // missions failed by Character::die() remain. The next step only
            // heals it back.
            // The primary is kept alive only if it is the placeholder (the
            // anchor zone's): the primaries of other zones are NOT healed and
            // keep their moves (server_zone), as before the registry.
            if( a.name == server_headless::placeholder_avatar_name || !info.primary ) {
                for( const bodypart_id &bp : a.get_all_body_parts() ) {
                    a.set_part_hp_cur( bp, a.get_part_hp_max( bp ) );
                }
                a.set_moves( 0 );
            }
            break;
        case avatar_phase::body:
            a.update_body();
            break;
        case avatar_phase::activity:
            while( a.get_moves() > 0 && a.activity ) {
                a.activity.do_turn( a );
            }
            break;
        case avatar_phase::sounds:
            // Consumes sounds_since_last_turn, which process_sound_markers()
            // CLEARS for any avatar (sounds.cpp:770-772): only the first
            // avatar processed hears this turn's sounds (finding, Task 4
            // report).
            sounds::process_sound_markers( &a );
            break;
        case avatar_phase::scent:
            // No-scent debug mutation has to be processed here or else it takes time to start working
            if( !a.has_flag( json_flag_NO_SCENT ) ) {
                get_scent().set( a.pos_bub(), a.scent, a.get_type_of_scent() );
                overmap_buffer.set_scent( a.pos_abs_omt(),  a.scent );
            }
            break;
        case avatar_phase::field:
            get_map().creature_in_field( a );
            break;
        case avatar_phase::turn: {
            a.process_turn();
            const weather_manager &weather = get_weather();
            if( info.levz >= 0 && !a.is_underwater() ) {
                if( info.world_anchor ) {
                    // World half + this avatar's half, exactly as before.
                    handle_weather_effects( weather.weather_id );
                } else {
                    avatar_weather_effects( a, weather.weather_id );
                }
            }
            break;
        }
        case avatar_phase::conditions: {
            weather_manager &weather = get_weather();
            a.update_bodytemp();
            a.update_body_wetness( *weather.weather_precise );
            a.apply_wetness_morale( weather.temperature );
            if( calendar::once_every( 1_minutes ) ) {
                a.update_morale();
            }
            break;
        }
        case avatar_phase::end:
            if( calendar::once_every( 9_turns ) ) {
                a.check_and_recover_morale();
            }
            // reset player noise
            a.volume = 0;
            // Calculate bionic power balance
            a.power_balance = a.get_power_level() - a.power_prev_turn;
            a.power_prev_turn = a.get_power_level();
            ++process_avatar_counts[a.getID().get_value()];
            break;
    }
}

} // namespace

void process_avatar( avatar &a, avatar_phase phase, const avatar_step_info &info )
{
    const bool swapped = &get_avatar() != &a;
    if( step_trace != nullptr ) {
        step_trace->emplace_back( std::string( "A:" ) + phase_name( phase ) + ":" +
                                  std::to_string( a.getID().get_value() ) + ( swapped ? "*" : "" ) );
    }
    if( swapped ) {
        swap_avatar as_a( a );
        run_avatar_phase( a, phase, info );
    } else {
        run_avatar_phase( a, phase, info );
    }
}

void advance_world_clock()
{
    trace_world( "clock" );
    calendar::turn += 1_turns;
}

namespace
{

// The avatars one step() processes, fixed at the start of the step.
struct step_avatars {
    std::vector<avatar *> list;
    const avatar *primary = nullptr;
    const avatar *anchor = nullptr;
    int levz = 0;

    void run( avatar_phase phase ) const {
        for( avatar *a : list ) {
            avatar_step_info info;
            info.primary = a == primary;
            info.world_anchor = a == anchor;
            info.levz = levz;
            process_avatar( *a, phase, info );
        }
    }
};

} // namespace

bool process_zone()
{
    // Reset on every path, also when step() throws.
    struct reset_flag {
        ~reset_flag() {
            step_skips_clock = false;
        }
    } reset;
    step_skips_clock = true;
    return step();
}

bool step()
{
    // The world anchor: the avatar the world blocks are centred on, as the
    // local `u` of the single-avatar mirror (the primary unless step() runs
    // inside a swap_avatar).
    avatar &u = get_avatar();
    map &m = get_map();

    // Every registered avatar, in game::all_avatars() order (primary first),
    // fixed for the whole step (nothing in the engine adds or removes
    // avatars; only the server does, between steps).
    step_avatars avatars;
    avatars.list = g->all_avatars();
    avatars.primary = avatars.list.empty() ? nullptr : avatars.list.front();
    avatars.anchor = &u;
    if( std::find( avatars.list.begin(), avatars.list.end(), &u ) == avatars.list.end() ) {
        avatars.list.insert( avatars.list.begin(), &u );
    }

    avatars.run( avatar_phase::uncontrolled );
    trace_world( "begin" );

    // do_turn() runs cleanup_at_end() (death screen, world deletion queries)
    // here; the server only reports it.
    if( g->is_game_over() ) {
        return false;
    }

    weather_manager &weather = get_weather();
    if( g->new_game ) {
        // First turn after boot (or after server_zone::create()): same weather
        // setup as do_turn(). Unlike do_turn(), the calendar still advances
        // so that every step() / step_all() is exactly one turn. Under
        // step_all() the clock has already advanced here, so nextweather is
        // set to the new turn (update_weather() below still fires: it runs
        // when calendar::turn >= nextweather).
        g->new_game = false;
        if( get_option<std::string>( "ETERNAL_WEATHER" ) != "normal" ) {
            weather.weather_override = static_cast<weather_type_id>
                                       ( get_option<std::string>( "ETERNAL_WEATHER" ) );
            weather.set_nextweather( calendar::turn );
        } else {
            weather.weather_override = WEATHER_NULL;
            weather.set_nextweather( calendar::turn );
        }
    }
    if( g->gamemode ) {
        g->gamemode->per_turn();
    }
    // The once-per-world-turn part. Skipped under process_zone(): there the
    // caller (server_zone::step_all()) has advanced the clock once for all
    // the zones before processing any of them.
    if( !step_skips_clock ) {
        advance_world_clock();    }

    trace_world( "events" );
    //used for dimension swapping
    if( g->swapping_dimensions ) {
        g->swapping_dimensions = false;
    }

    // starting a new turn, clear out temperature cache
    weather.temperature_cache.clear();

    if( g->npcs_dirty ) {
        g->load_npcs();
    }

    get_timed_events().process();
    mission::process_all();

    if( calendar::once_every( 1_days ) ) {
        overmap_buffer.process_mongroups();
    }

    // Move hordes every turn, move_hordes has its own rate limiting
    overmap_buffer.move_hordes();
    if( calendar::once_every( time_duration::from_minutes( 2.5 ) ) ) {
        if( u.has_trait( trait_HAS_NEMESIS ) ) {
            overmap_buffer.move_nemesis();
        }
    }

    avatars.run( avatar_phase::body );

    trace_world( "weather-light-npc" );
    weather.update_weather();
    g->reset_light_level();
    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; z++ ) {
        m.set_lightmap_cache_dirty( z );
    }

    g->perhaps_add_random_npc( /* ignore_spawn_timers_and_rates = */ false );
    avatars.run( avatar_phase::activity );

    trace_world( "npc-sound-markers" );
    // Process NPC sound events before they move or they hear themselves talking
    for( npc &guy : g->all_npcs() ) {
        if( rl_dist( guy.pos_bub(), u.pos_bub() ) < MAX_VIEW_DISTANCE ) {
            sounds::process_sound_markers( &guy );
        }
    }
    // Consumes sounds_since_last_turn (only cleared for an avatar). Nobody
    // displays the resulting markers, so drop them every turn.
    avatars.run( avatar_phase::sounds );
    trace_world( "reset-markers" );
    sounds::reset_markers();

    scent_map &scent = get_scent();
    avatars.run( avatar_phase::scent );
    trace_world( "scent-update-map" );
    // Diffusion: once, centred on the anchor (scent_map::update works on a
    // SCENT_RADIUS square around its centre).
    scent.update( u.pos_bub(), m );

    // We need floor cache before checking falling 'n stuff
    m.build_floor_caches();

    m.process_falling();
    m.vehmove();
    m.process_fields();
    m.process_items();
    explosion_handler::process_explosions();
    avatars.run( avatar_phase::field );

    trace_world( "monsters" );
    // Apply sounds from previous turn to monster and NPC AI.
    sounds::process_sounds();
    const int levz = m.get_abs_sub().z();
    avatars.levz = levz;
    // Update vision caches for monsters.
    m.build_map_cache( levz, true );
    monmove();
    if( calendar::once_every( time_between_npc_OM_moves ) ) {
        overmap_npc_move();
    }
    if( calendar::once_every( 10_seconds ) ) {
        for( const tripoint_bub_ms &elem : m.get_furn_field_locations() ) {
            const furn_t &furn = *m.furn( elem );
            for( const emit_id &e : furn.emissions ) {
                m.emit_field( elem, e );
            }
        }
        for( const tripoint_bub_ms &elem : m.get_ter_field_locations() ) {
            const ter_t &ter = *m.ter( elem );
            for( const emit_id &e : ter.emissions ) {
                m.emit_field( elem, e );
            }
        }
    }
    // process_turn() + handle_weather_effects() (whole for the anchor, the
    // per-character half for the others).
    avatars.run( avatar_phase::turn );

    trace_world( "visibility" );
    m.invalidate_visibility_cache();

    // bodytemp, wetness, wetness morale, update_morale() (1 minute).
    avatars.run( avatar_phase::conditions );

    trace_world( "npc-morale" );
    if( calendar::once_every( 1_minutes ) ) {
        for( npc &guy : g->all_npcs() ) {
            guy.update_morale();
            guy.check_and_recover_morale();
        }
    }

    // check_and_recover_morale() (9 turns), noise reset, power balance.
    avatars.run( avatar_phase::end );

    return true;
}

int process_avatar_count( int character_id )
{
    const auto it = process_avatar_counts.find( character_id );
    return it == process_avatar_counts.end() ? 0 : it->second;
}

void reset_process_avatar_counts()
{
    process_avatar_counts.clear();
}

void set_step_trace( std::vector<std::string> *out )
{
    step_trace = out;
}

} // namespace server_world
