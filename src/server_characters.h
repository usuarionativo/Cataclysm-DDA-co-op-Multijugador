#pragma once
#ifndef CATA_SRC_SERVER_CHARACTERS_H
#define CATA_SRC_SERVER_CHARACTERS_H

// Character repository of the dedicated server (I3, Task 8b). Only compiled
// into cataclysm-server with -DDB=ON (SERVER_DB_SOURCES); no engine header
// includes it.
//
// THREADING AND BLOCKING RULE: every function takes the CALLER's server_db,
// which belongs to the caller's thread (server_db is not thread-safe: one
// instance per thread), and BLOCKS (connect/statement timeouts, see
// server_db.h). NEVER call them from the tick thread: writes go through
// db_writer (server_db_writer.h), whose worker thread owns its own
// server_db; reads (admission) run on a DB worker thread of Tasks 9/10.
//
// SQL rules (they follow the exact grants of the engine role, Task 8a):
// - characters: INSERT names only account_id, world_id, name, data, pos_x,
//   pos_y, pos_z, saved_at, savegame_version (id, status, version and
//   created_at come from their defaults); UPDATE sets only data, pos_*,
//   status, died_at, death_cause, version, saved_at, savegame_version.
// - accounts: only `select id, banned` (never `select *`, never FOR
//   SHARE/UPDATE: the role has no UPDATE there).
// - world_clock: a plain UPDATE of (current_turn, updated_at); the role has
//   no INSERT, so a world without its clock row cannot be fixed here.
// - audit_log: INSERT only (the role cannot read it back).
// - every value is a PQexecParams parameter; UUIDs are validated as
//   canonical lowercase text before use; `data`/payloads go as $n::jsonb;
//   a parameter with an embedded NUL byte is refused before sending (libpq
//   would silently truncate it at the NUL).
//
// Every write is ONE statement (its own transaction). A versioned write that
// matches zero rows is a `conflict`: nothing is overwritten and the caller
// decides.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

class server_db;
struct db_result;

namespace server_characters
{

// Canonical lowercase UUID text: 8-4-4-4-12 of [0-9a-f].
bool is_canonical_uuid( const std::string &s );
// World slug grammar of the schema CHECK: ^[a-z0-9-]{1,64}$.
bool is_valid_slug( const std::string &s );

// ---------------------------------------------------------------------------
// Error classification
// ---------------------------------------------------------------------------

// transient: retry later (connection, resources, serialization, locks);
// permanent: never retry (bad data, constraint, permission, unknown).
enum class error_class { transient, permanent };
const char *error_class_name( error_class c );

// Classifies a FAILED db_result (`ok == false`; an ok result returns
// permanent and means nothing). Table (by SQLSTATE class, first two chars):
//   empty SQLSTATE (client-side failure: lost connection, no connection,
//     "reconnect deferred", libpq out of memory)            -> transient
//   25006 read-only transaction (connected to a replica after a failover),
//   08 connection exception, 57 operator intervention (57014 statement
//     timeout, 57P01 terminated backend), 53 insufficient resources,
//     40 transaction rollback (40001, 40P01), 55 object not in
//     prerequisite state (55P03 lock not available), 58 system error
//                                                          -> transient
//   22 data exception (22P02, 22P05 \u0000 in jsonb, 22021 bad UTF-8),
//   23 integrity violation (the 23505 race of create_character is handled
//     before classification), 42 syntax/access (42501, 42P01)
//                                                          -> permanent
//   any other class (0A, 25, 28, XX, P0...)                 -> permanent,
//     and `*unknown` (if given) is set to true so the caller logs it loudly.
error_class classify( const db_result &r, bool *unknown = nullptr );

// ---------------------------------------------------------------------------
// Repository
// ---------------------------------------------------------------------------

enum class repo_status { ok, not_found, conflict, transient_error, permanent_error };
const char *repo_status_name( repo_status s );

struct repo_result {
    repo_status status = repo_status::permanent_error;
    // Server SQLSTATE of the failure (empty for client-side failures and for
    // input refused before sending).
    std::string sqlstate;
    // No DSN, no password (server_db cleans them); empty on success.
    std::string error;
    // The SQLSTATE class is not in the classification table (logged loudly
    // by the writer; treated as permanent).
    bool unknown_class = false;

    bool ok() const {
        return status == repo_status::ok;
    }
};

struct stored_character {
    std::string id;
    std::string name;
    // jsonb text as PostgreSQL returns it (key order and spacing normalised).
    std::string data;
    std::string status;
    int version = 0;
    // NULL in the row -> empty (rows written before migration 000004).
    std::optional<int> savegame_version;
    // pos_* are nullable in the schema: pos_known is false (and x/y/z 0) if
    // any of them is NULL.
    bool pos_known = false;
    int x = 0;
    int y = 0;
    int z = 0;
};

enum class account_state { ok, banned, missing, unavailable };
const char *account_state_name( account_state s );

// `select id from worlds where slug = $1`. False with err if the slug is
// invalid, the world does not exist or the query fails.
bool world_id_by_slug( server_db &db, const std::string &slug, std::string &world_id,
                       std::string &err );

// `select id, banned from accounts where id = $1::uuid`. missing = no row
// (or an invalid uuid, with err); unavailable = the query could not run (DB
// down, or any SQL error: err carries the SQLSTATE). Admission must fail
// CLOSED on anything but ok.
account_state check_account( server_db &db, const std::string &account_id, std::string &err );

// The alive character (status='alive') of the account in the world, or
// not_found.
repo_result alive_character( server_db &db, const std::string &account_id,
                             const std::string &world_id, stored_character &out );

// INSERT of the 9 allowed columns RETURNING id, version. If another caller
// won the race (23505 on characters_one_alive_uidx) the existing alive row
// is re-read and returned with created=false (both callers get the same id).
// Other 23505/23503 -> permanent_error. name: 1-128 bytes of valid
// UTF-8, no control characters. savegame_version > 0, or empty = SQL NULL
// (Ruling 14: the admission of Task 9 inserts a NEW character as data='{}'
// with savegame_version NULL = "not created yet"; Task 10 builds the avatar
// and its first save writes both).
repo_result create_character( server_db &db, const std::string &account_id,
                              const std::string &world_id, const std::string &name,
                              const std::string &data, int x, int y, int z,
                              std::optional<int> savegame_version, stored_character &out,
                              bool &created );

// Versioned save of an ALIVE character:
//   update characters set data=$1::jsonb, pos_x=$2, pos_y=$3, pos_z=$4,
//     savegame_version=$5, version=version+1, saved_at=now()
//   where id=$6::uuid and version=$7 and status='alive' returning version
// Zero rows (stale version, dead or missing character) -> conflict.
repo_result save_character( server_db &db, const std::string &id, int expected_version,
                            const std::string &data, int x, int y, int z, int savegame_version,
                            int &new_version );

// Versioned death: status='dead', died_at=now(), death_cause, version+1,
// saved_at=now(), only if the version matches and the row is alive; zero
// rows -> conflict. `cause` goes through sanitize_text (256 bytes).
repo_result mark_dead( server_db &db, const std::string &id, int expected_version,
                       const std::string &cause, int &new_version );

// insert into audit_log(world_id, actor, event_type, payload). world_id
// empty -> NULL; event_type ^[a-z0-9_.:-]{1,64}$; actor sanitised (at most
// 128 bytes); payload is JSON text ($n::jsonb).
repo_result append_audit( server_db &db, const std::string &world_id, const std::string &actor,
                          const std::string &event_type, const std::string &payload_json );

// update world_clock set current_turn=$2, updated_at=now()
//   where world_id=$1 and current_turn <= $2
// The clock never goes backwards. ok + applied=true: moved (or same turn);
// ok + applied=false: the row exists but holds a later turn (harmless; a
// second SELECT tells it apart); permanent_error: the world has no clock row
// (the engine role cannot insert one). turn >= 0.
repo_result update_clock( server_db &db, const std::string &world_id, int64_t turn,
                          bool &applied );

// Unknown-outcome resolution (used by db_writer after a conflict that follows
// a transient failure of the SAME job; read-only, table-level SELECT):
//   select version, (data = $1::jsonb) from characters
//     where id = $2::uuid and status = 'alive'
// applied = the row is at expected_version+1 with exactly this data, i.e.
// the earlier attempt WAS applied. death_was_applied: version is
// expected_version+1 and status is 'dead'.
repo_result save_was_applied( server_db &db, const std::string &id, int expected_version,
                              const std::string &data, bool &applied );
repo_result death_was_applied( server_db &db, const std::string &id, int expected_version,
                               bool &applied );

// Player text for death_cause/actor (and any engine text sent as a plain
// column): control characters (NUL included) -> space, invalid UTF-8 bytes
// -> '?', at most max_bytes cut at a character boundary.
std::string sanitize_text( const std::string &in, size_t max_bytes );

// --characters-selftest (dispatched from server_main.cpp under
// CATA_SERVER_DB). Does not boot the engine. Reads DATABASE_URL (engine
// role) and the CHARTEST_* fixtures created by infra/engine-characters.sh;
// refuses to run unless the database is cdda_test and the role is
// cdda_engine (not superuser). Prints "[characters-selftest] ..." lines and
// "RESULT: PASS|FAIL"; returns the process exit code.
int run_characters_selftest();

} // namespace server_characters

#endif // CATA_SRC_SERVER_CHARACTERS_H
