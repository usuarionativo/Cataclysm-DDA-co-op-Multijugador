#include "server_db_writer.h"
#include "server_characters.h"
#include "server_db.h"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace
{

using steady = std::chrono::steady_clock;

constexpr size_t max_unknown_seen = 64;

bool valid_application_name( const std::string &s )
{
    if( s.empty() || s.size() > 63 ) {
        return false;
    }
    for( const char c : s ) {
        if( c < 0x20 || c > 0x7e ) {
            return false;
        }
    }
    return true;
}

std::string state_text( const std::string &sqlstate )
{
    return sqlstate.empty() ? std::string( "-" ) : sqlstate;
}

} // namespace

const char *db_event_kind_name( db_event_kind k )
{
    switch( k ) {
        case db_event_kind::conflict:
            return "conflict";
        case db_event_kind::permanent_failure:
            return "permanent_failure";
        case db_event_kind::recovered:
            return "recovered";
        case db_event_kind::skipped:
            return "skipped";
        case db_event_kind::stalled:
            return "stalled";
        case db_event_kind::worker_error:
            return "worker_error";
    }
    return "?";
}

const char *db_writer::job_name( job_kind k )
{
    switch( k ) {
        case job_kind::save:
            return "save";
        case job_kind::mark_dead:
            return "mark_dead";
        case job_kind::audit:
            return "audit";
        case job_kind::clock:
            return "clock";
    }
    return "?";
}

bool db_writer::is_char_job( job_kind k )
{
    return k == job_kind::save || k == job_kind::mark_dead;
}

bool db_writer::is_droppable( job_kind k )
{
    return k == job_kind::audit || k == job_kind::clock;
}

db_writer::~db_writer()
{
    if( worker_.joinable() ) {
        stop( false, 0 );
    }
}

bool db_writer::start( const std::string &conninfo, const db_writer_options &options,
                       std::string &err )
{
    err.clear();
    std::lock_guard<std::mutex> lk( m_ );
    if( started_ ) {
        err = "el escritor ya se arrancó";
        return false;
    }
    if( options.max_queue < 1 || options.max_events < 1 || options.stall_after < 1 ||
        options.retry_min < std::chrono::milliseconds( 1 ) || options.retry_max < options.retry_min ||
        options.warn_interval < std::chrono::milliseconds( 0 ) ) {
        err = "opciones inválidas (max_queue >= 1, max_events >= 1, stall_after >= 1, retry_min >= 1 ms, "
              "retry_max >= retry_min)";
        return false;
    }
    if( !valid_application_name( options.application_name ) ) {
        err = "application_name inválido (1-63 caracteres ASCII imprimibles)";
        return false;
    }
    opt_ = options;
    try {
        worker_ = std::thread( &db_writer::run, this, conninfo );
    } catch( const std::system_error &e ) {
        err = std::string( "no se pudo crear el hilo del escritor: " ) + e.what();
        return false;
    }
    started_ = true;
    accepting_ = true;
    return true;
}

void db_writer::register_character( const std::string &id, int version )
{
    std::lock_guard<std::mutex> lk( m_ );
    char_state &cs = chars_[id];
    cs.version = version;
    cs.generation = ++generation_counter_;
    cs.blocked = false;
    cs.dead = false;
    cs.death_requested = false;
}

bool db_writer::forget_character( const std::string &id )
{
    std::lock_guard<std::mutex> lk( m_ );
    if( chars_.find( id ) == chars_.end() || last_char_job_.find( id ) != last_char_job_.end() ||
        pending_marks_.find( id ) != pending_marks_.end() || ( in_flight_ && in_flight_key_ == id ) ) {
        return false;
    }
    chars_.erase( id );
    return true;
}

std::optional<int> db_writer::expected_version( const std::string &id ) const
{
    std::lock_guard<std::mutex> lk( m_ );
    const auto cs = chars_.find( id );
    if( cs == chars_.end() ) {
        return std::nullopt;
    }
    return cs->second.version;
}

bool db_writer::accepting_locked() const
{
    return started_ && accepting_;
}

void db_writer::push_back_locked( job &&j )
{
    const job_kind kind = j.kind;
    const std::string key = j.key;
    queue_.push_back( std::move( j ) );
    const job_iter it = std::prev( queue_.end() );
    if( is_char_job( kind ) ) {
        last_char_job_[key] = it;
        if( kind == job_kind::mark_dead ) {
            ++pending_marks_[key];
        }
    } else {
        droppable_.push_back( it );
        if( kind == job_kind::clock ) {
            clock_job_[key] = it;
        }
    }
}

db_writer::job_iter db_writer::pick_locked( clock_t_::time_point now, clock_t_::time_point &wake )
{
    wake = clock_t_::time_point::max();
    if( queue_.empty() ) {
        return queue_.end();
    }
    // Fast path: nothing has its own backoff at the head.
    if( queue_.front().not_before <= now ) {
        return queue_.begin();
    }
    // Characters whose earlier job is still waiting: their later jobs wait too.
    std::set<std::string> held;
    for( job_iter it = queue_.begin(); it != queue_.end(); ++it ) {
        const bool char_job = is_char_job( it->kind );
        if( char_job && held.count( it->key ) != 0 ) {
            continue;
        }
        if( it->not_before > now ) {
            wake = std::min( wake, it->not_before );
            if( char_job ) {
                held.insert( it->key );
            }
            continue;
        }
        return it;
    }
    return queue_.end();
}

db_writer::job db_writer::take_locked( job_iter it )
{
    job j = std::move( *it );
    if( is_char_job( j.kind ) ) {
        const auto l = last_char_job_.find( j.key );
        if( l != last_char_job_.end() && l->second == it ) {
            last_char_job_.erase( l );
        }
        if( j.kind == job_kind::mark_dead ) {
            const auto p = pending_marks_.find( j.key );
            if( p != pending_marks_.end() && --p->second <= 0 ) {
                pending_marks_.erase( p );
            }
        }
    } else {
        if( !droppable_.empty() && droppable_.front() == it ) {
            droppable_.pop_front();
        } else {
            const auto d = std::find( droppable_.begin(), droppable_.end(), it );
            if( d != droppable_.end() ) {
                droppable_.erase( d );
            }
        }
        if( j.kind == job_kind::clock ) {
            const auto c = clock_job_.find( j.key );
            if( c != clock_job_.end() && c->second == it ) {
                clock_job_.erase( c );
            }
        }
    }
    queue_.erase( it );
    return j;
}

bool db_writer::make_room_locked( bool incoming_droppable )
{
    if( queue_.size() < opt_.max_queue ) {
        return true;
    }
    if( !droppable_.empty() ) {
        const job_iter victim = droppable_.front();
        droppable_.pop_front();
        if( victim->kind == job_kind::clock ) {
            const auto c = clock_job_.find( victim->key );
            if( c != clock_job_.end() && c->second == victim ) {
                clock_job_.erase( c );
            }
        }
        queue_.erase( victim );
        ++st_.dropped_overflow;
        return true;
    }
    if( incoming_droppable ) {
        ++st_.dropped_overflow;
        return false;
    }
    // Saves and mark_dead are never dropped (bounded by the characters).
    return true;
}

void db_writer::reinsert_failed_locked( job &&j, bool to_back )
{
    if( j.kind == job_kind::save ) {
        const auto l = last_char_job_.find( j.key );
        if( l != last_char_job_.end() && l->second->kind == job_kind::save &&
            pending_marks_.find( j.key ) == pending_marks_.end() ) {
            // A newer snapshot of the same character is already queued and no
            // death lies in between: the failed one is superseded. Its data is
            // kept in case that failed attempt was applied (unknown outcome),
            // and its failure state carries over, so a character saved again
            // while its job is in flight still reaches (and stays in) the
            // stalled state instead of restarting from zero every time.
            job &newer = *l->second;
            newer.has_prior = true;
            newer.prior_data = std::move( j.data );
            newer.failed_transiently = true;
            newer.transient_streak = std::max( newer.transient_streak, j.transient_streak );
            newer.stall_reported = newer.stall_reported || j.stall_reported;
            newer.not_before = std::max( newer.not_before, j.not_before );
            ++st_.coalesced;
            return;
        }
    } else if( j.kind == job_kind::clock ) {
        const auto c = clock_job_.find( j.key );
        if( c != clock_job_.end() ) {
            job &newer = *c->second;
            newer.turn = std::max( newer.turn, j.turn );
            newer.transient_streak = std::max( newer.transient_streak, j.transient_streak );
            newer.stall_reported = newer.stall_reported || j.stall_reported;
            newer.not_before = std::max( newer.not_before, j.not_before );
            ++st_.coalesced;
            return;
        }
    }
    if( queue_.size() >= opt_.max_queue ) {
        if( is_droppable( j.kind ) ) {
            // An audit/clock that already failed is the oldest one: it goes.
            ++st_.dropped_overflow;
            return;
        }
        make_room_locked( false );
    }
    if( to_back ) {
        // Behind everything else; the later jobs of the same character move
        // with it, in their order.
        std::vector<job> later;
        if( is_char_job( j.kind ) ) {
            for( job_iter it = queue_.begin(); it != queue_.end(); ) {
                const job_iter cur = it++;
                if( is_char_job( cur->kind ) && cur->key == j.key ) {
                    later.push_back( take_locked( cur ) );
                }
            }
        }
        push_back_locked( std::move( j ) );
        for( job &l : later ) {
            push_back_locked( std::move( l ) );
        }
        return;
    }
    const job_kind kind = j.kind;
    const std::string key = j.key;
    queue_.push_front( std::move( j ) );
    const job_iter it = queue_.begin();
    if( is_char_job( kind ) ) {
        if( last_char_job_.find( key ) == last_char_job_.end() ) {
            last_char_job_[key] = it;
        }
        if( kind == job_kind::mark_dead ) {
            ++pending_marks_[key];
        }
    } else {
        droppable_.push_front( it );
        if( kind == job_kind::clock ) {
            clock_job_[key] = it;
        }
    }
}

bool db_writer::enqueue_save( const std::string &id, const std::string &data, int x, int y, int z,
                              int savegame_version )
{
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( !accepting_locked() ) {
            return false;
        }
        const auto cs = chars_.find( id );
        if( cs == chars_.end() || cs->second.blocked || cs->second.dead || cs->second.death_requested ) {
            ++st_.skipped;
            return false;
        }
        const auto l = last_char_job_.find( id );
        if( l != last_char_job_.end() && l->second->kind == job_kind::save ) {
            job &p = *l->second;
            if( p.failed_transiently && !p.has_prior ) {
                // That attempt may have been applied: remember its data.
                p.has_prior = true;
                p.prior_data = p.data;
            }
            p.data = data;
            p.x = x;
            p.y = y;
            p.z = z;
            p.savegame_version = savegame_version;
            ++st_.coalesced;
            return true;
        }
        make_room_locked( false );
        job j;
        j.kind = job_kind::save;
        j.key = id;
        j.data = data;
        j.x = x;
        j.y = y;
        j.z = z;
        j.savegame_version = savegame_version;
        push_back_locked( std::move( j ) );
    }
    cv_.notify_one();
    return true;
}

bool db_writer::enqueue_mark_dead( const std::string &id, const std::string &cause )
{
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( !accepting_locked() ) {
            return false;
        }
        const auto cs = chars_.find( id );
        if( cs == chars_.end() || cs->second.blocked || cs->second.dead || cs->second.death_requested ) {
            ++st_.skipped;
            return false;
        }
        cs->second.death_requested = true;
        make_room_locked( false );
        job j;
        j.kind = job_kind::mark_dead;
        j.key = id;
        j.data = cause;
        push_back_locked( std::move( j ) );
    }
    cv_.notify_one();
    return true;
}

bool db_writer::enqueue_audit( const std::string &world_id, const std::string &actor,
                               const std::string &event_type, const std::string &payload_json )
{
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( !accepting_locked() || !make_room_locked( true ) ) {
            return false;
        }
        job j;
        j.kind = job_kind::audit;
        j.key = world_id;
        j.actor = actor;
        j.event = event_type;
        j.data = payload_json;
        push_back_locked( std::move( j ) );
    }
    cv_.notify_one();
    return true;
}

bool db_writer::enqueue_clock( const std::string &world_id, int64_t turn )
{
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( !accepting_locked() ) {
            return false;
        }
        const auto c = clock_job_.find( world_id );
        if( c != clock_job_.end() ) {
            c->second->turn = std::max( c->second->turn, turn );
            ++st_.coalesced;
            return true;
        }
        if( !make_room_locked( true ) ) {
            return false;
        }
        job j;
        j.kind = job_kind::clock;
        j.key = world_id;
        j.turn = turn;
        push_back_locked( std::move( j ) );
    }
    cv_.notify_one();
    return true;
}

std::vector<db_event> db_writer::poll_events()
{
    std::lock_guard<std::mutex> lk( m_ );
    std::vector<db_event> out;
    out.swap( events_ );
    return out;
}

db_writer_stats db_writer::stats() const
{
    std::lock_guard<std::mutex> lk( m_ );
    db_writer_stats s = st_;
    s.queued = queue_.size();
    s.in_flight = in_flight_;
    return s;
}

std::vector<db_job_view> db_writer::pending() const
{
    std::lock_guard<std::mutex> lk( m_ );
    std::vector<db_job_view> out;
    out.reserve( queue_.size() );
    for( const job &j : queue_ ) {
        db_job_view v;
        v.job = job_name( j.kind );
        v.key = j.key;
        v.data = j.data;
        v.turn = j.turn;
        out.push_back( std::move( v ) );
    }
    return out;
}

db_writer_stop_result db_writer::stop( bool drain, int timeout_ms )
{
    const steady::time_point t0 = steady::now();
    db_writer_stop_result res;
    {
        std::lock_guard<std::mutex> lk( m_ );
        if( !worker_.joinable() ) {
            res.lost = st_.lost_on_stop;
            return res;
        }
        accepting_ = false;
        if( drain && !stop_now_ ) {
            draining_ = true;
            drain_deadline_ = t0 + std::chrono::milliseconds( std::max( 0, timeout_ms ) );
        } else {
            stop_now_ = true;
        }
    }
    cv_.notify_all();
    worker_.join();
    std::lock_guard<std::mutex> lk( m_ );
    res.lost = st_.lost_on_stop;
    res.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>( steady::now() - t0 ).count();
    return res;
}

void db_writer::add_event_locked( db_event &&e )
{
    if( events_.size() >= opt_.max_events ) {
        events_.erase( events_.begin() );
        ++st_.events_dropped;
    }
    events_.push_back( std::move( e ) );
}

std::chrono::milliseconds db_writer::backoff_for( int failures ) const
{
    std::chrono::milliseconds d = opt_.retry_min;
    for( int i = 1; i < failures && d < opt_.retry_max; ++i ) {
        d *= 2;
    }
    return std::min( d, opt_.retry_max );
}

void db_writer::warn_transient_locked( std::vector<std::string> &lines, const outcome &o )
{
    const steady::time_point now = steady::now();
    if( warned_once_ && now - last_warn_ < opt_.warn_interval ) {
        return;
    }
    lines.push_back( "AVISO: base de datos no disponible: " + std::to_string( failures_since_warn_ ) +
                     " fallo(s) transitorio(s) desde el último aviso (total " + std::to_string( st_.retries ) +
                     "), cola=" + std::to_string( queue_.size() ) + ", descartados=" +
                     std::to_string( st_.dropped_overflow ) + ", atascados=" + std::to_string( st_.stalled ) +
                     ", reintento en " + std::to_string( backoff_for( consecutive_failures_ ).count() ) +
                     " ms; último: SQLSTATE " + state_text( o.sqlstate ) + " " + o.message );
    warned_once_ = true;
    last_warn_ = now;
    failures_since_warn_ = 0;
    ++st_.warnings_logged;
}

void db_writer::warn_permanent_locked( std::vector<std::string> &lines, const job &j,
                                       const outcome &o )
{
    const steady::time_point now = steady::now();
    if( warned_perm_once_ && now - last_perm_warn_ < opt_.warn_interval ) {
        return;
    }
    lines.push_back( std::string( "ERROR: " ) + std::to_string( permanent_since_warn_ ) +
                     " trabajo(s) descartado(s) por error permanente desde el último aviso (total " +
                     std::to_string( st_.permanent_failures ) + "); último: " + job_name( j.kind ) +
                     ( j.key.empty() ? std::string() : " " + j.key ) + " SQLSTATE " + state_text( o.sqlstate ) +
                     ( o.unknown_class ? " (CLASE DE SQLSTATE DESCONOCIDA: tratada como permanente)" : "" ) +
                     " " + o.message );
    warned_perm_once_ = true;
    last_perm_warn_ = now;
    permanent_since_warn_ = 0;
    ++st_.warnings_logged;
}

void db_writer::note_unknown_locked( std::vector<std::string> &lines, const job &j, const outcome &o )
{
    if( !o.unknown_class || unknown_seen_.size() >= max_unknown_seen ||
        !unknown_seen_.insert( o.sqlstate ).second ) {
        return;
    }
    // Unthrottled, once per new SQLSTATE: it may need a classification rule.
    lines.push_back( "ERROR: SQLSTATE DESCONOCIDO " + state_text( o.sqlstate ) + " en " + job_name( j.kind ) +
                     ": tratado como permanente (trabajo descartado); revisar la tabla de classify. " + o.message );
    ++st_.warnings_logged;
}

void db_writer::note_reachable_locked( std::vector<std::string> &lines )
{
    if( consecutive_failures_ > 0 ) {
        db_event e;
        e.kind = db_event_kind::recovered;
        e.message = "base de datos recuperada tras " + std::to_string( consecutive_failures_ ) +
                    " fallo(s) transitorio(s)";
        lines.push_back( e.message + " (cola=" + std::to_string( queue_.size() ) + ")" );
        add_event_locked( std::move( e ) );
    }
    consecutive_failures_ = 0;
}

std::string db_writer::emit( const std::vector<std::string> &lines, int &failures ) const
{
    failures = 0;
    std::string last;
    for( const std::string &l : lines ) {
        try {
            if( opt_.log ) {
                opt_.log( l );
            } else {
                std::fprintf( stderr, "[db-writer] %s\n", l.c_str() );
                std::fflush( stderr );
            }
        } catch( const std::exception &e ) {
            ++failures;
            last = e.what();
        } catch( ... ) {
            ++failures;
            last = "excepción desconocida";
        }
    }
    return last;
}

void db_writer::flush_lines( std::unique_lock<std::mutex> &lk, std::vector<std::string> &lines )
{
    if( lines.empty() ) {
        return;
    }
    std::vector<std::string> out;
    out.swap( lines );
    lk.unlock();
    int failures = 0;
    const std::string what = emit( out, failures );
    lk.lock();
    if( failures > 0 ) {
        st_.worker_errors += static_cast<uint64_t>( failures );
        db_event e;
        e.kind = db_event_kind::worker_error;
        e.message = "el callback de log lanzó " + std::to_string( failures ) + " excepción(es): " + what +
                    " (el escritor sigue)";
        add_event_locked( std::move( e ) );
    }
}

bool db_writer::prepare_session( std::unique_ptr<server_db> &db, std::string &conninfo,
                                 int &last_pid, outcome &fail )
{
    std::string err;
    if( !db ) {
        db = server_db::connect( conninfo, err );
        if( !db ) {
            fail = outcome();
            fail.kind = outcome_kind::transient;
            fail.message = err;
            return false;
        }
        db->set_reconnect_interval( opt_.retry_min );
        // Not needed any more (server_db keeps its own copy to reconnect).
        // Best effort: other copies (the caller's, server_db's, libpq's) are
        // out of reach.
        std::fill( conninfo.begin(), conninfo.end(), '\0' );
        conninfo.clear();
        conninfo.shrink_to_fit();
    } else if( !db->ensure_connected( err ) ) {
        // Includes "reconnect deferred": transient, the backoff sleeps.
        fail = outcome();
        fail.kind = outcome_kind::transient;
        fail.message = err;
        return false;
    }
    const int pid = db->backend_pid();
    if( pid != last_pid ) {
        const db_result r = db->query( "select set_config('application_name', $1, false)",
        { opt_.application_name } );
        if( !r.ok && server_characters::classify( r ) == server_characters::error_class::transient ) {
            fail = outcome();
            fail.kind = outcome_kind::transient;
            fail.sqlstate = r.sqlstate;
            fail.message = r.error;
            return false;
        }
        // A permanent failure here only loses the label, never a job.
        last_pid = pid;
    }
    return true;
}

db_writer::outcome db_writer::execute( server_db &db, const job &j, int expected_version )
{
    using namespace server_characters;
    repo_result r;
    int nv = expected_version;
    bool applied = false;
    switch( j.kind ) {
        case job_kind::save:
            r = save_character( db, j.key, expected_version, j.data, j.x, j.y, j.z, j.savegame_version, nv );
            break;
        case job_kind::mark_dead:
            r = mark_dead( db, j.key, expected_version, j.data, nv );
            break;
        case job_kind::audit:
            r = append_audit( db, j.key, j.actor, j.event, j.data );
            break;
        case job_kind::clock:
            r = update_clock( db, j.key, j.turn, applied );
            break;
    }
    outcome o;
    // Unknown outcome: an earlier attempt failed transiently and now the
    // version does not match. Was that attempt applied (row at expected+1
    // with its data, or dead)?
    if( r.status == repo_status::conflict && j.kind == job_kind::mark_dead && j.failed_transiently ) {
        bool done = false;
        const repo_result c = death_was_applied( db, j.key, expected_version, done );
        if( !c.ok() ) {
            r = c;                  // could not tell: retry or report as it says
        } else if( done ) {
            o.kind = outcome_kind::ok;
            o.auto_resolved = true;
            o.new_version = expected_version + 1;
            return o;
        }
    } else if( r.status == repo_status::conflict && j.kind == job_kind::save &&
               ( j.failed_transiently || j.has_prior ) ) {
        bool done = false;
        repo_result c;
        c.status = repo_status::ok;
        if( j.failed_transiently ) {
            c = save_was_applied( db, j.key, expected_version, j.data, done );
            if( c.ok() && done ) {
                o.kind = outcome_kind::ok;
                o.auto_resolved = true;
                o.new_version = expected_version + 1;
                return o;
            }
        }
        if( c.ok() && j.has_prior ) {
            c = save_was_applied( db, j.key, expected_version, j.prior_data, done );
            if( c.ok() && done ) {
                // The superseded attempt was applied: write this newer
                // snapshot on top of it.
                o.auto_resolved = true;
                c = save_character( db, j.key, expected_version + 1, j.data, j.x, j.y, j.z,
                                    j.savegame_version, nv );
            }
        }
        if( !c.ok() || o.auto_resolved ) {
            r = c;
        }
    }
    o.sqlstate = r.sqlstate;
    o.message = r.error;
    o.unknown_class = r.unknown_class;
    o.new_version = nv;
    switch( r.status ) {
        case repo_status::ok:
            o.kind = outcome_kind::ok;
            break;
        case repo_status::conflict:
            o.kind = outcome_kind::conflict;
            break;
        case repo_status::transient_error:
            o.kind = outcome_kind::transient;
            break;
        case repo_status::not_found:
        case repo_status::permanent_error:
            o.kind = outcome_kind::permanent;
            break;
    }
    o.auto_resolved = o.auto_resolved && o.kind == outcome_kind::ok;
    return o;
}

void db_writer::run( std::string conninfo )
{
    std::unique_ptr<server_db> db;
    int last_pid = 0;
    std::vector<std::string> lines;
    steady::time_point next_attempt = steady::now();
    // A job has left the queue and is not finished (written, re-queued or
    // reported): if an exception escapes now, it is lost.
    bool holding_job = false;
    std::unique_lock<std::mutex> lk( m_ );
    // Safety net for an exception that escapes the loop (with the lock held,
    // e.g. out of memory in the queue): the writer STOPS cleanly with an
    // event. Nothing in here may let an exception out of the thread.
    const auto stopped_by = [&]( const char *what ) {
        try {
            if( !lk.owns_lock() ) {
                lk.lock();
            }
            accepting_ = false;
            in_flight_ = false;
            ++st_.worker_errors;
            if( holding_job ) {
                holding_job = false;
                ++st_.lost_worker_error;
            }
            db_event ev;
            ev.kind = db_event_kind::worker_error;
            ev.message = std::string( "el hilo del escritor se detiene por una excepción: " ) +
                         ( what != nullptr ? what : "desconocida" );
            lines.push_back( "ERROR: " + ev.message );
            add_event_locked( std::move( ev ) );
        } catch( ... ) {
            // Last resort: nothing else can be done safely.
        }
    };
    try {
        // First connection right away, so the session exists (and is
        // labelled) before the first job; a failure is a transient one.
        {
            lk.unlock();
            outcome fail;
            bool up = false;
            try {
                up = prepare_session( db, conninfo, last_pid, fail );
            } catch( const std::exception &e ) {
                fail = outcome();
                fail.kind = outcome_kind::transient;
                fail.message = std::string( "excepción al conectar: " ) + e.what();
            } catch( ... ) {
                fail = outcome();
                fail.kind = outcome_kind::transient;
                fail.message = "excepción desconocida al conectar";
            }
            lk.lock();
            st_.connected = up;
            st_.backend_pid = up ? db->backend_pid() : 0;
            if( !up ) {
                ++st_.retries;
                ++consecutive_failures_;
                ++failures_since_warn_;
                st_.last_error_class = "transient";
                st_.last_sqlstate = fail.sqlstate;
                next_attempt = steady::now() + backoff_for( consecutive_failures_ );
                warn_transient_locked( lines, fail );
            }
        }
        while( true ) {
            holding_job = false;
            flush_lines( lk, lines );
            // Wait for a runnable job (global backoff while the database is
            // unreachable, per-job backoff of stalled jobs) or for the stop.
            bool leave = false;
            job_iter picked = queue_.end();
            while( true ) {
                if( stop_now_ ) {
                    leave = true;
                    break;
                }
                const steady::time_point now = steady::now();
                const bool have = !queue_.empty();
                if( draining_ && ( !have || now >= drain_deadline_ ) ) {
                    leave = true;
                    break;
                }
                steady::time_point until = next_attempt;
                if( have && now >= next_attempt ) {
                    steady::time_point wake;
                    picked = pick_locked( now, wake );
                    if( picked != queue_.end() ) {
                        break;
                    }
                    until = wake;
                }
                if( !have ) {
                    if( draining_ ) {
                        cv_.wait_until( lk, drain_deadline_ );
                    } else {
                        cv_.wait( lk );
                    }
                } else {
                    if( draining_ && drain_deadline_ < until ) {
                        until = drain_deadline_;
                    }
                    cv_.wait_until( lk, until );
                }
            }
            if( leave ) {
                break;
            }

            job j = take_locked( picked );
            holding_job = true;
            int expected = 0;
            uint64_t generation = 0;
            if( is_char_job( j.kind ) ) {
                const auto cs = chars_.find( j.key );
                if( cs == chars_.end() ) {
                    ++st_.permanent_failures;
                    db_event e;
                    e.kind = db_event_kind::permanent_failure;
                    e.job = job_name( j.kind );
                    e.character_id = j.key;
                    e.message = "personaje no registrado en el escritor";
                    add_event_locked( std::move( e ) );
                    continue;
                }
                if( cs->second.blocked || cs->second.dead ) {
                    ++st_.skipped;
                    db_event e;
                    e.kind = db_event_kind::skipped;
                    e.job = job_name( j.kind );
                    e.character_id = j.key;
                    e.message = cs->second.dead ? "personaje ya muerto: trabajo descartado" :
                                "personaje bloqueado tras un conflicto: releer la fila, registrar y reencolar";
                    if( j.kind == job_kind::mark_dead && cs->second.blocked ) {
                        // The death was not written: let the tick enqueue it again.
                        cs->second.death_requested = false;
                    }
                    add_event_locked( std::move( e ) );
                    continue;
                }
                expected = cs->second.version;
                generation = cs->second.generation;
            }
            in_flight_ = true;
            in_flight_key_ = is_char_job( j.kind ) ? j.key : std::string();
            lk.unlock();

            // Everything with the lock released is guarded: an exception here
            // drops this job (worker_error event) and the writer goes on.
            outcome o;
            bool threw = false;
            std::string what;
            try {
                const db_writer_fault fault = opt_.fault_injector ?
                                              opt_.fault_injector( job_name( j.kind ), j.key ) : db_writer_fault::none;
                if( fault == db_writer_fault::throw_exception ) {
                    throw std::runtime_error( "excepción inyectada (prueba)" );
                }
                if( prepare_session( db, conninfo, last_pid, o ) ) {
                    if( fault == db_writer_fault::transient_before ) {
                        o = outcome();
                        o.kind = outcome_kind::transient;
                        o.sqlstate = "57014";
                        o.message = "fallo transitorio inyectado (prueba)";
                    } else {
                        o = execute( *db, j, expected );
                        if( fault == db_writer_fault::transient_after && o.kind == outcome_kind::ok ) {
                            o = outcome();
                            o.kind = outcome_kind::transient;
                            o.message = "conexión perdida inyectada tras aplicar (prueba)";
                        }
                    }
                }
            } catch( const std::exception &e ) {
                threw = true;
                what = e.what();
            } catch( ... ) {
                threw = true;
                what = "excepción desconocida";
            }
            lk.lock();
            in_flight_ = false;
            in_flight_key_.clear();
            st_.connected = db && db->connected();
            st_.backend_pid = st_.connected ? db->backend_pid() : 0;

            const auto cs = is_char_job( j.kind ) ? chars_.find( j.key ) : chars_.end();
            const bool same_registration = cs != chars_.end() && cs->second.generation == generation;
            if( threw ) {
                ++st_.worker_errors;
                ++st_.lost_worker_error;
                holding_job = false;
                if( same_registration && j.kind == job_kind::mark_dead ) {
                    cs->second.death_requested = false;
                }
                db_event e;
                e.kind = db_event_kind::worker_error;
                e.job = job_name( j.kind );
                e.character_id = is_char_job( j.kind ) ? j.key : std::string();
                e.message = "excepción en el hilo del escritor: " + what + " (trabajo descartado; el escritor sigue)";
                lines.push_back( "ERROR: " + e.message + " [" + e.job + "]" );
                add_event_locked( std::move( e ) );
                next_attempt = steady::now();
                continue;
            }
            switch( o.kind ) {
                case outcome_kind::ok:
                    if( same_registration ) {
                        cs->second.version = o.new_version;
                        if( j.kind == job_kind::mark_dead ) {
                            cs->second.dead = true;
                        }
                    }
                    ++st_.completed;
                    if( o.auto_resolved ) {
                        ++st_.auto_resolved;
                    }
                    note_reachable_locked( lines );
                    next_attempt = steady::now();
                    break;
                case outcome_kind::conflict: {
                    if( same_registration ) {
                        cs->second.blocked = true;
                    }
                    ++st_.conflicts;
                    st_.last_error_class = "conflict";
                    st_.last_sqlstate.clear();
                    db_event e;
                    e.kind = db_event_kind::conflict;
                    e.job = job_name( j.kind );
                    e.character_id = j.key;
                    e.message = o.message;
                    add_event_locked( std::move( e ) );
                    note_reachable_locked( lines );
                    next_attempt = steady::now();
                    break;
                }
                case outcome_kind::permanent: {
                    ++st_.permanent_failures;
                    ++permanent_since_warn_;
                    st_.last_error_class = "permanent";
                    st_.last_sqlstate = o.sqlstate;
                    if( same_registration && j.kind == job_kind::mark_dead ) {
                        // Not dead in the database: the tick may enqueue it again.
                        cs->second.death_requested = false;
                    }
                    db_event e;
                    e.kind = db_event_kind::permanent_failure;
                    e.job = job_name( j.kind );
                    e.character_id = is_char_job( j.kind ) ? j.key : std::string();
                    e.sqlstate = o.sqlstate;
                    e.message = o.message;
                    add_event_locked( std::move( e ) );
                    note_unknown_locked( lines, j, o );
                    warn_permanent_locked( lines, j, o );
                    note_reachable_locked( lines );
                    next_attempt = steady::now();
                    break;
                }
                case outcome_kind::transient: {
                    ++st_.retries;
                    ++failures_since_warn_;
                    st_.last_error_class = "transient";
                    st_.last_sqlstate = o.sqlstate;
                    j.failed_transiently = true;
                    const steady::time_point now = steady::now();
                    if( o.sqlstate.empty() ) {
                        // No connection: nothing else can progress either.
                        j.transient_streak = 0;
                        ++consecutive_failures_;
                        next_attempt = now + backoff_for( consecutive_failures_ );
                        reinsert_failed_locked( std::move( j ), false );
                    } else if( ++j.transient_streak >= opt_.stall_after ) {
                        // The server answers but this job keeps failing: let
                        // the others go on; it retries behind them.
                        if( !j.stall_reported ) {
                            j.stall_reported = true;
                            ++st_.stalled;
                            // Those failures were this job's own: the others
                            // succeeding from now on is not a "recovery".
                            consecutive_failures_ = 0;
                            db_event e;
                            e.kind = db_event_kind::stalled;
                            e.job = job_name( j.kind );
                            e.character_id = is_char_job( j.kind ) ? j.key : std::string();
                            e.sqlstate = o.sqlstate;
                            e.message = "trabajo atascado tras " + std::to_string( j.transient_streak ) +
                                        " fallos transitorios seguidos; se reintenta detrás de los demás: " + o.message;
                            lines.push_back( "AVISO: " + e.message + " [" + e.job + " " + j.key + "]" );
                            add_event_locked( std::move( e ) );
                        }
                        j.not_before = now + backoff_for( j.transient_streak - opt_.stall_after + 1 );
                        next_attempt = now;
                        reinsert_failed_locked( std::move( j ), true );
                    } else {
                        ++consecutive_failures_;
                        next_attempt = now + backoff_for( consecutive_failures_ );
                        reinsert_failed_locked( std::move( j ), false );
                    }
                    warn_transient_locked( lines, o );
                    break;
                }
            }
        }
    } catch( const std::exception &e ) {
        stopped_by( e.what() );
    } catch( ... ) {
        stopped_by( nullptr );
    }
    // Epilogue: whatever is still queued was never written. Guarded as a
    // last resort (allocation or locking can still fail here).
    try {
        if( !lk.owns_lock() ) {
            lk.lock();
        }
        accepting_ = false;
        in_flight_ = false;
        st_.connected = false;
        st_.backend_pid = 0;
        const size_t left = queue_.size();
        st_.lost_on_stop += left;
        queue_.clear();
        droppable_.clear();
        last_char_job_.clear();
        pending_marks_.clear();
        clock_job_.clear();
        in_flight_key_.clear();
        if( left > 0 ) {
            lines.push_back( "AVISO: escritor parado con " + std::to_string( left ) +
                             " trabajo(s) sin escribir (perdidos)" );
        }
        lk.unlock();
        int failures = 0;
        emit( lines, failures );    // never throws
    } catch( ... ) {
        // Last resort: never let an exception out of the worker thread.
    }
    db.reset();
}
