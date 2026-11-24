#pragma once
#ifndef CATA_SRC_SERVER_PERSISTENCE_H
#define CATA_SRC_SERVER_PERSISTENCE_H

// Character persistence of the dedicated server (I3, Task 10): wires the
// admission gate (Task 9) and the async db_writer (Task 8b) into the server
// loop of server_main.cpp. Only compiled into cataclysm-server with -DDB=ON
// (SERVER_DB_SOURCES, outside the engine GLOB); no engine header includes it
// and no engine object is rebuilt for it.
//
// THREADING: every runtime method runs on the TICK THREAD (the thread that
// polls the NetServer and calls server_world::step()). Engine state (avatars,
// map, id counters) is only touched there: serialization and
// deserialization of avatars run on the tick thread; only the database I/O
// runs elsewhere (the gate's worker for admissions, the db_writer's worker for
// saves/deaths/audit/clock, and a small row reader thread for conflicts). The
// tick never waits on the database: it enqueues and polls.
//
// Only preflight() and shutdown() block (boot and exit, never while serving).

#include "net_protocol.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class NetServer;
struct NetClientInfo;

namespace server_persistence
{

// Sent to a client right before the server closes it because its character
// died (then a NetHandshakeTicketAck accepted=0 / reject none and the ENet
// disconnection follow). Server-side message: net_protocol.h is unchanged.
constexpr NetMsgType NET_MSG_CHARACTER_DIED = static_cast<NetMsgType>( 20 );
// TEST HOOK channel (client <-> server, text payload after the header). Only
// processed when the server runs with --persistence-test-hooks AND the
// environment has PERSTEST_ALLOW_HOOKS=1 (set by --persistence-selftest);
// otherwise ignored like any unknown message.
constexpr NetMsgType NET_MSG_PERSIST_TEST = static_cast<NetMsgType>( 200 );
constexpr size_t persist_test_max_text = 4000;

#pragma pack(push, 1)
struct NetCharacterDied {
    NetHeader header;          // type = NET_MSG_CHARACTER_DIED
    char      character_id[40]; // characters.id (uuid text), NUL-terminated
};
#pragma pack(pop)
static_assert( sizeof( NetCharacterDied ) == 45, "NetCharacterDied wire size" );

struct options {
    // DATABASE_URL (engine role) and TICKET_SECRET: from the environment only,
    // never logged.
    std::string conninfo;
    std::string secret;
    // worlds.slug of the world this server runs (--world-slug).
    std::string world_slug;
    // Turns (world steps, one per real second) between two batch saves
    // (--save-interval-sec).
    int save_interval_s = 30;
    // --players: the gate admits at most this many at once.
    int max_players = 8;
    // db_writer::stop(true, T) at shutdown (the writer may take ~16 s more
    // for the job in flight, see server_db_writer.h).
    int writer_stop_timeout_ms = 10000;
    // A departed character's last state stays in memory this long (so a
    // quick reconnect continues from it even before its final save lands).
    int handoff_retention_s = 600;
    // --persistence-test-hooks (and PERSTEST_ALLOW_HOOKS=1).
    bool test_hooks = false;
    // Test hook "stop": asks the server loop to stop (as SIGTERM does).
    std::function<void()> request_stop;
};

// Facts read from the database before the engine boots.
struct boot_info {
    std::string world_id;
    // max(data->>'id') over the world's characters (0 if none).
    int max_character_id = 0;
};

// BLOCKING (boot only, before the engine and before any thread): connects
// with the engine role, resolves the world slug and reads the highest stored
// character id. False with `err` (no DSN, no secret) if the database is
// unreachable, the slug is invalid or the world does not exist: the server
// then refuses to start (fail fast).
bool preflight( const options &opt, boot_info &out, std::string &err );

class runtime
{
    public:
        explicit runtime( NetServer &server );
        ~runtime();
        runtime( const runtime & ) = delete;
        runtime &operator=( const runtime & ) = delete;

        // After server_headless::boot() and BEFORE NetServer::start(): raises
        // the engine id counters above the stored ids, starts the db_writer,
        // the row reader and the admission gate (ticket mode, max_admitted =
        // max_players) and sets the NetServer peer reserve.
        bool start( const options &opt, const boot_info &info, std::string &err );

        // NetServer callbacks (forward them; tick thread).
        void on_connect( const NetClientInfo &info );
        void on_disconnect( uint32_t client_id );
        // True = consumed here (admission traffic, an unadmitted client, a
        // test hook): the caller must NOT treat it as a game message.
        bool on_message( uint32_t client_id, const uint8_t *data, size_t len );

        // Every loop iteration: gate events (departures first, then
        // admissions: avatars are built/loaded/removed here), writer events
        // (conflicts), reader results, handoff purge.
        void pump();
        // Around every server_world::step() (also when it throws).
        void before_step();
        void after_step();

        // Shutdown (after the loop): final saves of every connected
        // character, gate.stop(), db_writer stop(true, T); logs what was lost.
        // Idempotent.
        void shutdown();

        // One line for the heartbeat log.
        std::string heartbeat() const;

    private:
        struct impl;
        std::unique_ptr<impl> p_;
};

// --persistence-selftest (dispatched from server_main.cpp under
// CATA_SERVER_DB). Does not boot the engine itself: it launches `self_exe` as
// child server processes (--db, test hooks), drives them over ENet with
// NetTicketClient and checks the rows in cdda_test (engine role). Reads
// DATABASE_URL, TICKET_SECRET (test secret) and the PERSTEST_* fixtures of
// infra/engine-persistence.sh. Prints "[persistence-selftest] ..." lines and
// "RESULT: PASS|FAIL"; returns the exit code.
int run_persistence_selftest( const std::string &user_dir, const std::string &self_exe );

} // namespace server_persistence

#endif // CATA_SRC_SERVER_PERSISTENCE_H
