#pragma once
#ifndef CATA_SRC_SERVER_HEADLESS_H
#define CATA_SRC_SERVER_HEADLESS_H

#include <string>

// Boots the full CDDA engine inside a process that never opens an ncurses or
// SDL window. Implemented by reusing the engine's existing `test_mode` guard
// (src/cached_options.h) plus the bootstrap order proven in tests/test_main.cpp.
namespace server_headless
{

// Brings up options, static data, the world and the mods, then installs an
// empty reality bubble. `world_name` is reused if it already exists on disk,
// otherwise it is created. `user_dir` must end with '/'.
// Returns false and fills `err` with a human readable reason on failure.
bool boot( const std::string &world_name, const std::string &user_dir, std::string &err );

// Releases the global `g`. Safe to call when boot() was never called.
void shutdown();

// Riesgo 1 gate. Boots the engine, generates and loads a submap grid, advances
// the calendar and writes the world to disk, printing a machine-checkable
// report on stdout. Returns 0 only if every step succeeded.
int run_selftest( const std::string &user_dir );

} // namespace server_headless

#endif // CATA_SRC_SERVER_HEADLESS_H
