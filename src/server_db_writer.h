#pragma once
#ifndef CATA_SRC_SERVER_DB_WRITER_H
#define CATA_SRC_SERVER_DB_WRITER_H

// Asynchronous database writer of the dedicated server (I3, Task 8b). Only
// compiled into cataclysm-server with -DDB=ON (SERVER_DB_SOURCES).
//
// THE TICK NEVER TOUCHES THE DATABASE. A db_writer owns ONE worker thread;
// that thread creates and owns its own server_db (server_db is one instance
// per thread). The tick only calls the enqueue_*/register_*/forget_*
// functions and poll_events()/stats(): all of them take a short lock, do
// O(1) work (no I/O, no libpq) and return at once.
//
// Queue: FIFO, bounded by options.max_queue jobs.
// - Saves COALESCE: while a character's newest pending job is a save, a new
//   save replaces its contents in place (only the newest snapshot is
//   written). A mark_dead in between is never jumped over; after a
//   mark_dead is enqueued further saves of that character are refused.
// - Clock updates coalesce per world (highest turn).
// - When the queue is full the OLDEST audit/clock job is dropped
//   (dropped_overflow); with none left the incoming audit/clock is dropped.
//   Saves and mark_dead are NEVER dropped by the cap (per character at most
//   one more save and one mark_dead are pending).
// - Jobs of the same character keep their order.
//
// Versions: register_character(id, version) gives the version the worker
// expects for that character (call it while the writer is idle for that
// character, with the version read from the row); after each successful
// save/mark_dead the worker increments its own copy. A version conflict
// (zero rows) STOPS the writer for that character until it is registered
// again: the conflict and every job of that character skipped afterwards
// are reported as events, so the tick can re-read the row and re-enqueue
// (a death above all).
//
// Failures (server_characters::classify):
// - transient with an empty SQLSTATE (no connection: nothing can progress):
//   the job stays at the HEAD and is retried with exponential backoff
//   (retry_min..retry_max); reconnection uses server_db's ensure_connected
//   throttling and "reconnect deferred" is just another transient failure.
// - transient with a SQLSTATE (the server answers, e.g. 57014, 55P03,
//   53xxx): same, but after stall_after consecutive failures of the SAME job
//   a `stalled` event is queued (once per job) and the job (with the later
//   jobs of its character, keeping their order) moves BEHIND the rest of the
//   queue with its own backoff, so other characters, audits and clocks go on.
// - permanent: the job is dropped, an event is queued, the queue goes on (a
//   permanently failed mark_dead lets the tick enqueue it again).
// - unknown outcome: a save/mark_dead that failed transiently and then
//   meets a version conflict is checked with a read-only SELECT; if the row
//   shows that attempt WAS applied (version = expected+1 and the same data,
//   or dead) it counts as written (stats().auto_resolved), otherwise it is a
//   real conflict.
// - an exception on the worker never ends the process. While a job runs
//   (out of memory in libpq/the repository, the test hook) that job is
//   dropped (stats().lost_worker_error) with a `worker_error` event and the
//   writer goes on with the next job; a throwing log callback only produces
//   a `worker_error` event. An exception anywhere else in the loop (with the
//   lock held, e.g. out of memory in the queue) STOPS the writer cleanly: a
//   `worker_error` event, every later enqueue_* returns false and what was
//   queued counts as lost.
// - a job superseded by a newer save of its character while in flight hands
//   its failure state (streak, stall report, own backoff) to the newer one,
//   so a character the tick keeps saving still stalls once and stays behind.
// - one warning line at most every warn_interval (counters, SQLSTATE and the
//   primary message: no data, no DSN, no password); one unthrottled line the
//   first time each unknown SQLSTATE is seen; recovery logs one line too.
//
// Shutdown: stop(drain, timeout) flushes the queue within the timeout when
// the database is up; with the database down it returns once the timeout
// expires and reports how many jobs were LOST. The timeout is checked
// between jobs, so it may also wait for the one job in flight: connect
// (connect_timeout_s per resolved address: localhost may try ::1 and
// 127.0.0.1) or up to two statements (update_clock) each bounded by
// statement_timeout plus the keepalive window: budget T + ~16 s.
// stop() must be called from one thread (the owner).

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class server_db;

// Test hook only (empty in production): faults the writer injects into a job.
enum class db_writer_fault {
    none,
    transient_before,   // do not run the job; transient failure, SQLSTATE 57014
    transient_after,    // run it; if it succeeded report a lost connection (unknown outcome)
    throw_exception     // throw std::runtime_error on the worker while running it
};

struct db_writer_options {
    // Queue cap (jobs). See the header comment for what is dropped.
    size_t max_queue = 1000;
    // Exponential backoff after transient failures.
    std::chrono::milliseconds retry_min{ 500 };
    std::chrono::milliseconds retry_max{ 10000 };
    // Consecutive transient failures (with a SQLSTATE) of one job before it
    // is reported `stalled` and moved behind the rest of the queue.
    int stall_after = 5;
    // At most one warning line per interval.
    std::chrono::milliseconds warn_interval{ 10000 };
    // application_name of the worker's session (set after every
    // (re)connection), so an operator can find it in pg_stat_activity.
    std::string application_name = "cataclysm-server-writer";
    // Sink of the warning lines (called on the WORKER thread, without the
    // writer's lock held; if it throws, the writer queues a worker_error
    // event and goes on). Empty: stderr with a "[db-writer]" prefix.
    std::function<void( const std::string & )> log;
    // Pending events kept for poll_events() (oldest dropped beyond it,
    // counted in stats().events_dropped).
    size_t max_events = 1000;
    // TEST HOOK (empty in production): called on the worker thread before
    // each job with (job name, key); returns the fault to inject.
    std::function<db_writer_fault( const std::string &, const std::string & )> fault_injector;
};

enum class db_event_kind { conflict, permanent_failure, recovered, skipped, stalled, worker_error };
const char *db_event_kind_name( db_event_kind k );

struct db_event {
    db_event_kind kind = db_event_kind::recovered;
    // "save", "mark_dead", "audit", "clock" (empty for recovered and for a
    // worker_error outside a job).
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
    uint64_t auto_resolved = 0; // of them: unknown outcomes found applied
    uint64_t coalesced = 0;     // saves/clocks merged into a pending job
    uint64_t dropped_overflow = 0;
    uint64_t retries = 0;       // transient failures (each one is retried)
    uint64_t stalled = 0;       // jobs reported stalled
    uint64_t permanent_failures = 0;
    uint64_t conflicts = 0;
    uint64_t skipped = 0;       // jobs refused/skipped: unknown, blocked or dead character
    uint64_t worker_errors = 0; // exceptions caught on the worker
    uint64_t lost_worker_error = 0; // jobs dropped because of an exception on the worker
    uint64_t lost_on_stop = 0;  // jobs still pending when the worker stopped
    uint64_t events_dropped = 0;
    uint64_t warnings_logged = 0;
    // "transient", "permanent", "conflict" or "" (none yet); SQLSTATE of it.
    std::string last_error_class;
    std::string last_sqlstate;
    bool connected = false;     // the worker's session is up (last known)
    int backend_pid = 0;        // its server process id, 0 if none
};

struct db_writer_stop_result {
    uint64_t lost = 0;          // jobs still pending when the worker stopped (= lost_on_stop)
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
        // overwrites its own copy once connected (best effort: the caller's
        // string, std::thread's argument copy and libpq keep theirs). False
        // if already started or the options are invalid. Never blocks on the
        // network.
        bool start( const std::string &conninfo, const db_writer_options &options, std::string &err );

        // Expected version of a character (re-enables it after a conflict).
        void register_character( const std::string &id, int version );
        // Frees the character's entry. False (nothing done) while it has jobs
        // pending or in flight, or if it is not registered.
        bool forget_character( const std::string &id );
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
        using clock_t_ = std::chrono::steady_clock;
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
            // Failure bookkeeping of this job.
            bool failed_transiently = false;   // a retry may meet its own earlier write
            // Data of an earlier attempt that failed transiently and was then
            // superseded/coalesced into this save (it may have been applied).
            bool has_prior = false;
            std::string prior_data;
            int transient_streak = 0;          // consecutive failures with a SQLSTATE
            bool stall_reported = false;
            clock_t_::time_point not_before{};  // own backoff once stalled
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
            bool auto_resolved = false;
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
        // Calls the log sink for each line; returns the message of the last
        // exception the sink threw (empty if none) and counts them.
        std::string emit( const std::vector<std::string> &lines, int &failures ) const;

        // All *_locked functions require m_.
        bool accepting_locked() const;
        void push_back_locked( job &&j );
        // First runnable job (respecting per-job backoff and the order of each
        // character's jobs); end() if none, with the earliest wake-up time.
        job_iter pick_locked( clock_t_::time_point now, clock_t_::time_point &wake );
        job take_locked( job_iter it );
        void reinsert_failed_locked( job &&j, bool to_back );
        // Makes room for one more job; false if the incoming (droppable) job
        // must be dropped instead.
        bool make_room_locked( bool incoming_droppable );
        void add_event_locked( db_event &&e );
        std::chrono::milliseconds backoff_for( int failures ) const;
        void warn_transient_locked( std::vector<std::string> &lines, const outcome &o );
        void warn_permanent_locked( std::vector<std::string> &lines, const job &j, const outcome &o );
        void note_unknown_locked( std::vector<std::string> &lines, const job &j, const outcome &o );
        void note_reachable_locked( std::vector<std::string> &lines );
        void flush_lines( std::unique_lock<std::mutex> &lk, std::vector<std::string> &lines );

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
        // Unknown SQLSTATEs already logged (bounded).
        std::set<std::string> unknown_seen_;

        bool started_ = false;
        bool accepting_ = false;
        bool stop_now_ = false;
        bool draining_ = false;
        clock_t_::time_point drain_deadline_;
        bool in_flight_ = false;
        std::string in_flight_key_;
        uint64_t generation_counter_ = 0;

        // Counters (guarded by m_).
        db_writer_stats st_;
        int consecutive_failures_ = 0;
        uint64_t failures_since_warn_ = 0;
        uint64_t permanent_since_warn_ = 0;
        bool warned_once_ = false;
        clock_t_::time_point last_warn_;
        bool warned_perm_once_ = false;
        clock_t_::time_point last_perm_warn_;
};

#endif // CATA_SRC_SERVER_DB_WRITER_H
