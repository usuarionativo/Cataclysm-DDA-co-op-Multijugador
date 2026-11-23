#pragma once
#ifndef CATA_SRC_SERVER_DB_H
#define CATA_SRC_SERVER_DB_H

// PostgreSQL connection of the dedicated server (libpq). Only compiled into
// cataclysm-server, and only with -DDB=ON (src/CMakeLists.txt); no engine
// header includes it. libpq types stay out of this header.
//
// Rules: only parameterized queries (PQexecParams); no globals; no exception
// escapes (bool/err or db_result); the connection string and the password are
// never logged nor returned inside an error message.
//
// THREADING AND BLOCKING RULE: a server_db is NOT thread-safe; use one
// instance per thread. Every call blocks: connect() and ensure_connected()
// up to connect_timeout_s per host, query()/ping() up to the server's
// statement_timeout plus the TCP keepalive window if the server goes silent
// (keepalives_idle_s + keepalives_interval_s * keepalives_count, ~11 s with
// these values). NEVER call them from the tick thread.

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct pg_conn; // = PGconn (libpq-fe.h: typedef struct pg_conn PGconn)

// Result of server_db::query(). Values come in text format; SQL NULL is an
// empty optional. On error `ok` is false, `sqlstate` holds the five-character
// SQLSTATE sent by the server (empty for client-side failures such as a lost
// connection) and `error` the primary message (no DSN, no password).
struct db_result {
    bool ok = false;
    std::string sqlstate;
    std::string error;
    // Constraint named by the server error (PG_DIAG_CONSTRAINT_NAME), e.g.
    // the unique index of a 23505; empty when the error names none.
    std::string constraint;
    std::vector<std::string> columns;
    std::vector<std::vector<std::optional<std::string>>> rows;
    // Row count reported by the command tag (PQcmdTuples): rows affected by
    // INSERT/UPDATE/DELETE/MERGE, or processed by SELECT/FETCH/MOVE/COPY;
    // 0 when the command reports none (e.g. DDL).
    long long affected = 0;

    // Text of row `r`, column `c`, or `fallback` when absent or NULL.
    std::string value( size_t r, size_t c, const std::string &fallback = std::string() ) const;
};

class server_db
{
    public:
        // Applied to every connection (they override the same keys of the
        // connection string; see fixed_connection_options()):
        // connect_timeout (seconds, per host), application_name,
        // options=-c statement_timeout=<ms>, client_encoding=UTF8 and TCP
        // keepalives (plus tcp_user_timeout=10000 on Linux).
        static constexpr int connect_timeout_s = 5;
        static constexpr int statement_timeout_ms = 5000;
        static constexpr int keepalives_idle_s = 5;
        static constexpr int keepalives_interval_s = 2;
        static constexpr int keepalives_count = 3;
        static constexpr const char *application_name = "cataclysm-server";
        // Default minimum time between two reconnection attempts.
        static constexpr std::chrono::milliseconds default_reconnect_interval{ 2000 };

        // Connects with `conninfo` (a postgresql:// URI or "key=value"
        // string). Blocks for at most connect_timeout_s per host. On failure
        // returns nullptr and fills `err` (without the connection string or
        // its password; an unparsable string gets a generic message).
        static std::unique_ptr<server_db> connect( const std::string &conninfo, std::string &err );

        ~server_db();
        server_db( const server_db & ) = delete;
        server_db &operator=( const server_db & ) = delete;

        // Round trip `select 1`. False (with err) if the server did not
        // answer exactly 1 or the connection is gone.
        bool ping( std::string &err );

        // Runs `sql` with PQexecParams. `params` are bound as $1..$n in text
        // format (nullopt = SQL NULL); never concatenate values into `sql`.
        // A single statement. Fails without a round trip when the connection
        // is known to be broken (use ensure_connected() first).
        db_result query( const std::string &sql,
                         const std::vector<std::optional<std::string>> &params = {} );

        // Cheap when the connection is up (no round trip). Otherwise tries
        // ONE reconnection (PQreset, same parameters and timeouts) unless the
        // previous attempt was less than reconnect_interval() ago, in which
        // case it fails at once ("throttled"), so a dead database is not
        // hammered every tick. Note: a dead server is only noticed once a
        // query fails (libpq status changes then).
        bool ensure_connected( std::string &err );

        // Whether libpq considers the connection usable (no round trip).
        bool connected() const;
        // Server process id of the current session (PQbackendPID), 0 if none.
        int backend_pid() const;
        // Successful reconnections made by ensure_connected().
        int reconnect_count() const;

        std::chrono::milliseconds reconnect_interval() const;
        void set_reconnect_interval( std::chrono::milliseconds interval );

        // libpq version as "MAJOR.MINOR" (PQlibVersion).
        static std::string libpq_version();

        // The keyword/value pairs connect() passes to libpq after the
        // connection string (no password among them).
        static std::vector<std::pair<std::string, std::string>> fixed_connection_options();
        // Value libpq actually uses for `key` on this connection (PQconninfo);
        // empty if unknown/unset. Never returns the password.
        std::string effective_option( const std::string &key ) const;

    private:
        server_db( pg_conn *conn, std::string secret );
        // Removes the password (if any) from a libpq message and keeps its
        // first line.
        std::string clean_error( const char *msg ) const;

        pg_conn *conn_ = nullptr;
        // Only used to scrub error messages; never printed.
        std::string secret_;
        std::chrono::milliseconds reconnect_interval_ = default_reconnect_interval;
        bool attempted_reconnect_ = false;
        std::chrono::steady_clock::time_point last_reconnect_attempt_;
        int reconnects_ = 0;
};

#endif // CATA_SRC_SERVER_DB_H
