#pragma once
#ifndef CATA_SRC_SERVER_DB_WRITER_H
#define CATA_SRC_SERVER_DB_WRITER_H

// Asynchronous database writer of the dedicated server (I3, Task 8b). Only
// compiled into cataclysm-server with -DDB=ON (SERVER_DB_SOURCES).
//
// THE TICK NEVER TOUCHES THE DATABASE. A db_writer owns ONE worker thread;
// that thread creates and owns its own server_db (server_db is one instance
// per thread). The tick only calls the enqueue_*/register_* functions and
// poll_events()/stats(): all of them take a short lock, do O(1) work (no
// I/O, no libpq) and return at once.
//
// Queue: FIFO, bounded by options.max_queue jobs.
// - Saves COALESCE: while a character's newest pending job is a save, a new
//   save replaces its contents in place (only the newest snapshot is
//   written). A mark_dead in between is never jumped over.
// - Clock updates coalesce per world (highest turn).
// - When the queue is full the OLDEST audit/clock job is dropped
//   (dropped_overflow); with none left the incoming audit/clock is dropped.
//   Saves and mark_dead are NEVER dropped by the cap (at most one pending
//   save per character, so they are bounded by the number of characters).
// - Jobs of the same character keep their order.
//
// Versions: register_character(id, version) gives the version the worker
// expects for that character; after each successful save/mark_dead the
// worker increments its own copy. A version conflict (zero rows) STOPS the
// writer for that character (its jobs are skipped) until it is registered
// again; it is reported as an event.
//
// Failures (server_characters::classify):
// - transient: the job stays at the HEAD and is retried with exponential
//   backoff (retry_min..retry_max); reconnection uses server_db's
//   ensure_connected throttling and "reconnect deferred" is just another
//   transient failure (the backoff sleep keeps it from spinning).
// - permanent: the job is dropped, an event is queued, the queue goes on.
// - one warning line at most every warn_interval (counters only: no data,
//   no DSN, no password); recovery after an outage logs one line too.
//
// KNOWN EDGE (unknown outcome): if the connection dies after the server
// applied a save but before the reply arrived, the retry finds the version
// already incremented and reports a conflict (nothing is overwritten). The
// engine then re-reads the row and decides (re-register with the row's
// version and save again).
//
// Shutdown: stop(drain, timeout) flushes the queue within the timeout when
// the database is up; with the database down it returns once the timeout
// expires and reports how many jobs were LOST. Either way it may also wait
// for the one database call in flight (bounded by server_db's timeouts).

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <deque>
#include <unordered_map>
#include <vector>

class server_db;

struct db_writer_options {
    // Queue cap (jobs). See the header comment for what is dropped.
    size_t max_queue = 1000;
    // Exponential backoff after transient failures.
    std::chrono::milliseconds retry_min{ 500 };
    std::chrono::milliseconds retry_max{ 10000 };
    // At most one warning line per interval.
    std::chrono::milliseconds warn_interval{ 10000 };
    // application_name of the worker's session (set after every
    // (re)connection), so an operator can find it in pg_stat_activity.
    std::string application_name = "cataclysm-server-writer";
    // Sink of the warning lines (called on the WORKER thread, without the
    // writer's lock held). Empty: stderr with a "[db-writer]" prefix.
    std::function<void( const std::string & )> log;
    // Pending events kept for poll_events() (oldest dropped beyond it).
    size_t max_events = 1000;
};

enum class db_event_kind { conflict, permanent_failure, recovered };
const char *db_event_kind_name( db_event_kind k );

struct db_event {
    db_event_kind kind = db_event_kind::recovered;
    // "save", "mark_dead", "audit", "clock" (empty for recovered).
    std::string job;
    // Character id for save/mark_dead (empty otherwise).
    std::string character_id;
    std::string sqlstate;
    std::string message;
};

struct db_writer_stats {
    size_t queued = 0;          // jobs waiting (not counting the one in flight)
    bool in_flight = false;     // a job is being executed right now
    uint64_t completed = 0;     // jobs written
    uint64_t coalesced = 0;     // saves/clocks merged into a pending job
    uint64_t dropped_overflow = 0;
    uint64_t retries = 0;       // transient failures (each one is retried)
    uint64_t permanent_failures = 0;
    uint64_t conflicts = 0;
    uint64_t skipped = 0;       // jobs refused/skipped: unknown, blocked or dead character
    uint64_t lost_on_stop = 0;  // jobs still pending when the worker stopped
    uint64_t warnings_logged = 0;
    // "transient", "permanent", "conflict" or "" (none yet); SQLSTATE of it.
    std::string last_error_class;
    std::string last_sqlstate;
    bool connected = false;     // the worker's session is up (last known)
    int backend_pid = 0;        // its server process id, 0 if none
};

struct db_writer_stop_result {
    uint64_t lost = 0;          // jobs that were never written
    long long elapsed_ms = 0;
};

// Read-only view of a pending job (tests and diagnostics).
struct db_job_view {
    std::string job;            // "save", "mark_dead", "audit", "clock"
    std::string key;            // character id or world id
    std::string data;           // save data, death cause, audit payload
    int64_t turn = 0;           // clock
};

class db_writer
{
    public:
        db_writer() = default;
        ~db_writer();
        db_writer( const db_writer & ) = delete;
        db_writer &operator=( const db_writer & ) = delete;

        // Starts the worker; it connects with `conninfo` on its own thread
        // (retrying with backoff while the database is unreachable) and
        // forgets the string once connected. False if already started or the
        // options are invalid. Never blocks on the network.
        bool start( const std::string &conninfo, const db_writer_options &options, std::string &err );

        // Expected version of a character (re-enables it after a conflict).
        void register_character( const std::string &id, int version );
        // The writer's current expected version (empty if not registered).
        std::optional<int> expected_version( const std::string &id ) const;

        // False if the job was refused: writer stopped/stopping, unknown,
        // blocked (after a conflict) or dead character, or (audit/clock)
        // dropped by the cap.
        bool enqueue_save( const std::string &id, const std::string &data, int x, int y, int z,
                           int savegame_version );
        bool enqueue_mark_dead( const std::string &id, const std::string &cause );
        bool enqueue_audit( const std::string &world_id, const std::string &actor,
                            const std::string &event_type, const std::string &payload_json );
        bool enqueue_clock( const std::string &world_id, int64_t turn );

        // Events produced by the worker since the last call (for the tick).
        std::vector<db_event> poll_events();
        db_writer_stats stats() const;
        std::vector<db_job_view> pending() const;

        // drain=false: stop after the job in flight; everything pending is
        // lost. drain=true: keep writing until the queue is empty or
        // timeout_ms expires. Idempotent.
        db_writer_stop_result stop( bool drain, int timeout_ms );

    private:
        enum class job_kind { save, mark_dead, audit, clock };
        struct job {
            job_kind kind = job_kind::audit;
            std::string key;
            std::string data;
            std::string actor;
            std::string event;
            int x = 0;
            int y = 0;
            int z = 0;
            int savegame_version = 0;
            int64_t turn = 0;
        };
        struct char_state {
            int version = 0;
            uint64_t generation = 0;
            bool blocked = false;           // after a conflict, until registered again
            bool dead = false;              // mark_dead written
            bool death_requested = false;   // mark_dead enqueued: later saves refused
        };
        enum class outcome_kind { ok, conflict, transient, permanent };
        struct outcome {
            outcome_kind kind = outcome_kind::permanent;
            std::string sqlstate;
            std::string message;
            bool unknown_class = false;
            int new_version = 0;
        };
        using job_iter = std::list<job>::iterator;

        static const char *job_name( job_kind k );
        static bool is_char_job( job_kind k );
        static bool is_droppable( job_kind k );

        // Worker thread only (never with m_ held).
        void run( std::string conninfo );
        // Connects (first time), reconnects (throttled) and labels the
        // session; false with a transient `fail` if the database is not usable.
        bool prepare_session( std::unique_ptr<server_db> &db, std::string &conninfo, int &last_pid,
                              outcome &fail );
        outcome execute( server_db &db, const job &j, int expected_version );
        void emit( const std::vector<std::string> &lines ) const;

        // All *_locked functions require m_.
        bool accepting_locked() const;
        void push_back_locked( job &&j );
        job take_front_locked();
        void reinsert_failed_locked( job &&j );
        // Makes room for one more job; false if the incoming (droppable) job
        // must be dropped instead.
        bool make_room_locked( bool incoming_droppable );
        void add_event_locked( db_event &&e );
        std::chrono::milliseconds backoff_locked() const;
        void warn_transient_locked( std::vector<std::string> &lines, const outcome &o );
        void warn_permanent_locked( std::vector<std::string> &lines, const job &j, const outcome &o );
        void note_reachable_locked( std::vector<std::string> &lines );

        db_writer_options opt_;
        mutable std::mutex m_;
        std::condition_variable cv_;
        std::thread worker_;

        std::list<job> queue_;
        // Audit/clock jobs of queue_, in queue order (O(1) overflow drop).
        std::deque<job_iter> droppable_;
        // Newest pending job of each character; pending mark_dead per character.
        std::unordered_map<std::string, job_iter> last_char_job_;
        std::unordered_map<std::string, int> pending_marks_;
        // Pending clock job of each world.
        std::unordered_map<std::string, job_iter> clock_job_;
        std::unordered_map<std::string, char_state> chars_;
        std::vector<db_event> events_;

        bool started_ = false;
        bool accepting_ = false;
        bool stop_now_ = false;
        bool draining_ = false;
        std::chrono::steady_clock::time_point drain_deadline_;
        bool in_flight_ = false;
        uint64_t generation_counter_ = 0;

        // Counters (guarded by m_).
        db_writer_stats st_;
        int consecutive_failures_ = 0;
        uint64_t failures_since_warn_ = 0;
        uint64_t permanent_since_warn_ = 0;
        bool warned_once_ = false;
        std::chrono::steady_clock::time_point last_warn_;
        bool warned_perm_once_ = false;
        std::chrono::steady_clock::time_point last_perm_warn_;
};

#endif // CATA_SRC_SERVER_DB_WRITER_H
