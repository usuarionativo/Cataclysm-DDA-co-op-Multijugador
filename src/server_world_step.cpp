#include "server_world_step.h"

#include <algorithm>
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
// left out. Since delivery 1 (multi-zone gate, Task 2) the world turn is split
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
//   PER ZONE (game instance state): placeholder heal, g->is_game_over(),
//     g->new_game weather setup, g->gamemode, swapping_dimensions, weather
//     (temperature_cache, update_weather, handle_weather_effects),
//     g->load_npcs(), get_timed_events() (game::timed_events), the avatar
//     (update_body, activity, process_turn, bodytemp, morale, power), light
//     level, lightmap/floor/map/visibility caches, scent map, falling,
//     vehicles, fields, items, monmove() (monsters + active NPCs), furniture
//     and terrain field emission.
//
//   PROCESS GLOBAL BUFFERS used per zone (NOT moved, NOT made per zone):
//     sounds:: (recent_sounds and sounds_since_last_turn are global and keyed
//     by tripoint_bub_ms) and the explosion_handler queue (global, absolute
//     positions). Whatever one zone leaves in them after its own
//     process_sounds()/process_explosions() is consumed by the next zone
//     processed. Listed in the Task 2 report for the gate.
void advance_world_clock()
{
    calendar::turn += 1_turns;
}

namespace
{

// True only while process_zone() runs step(): step() then leaves the clock to
// the caller (server_zone::step_all()).
bool step_skips_clock = false;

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
    avatar &u = get_avatar();
    map &m = get_map();

    // TEMPORARY - delete in Step 2 of the co-op plan, when the placeholder
    // avatar is replaced by real per-account characters.
    // Nobody controls the placeholder: keep it alive (full HP, so the engine's
    // death path - bury_screen(), DEATHCAM query, game over - is never reached)
    // and make it pass its turn (no input, so its moves would otherwise grow
    // without bound).
    // The placeholder CAN still die inside a step (e.g. a zombie hit in
    // monmove()); that is not undone: its killer, time_died and any missions
    // failed by Character::die() remain. The next step only heals it back.
    // Only the avatar with the placeholder name (the anchor zone's) is kept
    // alive: avatars of other zones are NOT healed and keep their moves.
    if( u.name == server_headless::placeholder_avatar_name ) {
        for( const bodypart_id &bp : u.get_all_body_parts() ) {
            u.set_part_hp_cur( bp, u.get_part_hp_max( bp ) );
        }
        u.set_moves( 0 );
    }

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
        advance_world_clock();
    }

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

    u.update_body();

    weather.update_weather();
    g->reset_light_level();
    for( int z = -OVERMAP_DEPTH; z <= OVERMAP_HEIGHT; z++ ) {
        m.set_lightmap_cache_dirty( z );
    }

    g->perhaps_add_random_npc( /* ignore_spawn_timers_and_rates = */ false );
    while( u.get_moves() > 0 && u.activity ) {
        u.activity.do_turn( u );
    }

    // Process NPC sound events before they move or they hear themselves talking
    for( npc &guy : g->all_npcs() ) {
        if( rl_dist( guy.pos_bub(), u.pos_bub() ) < MAX_VIEW_DISTANCE ) {
            sounds::process_sound_markers( &guy );
        }
    }
    // Consumes sounds_since_last_turn (only cleared for the avatar). Nobody
    // displays the resulting markers, so drop them every turn.
    sounds::process_sound_markers( &u );
    sounds::reset_markers();

    scent_map &scent = get_scent();
    // No-scent debug mutation has to be processed here or else it takes time to start working
    if( !u.has_flag( json_flag_NO_SCENT ) ) {
        scent.set( u.pos_bub(), u.scent, u.get_type_of_scent() );
        overmap_buffer.set_scent( u.pos_abs_omt(),  u.scent );
    }
    scent.update( u.pos_bub(), m );

    // We need floor cache before checking falling 'n stuff
    m.build_floor_caches();

    m.process_falling();
    m.vehmove();
    m.process_fields();
    m.process_items();
    explosion_handler::process_explosions();
    m.creature_in_field( u );

    // Apply sounds from previous turn to monster and NPC AI.
    sounds::process_sounds();
    const int levz = m.get_abs_sub().z();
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
    u.process_turn();

    if( levz >= 0 && !u.is_underwater() ) {
        handle_weather_effects( weather.weather_id );
    }

    m.invalidate_visibility_cache();

    u.update_bodytemp();
    u.update_body_wetness( *weather.weather_precise );
    u.apply_wetness_morale( weather.temperature );

    if( calendar::once_every( 1_minutes ) ) {
        u.update_morale();
        for( npc &guy : g->all_npcs() ) {
            guy.update_morale();
            guy.check_and_recover_morale();
        }
    }

    if( calendar::once_every( 9_turns ) ) {
        u.check_and_recover_morale();
    }

    // reset player noise
    u.volume = 0;

    // Calculate bionic power balance
    u.power_balance = u.get_power_level() - u.power_prev_turn;
    u.power_prev_turn = u.get_power_level();

    return true;
}

} // namespace server_world
