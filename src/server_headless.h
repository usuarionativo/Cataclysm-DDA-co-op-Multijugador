#pragma once
#ifndef CATA_SRC_SERVER_HEADLESS_H
#define CATA_SRC_SERVER_HEADLESS_H

#include <string>
#include <vector>

// Boots the full CDDA engine without any window or terminal UI, for the
// dedicated co-op server. Relies on the engine's existing `test_mode` guard
// and follows the init sequence of tests/test_main.cpp.
namespace server_headless
{

// Name of the temporary avatar the engine needs while no player is connected.
// Step 2 of the co-op plan replaces it with the character registry.
extern const char *const placeholder_avatar_name;

// `user_dir` must end in '/'. On success the engine is ready with a
// placeholder avatar on the map. On failure returns false and fills `err`;
// never throws and never calls exit().
bool boot( const std::string &world_name, const std::string &user_dir, bool create_if_missing,
           std::string &err );

// Saves map, overmaps, MAPBUFFER, calendar and the placeholder avatar.
bool save_world( std::string &err );

// Releases the engine. Safe to call even if boot() was never called.
void shutdown();

// Names of the worlds found under `user_dir`.
std::vector<std::string> list_worlds( const std::string &user_dir );

// Runs the headless boot gate. Returns 0 on PASS, non-zero otherwise.
int run_selftest( const std::string &user_dir );

} // namespace server_headless

#endif // CATA_SRC_SERVER_HEADLESS_H
