#pragma once
#ifndef CATA_SRC_SERVER_ADMISSION_H
#define CATA_SRC_SERVER_ADMISSION_H

// Ticket admission of the dedicated server (I3, Task 9). Only compiled into
// cataclysm-server with -DDB=ON (SERVER_DB_SOURCES); no engine header
// includes it.
//
// FLOW (Ruling 16):
//   tick thread  : NetServer (ticket mode) -> admission_gate::on_net_message
//                  -> exact frame size -> bounded copy of the ticket field
//                  (NUL required inside) -> protocol version -> verify_ticket
//                  (pure, no DB) -> a bad ticket is rejected AT ONCE with its
//                  exact NetReject, without enqueueing and without any
//                  database work; a good one is enqueued (bounded queue).
//   worker thread: ONE thread, which owns the gate's ONLY server_db (created
//                  inside it), runs admit_db_part(): check_account (banned is
//                  re-checked on every admission) -> alive_character (the DB
//                  row is authoritative; the ticket's chr is only a hint) ->
//                  create_character if none -> audit rows.
//   tick thread  : admission_gate::tick() applies the results IN ORDER: acks,
//                  set_client_authenticated, the account registry (one active
//                  connection per account, NEWEST wins: the previous client
//                  gets a `replaced` notice and is disconnected), handshake
//                  and admission timeouts; it returns the events Task 10
//                  consumes (admitted / replaced / disconnected ...).
//
// THREADING: every admission_gate method except stats() is called from the
// tick thread only (the one that polls the NetServer). The worker never
// touches the NetServer nor the registry. The log callback is serialized by
// the gate (it may run on either thread).
//
// The ticket text and the secret are never logged, never stored in the
// queue (the worker receives the VERIFIED payload only) and never sent back.

#include "net_protocol_ticket.h"
#include "server_characters.h"
#include "server_ticket.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class NetServer;
struct NetClientInfo;
class server_db;

namespace server_admission
{

// What the tick thread enqueues for the worker (the ticket text never goes
// into the queue: only the payload verify_ticket() accepted).
struct admission_request {
    uint32_t client_id = 0;
    ticket_payload payload;
    // Wall-clock Unix seconds used to verify the ticket.
    int64_t now_unix = 0;
};

struct admission_result {
    uint32_t client_id = 0;
    bool ok = false;
    // none when ok; otherwise the coarse code sent to the client.
    NetReject code = NetReject::unavailable;
    std::string account;
    std::string world;
    std::string character_id;
    // The authoritative row (ok only): data is '{}' and savegame_version
    // empty for a character not created yet (see docs / Task 10 rule).
    server_characters::stored_character character;
    // True only for the admission whose INSERT created the row (the loser of
    // a 23505 race and every later admission get false).
    bool created = false;
    // exp - now of the ticket (seconds; negative when expired).
    int64_t expiry_margin_s = 0;
    // Set by admission_gate::tick(): the previous connection of the account
    // that this admission replaced (0 = none).
    uint32_t replaced_client_id = 0;
    // The ticket's chr named another character than the alive row (audited).
    bool chr_mismatch = false;
    // Every audit row of this admission was written.
    bool audit_ok = true;
    // Audit rows written (admission_ok / admission_rejected /
    // admission_chr_mismatch).
    int audit_ok_rows = 0;
    int audit_rejected_rows = 0;
    int audit_mismatch_rows = 0;
    // SQLSTATE of a database failure (empty for client-side failures).
    std::string sqlstate;
    // A permanent database failure (bad credentials, 42xxx...): logged with a
    // distinct line.
    bool db_permanent = false;
    // For the server log only (no ticket, no secret, no DSN).
    std::string log_detail;
};

// "Superviviente-<first 8 hex of the account uuid>" (Ruling 14: the engine
// role cannot read accounts.username and the ticket does not carry it).
std::string new_character_name( const std::string &account_id );

// The database part of an admission, synchronous and BLOCKING (worker thread
// or selftest only; never the tick thread). `payload` must come from a
// successful verify_ticket(). In order:
//   0. acc (or chr) not a canonical uuid -> ticket_malformed (no query, no
//      audit row; cannot happen after verify_ticket)
//   1. payload.wld != world_id -> ticket_world (defence in depth, no query)
//   2. check_account: banned -> banned; missing -> ticket_signature (a validly
//      signed ticket of an account this database does not know: the client
//      gets "invalid ticket", the log says "cuenta inexistente");
//      unavailable -> unavailable
//   3. alive_character (the row wins; chr != row id -> admission_chr_mismatch
//      audit, the row is admitted; chr given but no alive row -> proceeds as
//      no character)
//   4. none -> create_character( name, data='{}', pos 0,0,0, savegame_version
//      NULL ); the 23505 race returns the existing row with created=false
//   5. audit: admission_ok (ok) / admission_rejected (banned, missing);
//      actor = account id; payload without the ticket. An audit failure does
//      not deny the admission (audit_ok=false, logged).
// Any database failure -> unavailable (fail CLOSED). `repo_calls`, if given,
// is incremented once per repository call made (the selftest's query
// counter). Only std::bad_alloc can escape.
admission_result admit_db_part( server_db &db, const ticket_payload &payload,
                                const std::string &world_id, int64_t now_unix,
                                uint32_t client_id, uint64_t *repo_calls = nullptr );

struct gate_options {
    // DATABASE_URL of the engine role; the worker connects with it (inside
    // the worker thread). Never logged.
    std::string conninfo;
    // TICKET_SECRET (read ONCE at startup, before any thread). Never logged.
    std::string secret;
    // Canonical lowercase uuid of the world this server runs (Task 10:
    // world_id_by_slug).
    std::string world_id;
    // Requests waiting for the worker (not counting the one in flight); a
    // valid ticket arriving with the queue full -> server_full at once.
    size_t max_pending = 64;
    // A connection that does not send a valid-format ticket handshake in this
    // time is disconnected.
    std::chrono::milliseconds handshake_timeout{ 5000 };
    // A request still unanswered by the worker after this time is answered
    // `unavailable` and the client disconnected (its late result is dropped).
    std::chrono::milliseconds admission_timeout{ 30000 };
    // After a failed connection attempt the worker answers `unavailable`
    // without retrying for this long (a dead database is not hammered).
    std::chrono::milliseconds connect_retry{ 2000 };
    // Accepted tickets with exp - now below this get a clock-skew warning.
    int64_t skew_warn_s = 5;
    // ... and above this too (the engine clock is behind the gateway's: the
    // gateway issues 60 s tickets).
    int64_t future_warn_s = 65;
    // Rate limit of the database failure lines (one per kind per interval).
    std::chrono::milliseconds warn_interval{ 10000 };
    // Connections not admitted yet allowed at the same time, in total and
    // per IP address: awaiting a handshake, pending on the worker, AND
    // never-admitted ones still closing after a rejection (they hold an ENet
    // peer until closing_grace drops them). A new connection beyond either
    // cap is dropped at once (the NEWEST one), so peers without a valid
    // ticket cannot hold every slot. Admitted connections being closed
    // (replaced, denied) count in no cap: the NetServer's peer reserve must
    // cover them (up to admitted_close_grace).
    size_t max_unadmitted = 16;
    size_t max_unadmitted_per_ip = 4;
    // A connection never admitted that is being closed (rejected after its
    // handshake: the ack was queued and flushed with the graceful
    // disconnection) is dropped at once (NetServer::drop_client, carrying
    // the ORIGINAL reject code as the disconnect data) after this grace, so a
    // mute peer cannot keep its ENet slot until ENet's own timeout. 3 s: on a
    // real link (RTT ~300 ms, ENet retransmission timeout ~0.5-1 s) a lost
    // first ack datagram still gets one or two retransmissions within it;
    // after it the peer only gets the code through the disconnect.
    std::chrono::milliseconds closing_grace{ 3000 };
    // Same bound for a connection that WAS admitted and is being closed
    // gracefully (replaced, denied): the notice must arrive, but a mute peer
    // is dropped after this.
    std::chrono::milliseconds admitted_close_grace{ 5000 };
    // Admitted connections at the same time (Task 10: the server's
    // --players). A valid ticket of an account WITHOUT an active connection
    // gets `server_full` on the tick thread, before any database work, when
    // this many are admitted; re-checked when the worker's result is applied
    // (several pending requests). A replacement of the SAME account never
    // counts as one more.
    size_t max_admitted = 8;
    // Single-use tickets (Ruling 17): SHA-256 of every ticket handed to the
    // worker is remembered until its exp; a second use is rejected
    // `ticket_signature` ("ticket ya usado" in the log) without any DB work.
    // At most this many live entries; with the cache full (after purging the
    // expired ones) a new ticket gets `server_full`.
    size_t max_used_tickets = 65536;
    // Wall-clock Unix seconds (default: std::time). Injectable for tests.
    std::function<int64_t()> clock;
    // Log sink (default: stderr with the "[admission] " prefix). Serialized.
    std::function<void( const std::string & )> log;
    // TEST HOOK (empty in production; only --admission-selftest sets it):
    // called on the worker right before the database part of each request;
    // it may block or throw. Throwing worker_abort_for_test kills the worker
    // (exercises the last-resort path); any other exception is caught per
    // request.
    std::function<void( const admission_request & )> fault_injector;
};

// TEST ONLY: see gate_options::fault_injector.
struct worker_abort_for_test {
};

struct admission_event {
    enum class kind {
        admitted,     // client_id admitted: result holds the row (Task 10 builds/loads the avatar)
        replaced,     // client_id (the OLD one) was replaced by a newer connection of `account`:
        // Task 10 saves and removes its avatar; it has been sent `replaced` and disconnected
        rejected,     // client_id got `code` and is being disconnected (never admitted)
        disconnected, // an ADMITTED client left (not replaced): Task 10 saves and removes it
        timed_out,    // no valid handshake within handshake_timeout (code none), or the
        // worker did not answer within admission_timeout (code unavailable)
        denied,       // an admitted client was denied by the caller (deny()): it got
        // `code`, was unregistered and is being disconnected (no
        // `disconnected` event follows)
    };
    kind type = kind::rejected;
    uint32_t client_id = 0;
    std::string account;
    std::string character_id;
    NetReject code = NetReject::none;
    // Full result for `admitted` (and `rejected` when it came from the worker).
    admission_result result;
};

const char *event_kind_name( admission_event::kind k );

struct gate_stats {
    uint64_t handshakes = 0;            // NET_MSG_HANDSHAKE_TICKET received
    uint64_t bad_frames = 0;            // wrong size or no NUL inside the field
    uint64_t rejected_version = 0;
    uint64_t rejected_malformed = 0;
    uint64_t rejected_signature = 0;
    uint64_t rejected_expired = 0;
    uint64_t rejected_world = 0;
    uint64_t rejected_banned = 0;
    uint64_t rejected_unavailable = 0;
    uint64_t rejected_server_full = 0;
    uint64_t verify_exceptions = 0;     // verify_ticket threw (bad_alloc)
    uint64_t enqueued = 0;              // requests handed to the worker
    uint64_t db_parts_run = 0;          // admit_db_part calls made by the worker
    uint64_t repo_calls = 0;            // repository calls made by the worker
    uint64_t db_connect_attempts = 0;   // server_db::connect calls by the worker
    uint64_t worker_errors = 0;         // exceptions caught on the worker
    uint64_t admitted = 0;
    uint64_t replaced = 0;
    uint64_t handshake_timeouts = 0;
    uint64_t admission_timeouts = 0;
    uint64_t ignored_unauthenticated = 0; // other messages of unadmitted clients
    uint64_t ignored_second_handshake = 0; // handshakes while pending/admitted/closing
    uint64_t results_discarded = 0;     // worker results whose client left/timed out
    uint64_t audit_failures = 0;
    uint64_t audit_ok_rows = 0;         // audit rows written by the worker
    uint64_t audit_rejected_rows = 0;
    uint64_t audit_mismatch_rows = 0;
    uint64_t skew_warnings = 0;
    uint64_t replays_rejected = 0;      // second use of a ticket (single-use cache)
    uint64_t used_tickets = 0;          // live entries of the single-use cache (now)
    uint64_t capped_unadmitted = 0;     // connections dropped by max_unadmitted
    uint64_t capped_per_ip = 0;         // connections dropped by max_unadmitted_per_ip
    uint64_t denied = 0;                // deny() calls that denied a client
    uint64_t closing_dropped = 0;       // closing peers dropped after their grace
    uint64_t rejected_admitted_cap = 0; // server_full because of max_admitted
    uint64_t queue_high_water = 0;
    uint64_t queued = 0;                // now
    bool in_flight = false;             // now
    bool worker_alive = false;          // now
};

class admission_gate
{
    public:
        admission_gate( NetServer &server, gate_options options );
        // Calls stop() (the events it returns are dropped).
        ~admission_gate();
        admission_gate( const admission_gate & ) = delete;
        admission_gate &operator=( const admission_gate & ) = delete;

        // Puts the NetServer in ticket mode and starts the worker. False (with
        // err) if the options are invalid (secret < 32 bytes, world id not a
        // canonical uuid, empty conninfo, max_pending 0) or it already ran.
        bool start( std::string &err );

        // ---- Tick thread. Forward these from the NetServer callbacks.
        void on_net_connect( const NetClientInfo &info );
        void on_net_disconnect( uint32_t client_id );
        // True = consumed by the gate (a ticket handshake, or a message of a
        // client that is not admitted): do NOT process it as a game message.
        // False = an admitted client's message (or a PING) for the game loop.
        bool on_net_message( uint32_t client_id, const uint8_t *data, size_t len );
        // Applies the worker's results, enforces the timeouts and returns the
        // events since the previous call (also those produced by the three
        // callbacks above). Never blocks on the database.
        std::vector<admission_event> tick();
        // Stops admitting: joins the worker (it finishes the request in
        // flight: bounded by the database timeouts, ~16 s worst case), then
        // every request not applied yet (queued, in flight or finished but
        // not applied) is answered `unavailable` and its client disconnected
        // (rejected events). Admitted clients stay admitted (Task 10 saves
        // them). Later handshakes get `unavailable`. Idempotent.
        std::vector<admission_event> stop();

        // Denies an ADMITTED client after the fact (Task 10: e.g. a row whose
        // savegame_version is NULL with data <> '{}', or newer than the
        // engine): sends it a ticket ack with accepted=0 and `code`, marks it
        // unauthenticated, unregisters it (if it is still the account's
        // connection), disconnects it gracefully and emits a `denied` event
        // (returned by the next tick()). False if the client is not admitted.
        bool deny( uint32_t client_id, NetReject code );

        // ---- Tick thread queries.
        // NOTE: on_net_message() returns false for a PING of a client that is
        // NOT admitted (NetServer answers it); the game loop must check
        // is_admitted() before treating a message as a player's.
        bool is_admitted( uint32_t client_id ) const;
        // 0 if the account has no active connection.
        uint32_t client_of_account( const std::string &account ) const;
        std::string account_of_client( uint32_t client_id ) const;
        size_t registered_count() const;

        // ---- Any thread.
        gate_stats stats() const;

    private:
        enum class conn_state { awaiting, pending, admitted, closing };
        struct conn {
            conn_state state = conn_state::awaiting;
            std::chrono::steady_clock::time_point since;
            std::string address;
            std::string account;
            std::string character_id;
            // header.sequence of the client's ticket handshake (echoed in acks).
            uint32_t sequence = 0;
            // It was admitted at some point (a closing one was replaced or
            // denied, not rejected).
            bool was_admitted = false;
            // Code it was closed with (close_conn); re-sent as the ENet
            // disconnect data if its grace expires and it is dropped.
            NetReject reject_code = NetReject::none;
        };
        struct digest_hash {
            size_t operator()( const std::array<uint8_t, 32> &d ) const;
        };

        void handle_handshake( uint32_t client_id, const uint8_t *data, size_t len );
        void reject( uint32_t client_id, NetReject code, const std::string &detail,
                     const admission_result *from_worker );
        void send_ack( uint32_t client_id, bool accepted, NetReject code );
        // Disconnects (gracefully) and marks closing; a client the NetServer
        // does not know is forgotten at once.
        void close_conn( uint32_t client_id, NetReject reason );
        // Immediate drop (mute peers, caps): NetServer::drop_client.
        void drop_conn( uint32_t client_id, NetReject reason );
        void purge_used_tickets( int64_t now_unix );
        void apply_result( admission_result &r );
        void count_reject_locked( NetReject code );
        void log( const std::string &line );
        void worker_main();
        admission_result run_request( const admission_request &req, std::unique_ptr<server_db> &db,
                                      bool &have_fail,
                                      std::chrono::steady_clock::time_point &last_fail );
        void warn_db( int kind, const std::string &line );

        NetServer &server_;
        gate_options opt_;

        // Tick thread only.
        std::map<uint32_t, conn> conns_;
        std::map<std::string, uint32_t> by_account_;
        std::vector<admission_event> events_;
        // Single-use cache: SHA-256(ticket) -> exp (tick thread only).
        std::unordered_map<std::array<uint8_t, 32>, int64_t, digest_hash> used_tickets_;
        int64_t last_purge_s_ = 0;
        bool started_ = false;
        bool stopped_ = false;

        // Shared with the worker (m_).
        mutable std::mutex m_;
        std::condition_variable cv_;
        std::deque<admission_request> queue_;
        std::vector<admission_result> results_;
        bool stop_worker_ = false;
        bool in_flight_ = false;
        uint32_t in_flight_client_ = 0;
        bool worker_alive_ = false;
        gate_stats st_;
        // One slot per rate-limited log kind (warn_kind in the .cpp: 5 kinds).
        static constexpr int warn_kinds = 6;
        std::chrono::steady_clock::time_point last_warn_[warn_kinds];
        uint64_t suppressed_[warn_kinds] = { 0, 0, 0, 0, 0, 0 };
        bool warned_once_[warn_kinds] = { false, false, false, false, false, false };

        std::mutex log_m_;
        std::thread worker_;
};

// --admission-selftest (dispatched from server_main.cpp under
// CATA_SERVER_DB). Does not boot the engine. Reads DATABASE_URL (engine
// role), TICKET_SECRET (a TEST secret set by infra/engine-admission.sh) and
// the ADMTEST_* fixtures; refuses to run unless the database is cdda_test
// and the role is cdda_engine (not superuser). Prints
// "[admission-selftest] ..." lines and "RESULT: PASS|FAIL"; returns the exit
// code.
int run_admission_selftest();

} // namespace server_admission

#endif // CATA_SRC_SERVER_ADMISSION_H
