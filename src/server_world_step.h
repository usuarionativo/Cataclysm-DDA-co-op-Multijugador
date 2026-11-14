#pragma once
#ifndef CATA_SRC_SERVER_WORLD_STEP_H
#define CATA_SRC_SERVER_WORLD_STEP_H

// One world turn of the dedicated co-op server, without input or UI.
namespace server_world
{

// Advances the booted engine by exactly one world turn (calendar::turn += 1),
// running the world-simulation parts of do_turn() (src/do_turn.cpp) in the
// same order and skipping everything that reads input, draws, opens popups,
// plays sound/music, autosaves or takes screenshots.
// Returns false only when the engine reports game over (game::is_game_over());
// true otherwise. Requires server_headless::boot() to have succeeded.
// May throw: the caller must catch exceptions.
bool step();

} // namespace server_world

#endif // CATA_SRC_SERVER_WORLD_STEP_H
