#pragma once
#ifndef CATA_SRC_SERVER_WORLD_STEP_H
#define CATA_SRC_SERVER_WORLD_STEP_H

#include <string>
#include <vector>

class avatar;

// One world turn of the dedicated co-op server, without input or UI.
//
// The world turn mirrors do_turn() (src/do_turn.cpp) and is split in what
// happens once per world turn (advance_world_clock()) and what happens once per
// zone, i.e. per `game` instance (process_zone()). Inside a zone, the blocks
// that belong to one avatar run once per registered avatar
// (game::all_avatars(), process_avatar()) and the world blocks run once. See
// the classification in src/server_world_step.cpp.
namespace server_world
{

// Advances the shared world clock by exactly one turn (calendar::turn += 1).
// It is the only part of the world turn that is process global and must run
// exactly once per world turn, whatever the number of zones. Does not touch
// `g`.
void advance_world_clock();

// Runs one turn of the zone currently in `g` WITHOUT advancing the calendar:
// the world-simulation parts of do_turn() in the same order, skipping
// everything that reads input, draws, opens popups, plays sound/music,
// autosaves or takes screenshots.
// Returns false only when the engine reports game over for this zone
// (game::is_game_over()); true otherwise. Requires server_headless::boot() to
// have succeeded. May throw: the caller must catch exceptions.
bool process_zone();

// advance_world_clock() + process_zone() on the zone in `g` (with the clock
// advanced at its do_turn() position, so a game that is over returns false
// without advancing the calendar). Exactly one world turn per call
// (calendar::turn += 1). Same contract as before the split: returns false only
// on game over; may throw, the caller must catch exceptions.
bool step();

// The per-avatar parts of the world turn, in do_turn() order. step() runs
// each phase for every avatar of game::all_avatars() at the position the
// phase had in the single-avatar mirror, so with one avatar the calls and
// their order are exactly the pre-registry ones. See the table in
// src/server_world_step.cpp for what each phase contains.
enum class avatar_phase : int {
    uncontrolled, // provisional policy for avatars nobody controls: heal, set_moves( 0 )
    body,         // update_body()
    activity,     // activity.do_turn() while moves > 0
    sounds,       // sounds::process_sound_markers( &a )
    scent,        // scent_map::set + overmap_buffer.set_scent at the avatar
    field,        // map::creature_in_field( a )
    turn,         // process_turn() + weather effects on the avatar
    conditions,   // bodytemp, wetness, wetness morale, update_morale (1 min)
    end           // check_and_recover_morale (9 turns), volume, power balance
};

struct avatar_step_info {
    // a == game::all_avatars().front() (the game's member `u`).
    bool primary = true;
    // a is the avatar step() started with (get_avatar() at entry, the
    // primary unless step() is called inside a swap_avatar). The world
    // blocks that the engine centres on "the" avatar (scent diffusion,
    // monmove, random NPC spawn, the world half of handle_weather_effects)
    // run once, centred on this one.
    bool world_anchor = true;
    // Map z level of this turn (step()'s `levz`); read by avatar_phase::turn.
    int levz = 0;
};

// Runs one phase of the world turn for avatar `a` (an avatar registered in the
// current `g`). If `a` is not the current avatar the call runs inside
// swap_avatar( a ), so engine code reached from it that reads get_avatar() /
// get_player_character() works on `a`; the current avatar needs no swap. Never
// calls game::update_map() (it would move the primary). May throw.
void process_avatar( avatar &a, avatar_phase phase, const avatar_step_info &info );

// Test hooks (--avatars-selftest).
// How many complete per-avatar passes (avatar_phase::end) ran for the
// character with this id since the last reset.
int process_avatar_count( int character_id );
void reset_process_avatar_counts();
// While `out` is not null, step() appends one tag per per-avatar phase
// ("A:<phase>:<character id>", with a trailing '*' when it ran inside a
// swap_avatar) and one per group of world blocks ("W:<group>"), in execution
// order. nullptr turns the trace off.
void set_step_trace( std::vector<std::string> *out );

} // namespace server_world

#endif // CATA_SRC_SERVER_WORLD_STEP_H
