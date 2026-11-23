#pragma once
#ifndef CATA_SRC_SERVER_HEADLESS_H
#define CATA_SRC_SERVER_HEADLESS_H

#include <string>
#include <vector>

#include "coords_fwd.h"

class avatar;
class map;

// Boots the full CDDA engine without any window or terminal UI, for the
// dedicated co-op server. Runs with `headless_mode` (cached_options.h: no
// windows, sounds or menus; game rules unchanged), not with `test_mode`, and
// follows the init sequence of tests/test_main.cpp.
namespace server_headless
{

// Name of the temporary avatar the engine needs while no player is connected.
// Step 2 of the co-op plan replaces it with the character registry.
extern const char *const placeholder_avatar_name;

// `user_dir` must end in '/'. On success the engine is ready with a
// placeholder avatar on the map. A new world gets a random seed, the scenario
// calendar, a normally generated overmap and a reality bubble centred on the
// placeholder (near the closest city) with its static monsters spawned.
// On failure returns false and fills `err`; never throws and never calls exit().
bool boot( const std::string &world_name, const std::string &user_dir, bool create_if_missing,
           std::string &err );

// Saves map, overmaps, MAPBUFFER, calendar and the placeholder avatar. With
// several server_zone zones alive it calls server_zone::save_all() instead
// (with one zone, or without server_zone, it is game::save() as before).
// Returns whether the world reached the disk. `lost_zones` (optional) gets
// the zones that could not reload their bubble after the save and were freed
// (server_zone::save_report): the disk can be fine while zones are lost, and
// `err` then describes the lost zones although the result is true.
bool save_world( std::string &err, std::vector<int> *lost_zones = nullptr );

// Releases the engine. Safe to call even if boot() was never called.
void shutdown();

// Monsters / NPCs currently tracked in the reality bubble (0 if not booted).
int bubble_monster_count();
int bubble_npc_count();

// Names of the worlds found under `user_dir`, sorted. Before boot() it is a
// plain directory scan of `<user_dir>save/` (no engine state is created, no
// directory or file is written), so main() may return normally afterwards.
// If the engine is already booted it does not rescan; it returns the worlds
// known at boot time and ignores `user_dir`.
std::vector<std::string> list_worlds( const std::string &user_dir );

// Single-server guard for a world: creates `<user_dir>save/<world_name>/server.lock`
// with exclusive creation. Returns false and fills `err` if the lock already
// exists (another server, or a stale lock left by an unclean exit) or cannot be
// created. Never throws (filesystem errors are reported through `err`).
// Call BEFORE boot(): it needs no engine state. If the world folder
// does not exist it fails without writing anything (err lists the available
// worlds), unless `create_folder` is true, in which case the folder is created
// and locked so that boot() can create the world inside it.
bool lock_world( const std::string &user_dir, const std::string &world_name, bool create_folder,
                 std::string &err );

// Removes the lock taken by lock_world(). Safe to call if no lock is held.
void unlock_world();

// Runs the headless boot gate. Returns 0 on PASS, non-zero otherwise.
// Phase 1 boots, generates, places a persistence marker (a terrain change and
// a zombie on one tile near the avatar), advances the calendar and saves; then
// it relaunches `self_exe` with --headless-selftest-phase2 to reload the world
// in a fresh process and verify that the saved state round-trips.
int run_selftest( const std::string &user_dir, const std::string &self_exe );

// Phase 2 of the gate (run in a child process): reloads the world saved by
// phase 1 and checks calendar::turn == expected_turn, that the placeholder
// avatar is inside the loaded map and that the marker described by
// `marker_spec` ("x,y,z,terrain_id", absolute map-square coordinates) still has
// that terrain and a mon_zombie on it.
int run_selftest_phase2( const std::string &user_dir, int expected_turn,
                         const std::string &marker_spec );

// World-turn gate (--world-selftest): boots world "ServerWorldTest", removes
// the monsters the new world spawned in the bubble, places a zombie near the
// placeholder avatar and runs server_world::step() 60 + 120
// times, checking the calendar delta, that the zombie moves on its own and that
// step() keeps returning true with the zombie adjacent. Returns 0 on PASS.
int run_world_selftest( const std::string &user_dir );

// Multi-zone gate (--zones-selftest): boots world "ZonesSelfTest", registers
// the anchor game as zone 0 and checks that a second game instance (zone B)
// can be created far away without losing the active world, that zone_scope
// swaps `g` and restores it (also on exceptions), and that destroying and
// recreating zone B returns its creatures exactly once, then (step 11) places
// a persistence marker per zone, writes the zone avatars to
// `<user_dir>zones_selftest_avatars.json`, saves with server_zone::save_all(),
// shuts down and relaunches `self_exe` with --zones-selftest-phase2 to reload
// the world in a fresh process. Returns 0 on PASS (the child's result included).
int run_zones_selftest( const std::string &user_dir, const std::string &self_exe );

// Phase 2 of the multi-zone gate (child process): boots the saved
// "ZonesSelfTest" world, raises the id counters above the ids in the saved
// avatar file (Ruling 2), recreates zone B with its saved avatar and checks,
// against the values in `expect` (key=value pairs separated by ';', written by
// phase 1), the calendar, both terrain markers, both marker zombies exactly
// once, both avatars and that new ids do not collide with saved ones.
int run_zones_selftest_phase2( const std::string &user_dir, const std::string &expect );

// Multi-zone measurements (--zones-measure, a report without assertions):
// boots world "ZonesMeasure" and prints "[zones-measure] key=value" lines with
// the process memory and the step_all() time with 1..4 zones (the ramp stops
// above a 5500 MB working set), create/destroy/save_all times, step_all() with
// hundreds of monsters (1 and 2 zones), and the overlap experiment (zone B at
// 140/120/90/60 tiles from zone 0: creatures present in both zones, terrain
// mismatches, debug.log errors). Returns 0 once it ran to the end.
int run_zones_measure( const std::string &user_dir );

// headless_mode gate (--headless-mode-selftest): boots world
// "HeadlessModeSelfTest" and checks, with headless_mode on and test_mode off,
// that debugmsg only logs, query_yn returns its default answer, a uilist is
// cancelled at once and logs an error, Character::dispose_item takes its normal
// (non-test) path, liquid_handler::handle_all_liquid ends (headless spills the
// rest on the ground instead of looping on a cancelled menu), the boot ran
// without test_mode and one world step completes;
// then it relaunches `self_exe` with --headless-mode-selftest-legacy-boot to
// measure the old test_mode boot (report only). A watchdog thread aborts the
// process if a step blocks. Returns 0 on PASS.
int run_headless_mode_selftest( const std::string &user_dir, const std::string &self_exe );

// Child of --headless-mode-selftest: boots world "HeadlessModeSelfTestLegacy"
// with test_mode (the old way) and writes the boot time in ms to
// `<user_dir>headless_mode_legacy_boot.txt`. Returns 0 on success.
int run_headless_mode_legacy_boot( const std::string &user_dir );

// Avatar registry gate (--avatars-selftest): boots world "AvatarsSelfTest" and
// checks that a second human avatar can be added to the game (distinct ID,
// free tile, primary unchanged), that swap_avatar redirects get_avatar(),
// get_player_character() and get_player_view() and restores them (nested and
// with an exception), that remove_avatar() refuses an avatar a live nested
// swap would restore, that removing and recreating an avatar leaves no trace,
// that handle_all_liquid under a swap works on the swapped-in avatar (steps
// 1-6), that with two avatars 60 world steps advance the calendar exactly 60
// turns and run the per-avatar processing once per turn for each avatar
// (step 7), and that with one avatar each world step executes the same
// blocks in the same order as before the registry (step 8). A watchdog
// thread aborts the process if a step blocks. Returns 0 on PASS.
int run_avatars_selftest( const std::string &user_dir );

// Builds an extra human avatar for the current `g` (character_type::NOW, like
// the primary in a new world), names it `name`, gives it a character ID from
// the game's single ID sequence (g->assign_npc_id()), places it on the free
// passable tile closest to the primary avatar (same z level, not the
// primary's tile) and registers it with game::add_avatar(). The avatar is
// created inside a swap_avatar on itself, so engine code reached by
// avatar::create() that reads get_avatar() sees the new avatar. Returns the
// registered avatar (owned by the game; valid until game::remove_avatar()),
// or nullptr with `err` filled. Note: creature_tracker does not know extra
// avatars yet (Task 5), so is_empty() still reports their tile as empty.
avatar *add_extra_avatar( const std::string &name, std::string &err );

#if defined(CATA_SERVER_DB)
// PostgreSQL gate (--db-selftest; only in a -DDB=ON build, defined in
// server_db.cpp). Does NOT boot the engine. Reads DATABASE_URL from the
// environment (never printed) and checks, with the engine role: a query, that
// current_user is cdda_engine and not a superuser, that `sessions` and
// accounts.password_hash are denied (SQLSTATE 42501) while accounts(id,
// banned) is readable, that a parameter with an apostrophe is not injected,
// that a closed port fails fast without the DSN in the error, and that
// ensure_connected() reconnects (and throttles) after the backend is
// terminated. `user_dir` is unused (no files are written). A watchdog ends
// the process if a step hangs. Returns 0 on PASS.
int run_db_selftest( const std::string &user_dir );

// Ticket gate (--ticket-selftest; only in a -DDB=ON build, defined in
// server_ticket.cpp). Does NOT boot the engine and needs no database or
// network. Loads the gateway's vectors file (`vectors_path`, normally
// infra/gateway/testdata/ticket_vectors.json; at least 55 cases), runs
// verify_ticket() on every case and requires the exact `expect` (and the
// payload of the ok cases), then runs extra engine-side cases. Prints
// "OK <case>" / "FAIL <case>: ..." and "RESULT: PASS|FAIL"; a watchdog ends
// the process if it hangs. Returns 0 on PASS.
int run_ticket_selftest( const std::string &vectors_path );

// jsonb viability spike (--character-jsonb-spike; only in a -DDB=ON build,
// defined in server_character_spike.cpp; I3 Task 7). Boots world "JsonbSpike"
// headless, gives an extra avatar recognisable state, stores it with
// avatar::serialize, writes it into the real `characters` table (engine role,
// DATABASE_URL; account/world from SPIKE_ACCOUNT_ID/SPIKE_WORLD_ID, created by
// infra/engine-spike.sh), reads it back, loads it into fresh avatars and
// compares field by field and as JSON trees; prints sizes, timings and the
// loader's behaviour on empty/malformed data. `sabotage` ("truncate" or
// "drop-skills") corrupts the main write: the run must then FAIL. Returns 0 on
// PASS.
int run_character_jsonb_spike( const std::string &user_dir,
                               const std::string &sabotage = std::string() );
#endif

// Building blocks of the new-world bootstrap, shared with server_zone.
// Need a booted engine; they use the current `g`.
namespace internal
{
// Whether an avatar may stand on `p` when a world/zone starts: in bounds,
// passable, not deep water and free of creatures.
bool good_start_tile( map &here, const tripoint_bub_ms &p );
// Passable free tile closest to the middle of the central submap of the
// reality bubble (where game::update_map() keeps the avatar).
tripoint_bub_ms pick_start_tile( map &here );
} // namespace internal

} // namespace server_headless

#endif // CATA_SRC_SERVER_HEADLESS_H
