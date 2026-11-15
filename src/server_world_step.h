#pragma once
#ifndef CATA_SRC_SERVER_WORLD_STEP_H
#define CATA_SRC_SERVER_WORLD_STEP_H

// One world turn of the dedicated co-op server, without input or UI.
//
// The world turn mirrors do_turn() (src/do_turn.cpp) and is split in what
// happens once per world turn (advance_world_clock()) and what happens once per
// zone, i.e. per `game` instance (process_zone()). See the classification in
// src/server_world_step.cpp.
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

} // namespace server_world

#endif // CATA_SRC_SERVER_WORLD_STEP_H
