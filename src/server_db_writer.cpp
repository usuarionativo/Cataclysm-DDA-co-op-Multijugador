#include "server_db_writer.h"
#include "server_characters.h"
#include "server_db.h"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <iterator>
#include <system_error>
#include <utility>

namespace
{

using steady = std::chrono::steady_clock;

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
    if( options.max_queue < 1 || options.max_events < 1 ||
        options.retry_min < std::chrono::milliseconds( 1 ) || options.retry_max < options.retry_min ||
        options.warn_interval < std::chrono::milliseconds( 0 ) ) {
        err = "opciones inválidas (max_queue >= 1, retry_min >= 1 ms, retry_max >= retry_min)";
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

db_writer::job db_writer::take_front_locked()
{
    const job_iter it = queue_.begin();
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

void db_writer::reinsert_failed_locked( job &&j )
{
    if( j.kind == job_kind::save ) {
        const auto l = last_char_job_.find( j.key );
        if( l != last_char_job_.end() && l->second->kind == job_kind::save &&
            pending_marks_.find( j.key ) == pending_marks_.end() ) {
            // A newer snapshot of the same character is already queued and no
            // death lies in between: the failed one is superseded.
            ++st_.coalesced;
            return;
        }
    } else if( j.kind == job_kind::clock ) {
        const auto c = clock_job_.find( j.key );
        if( c != clock_job_.end() ) {
            c->second->turn = std::max( c->second->turn, j.turn );
            ++st_.coalesced;
            return;
        }
    }
    if( queue_.size() >= opt_.max_queue ) {
        if( is_droppable( j.kind ) ) {
            // It is the oldest audit/clock: it goes first.
            ++st_.dropped_overflow;
            return;
        }
        make_room_locked( false );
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
    }
    events_.push_back( std::move( e ) );
}

std::chrono::milliseconds db_writer::backoff_locked() const
{
    std::chrono::milliseconds d = opt_.retry_min;
    for( int i = 1; i < consecutive_failures_ && d < opt_.retry_max; ++i ) {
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
                     std::to_string( st_.dropped_overflow ) + ", reintento en " +
                     std::to_string( backoff_locked().count() ) + " ms; último: SQLSTATE " +
                     state_text( o.sqlstate ) + " " + o.message );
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

void db_writer::emit( const std::vector<std::string> &lines ) const
{
    for( const std::string &l : lines ) {
        if( opt_.log ) {
            opt_.log( l );
        } else {
            std::fprintf( stderr, "[db-writer] %s\n", l.c_str() );
            std::fflush( stderr );
        }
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
        // Not needed any more (PQreset reuses libpq's own copy).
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
    return o;
}

void db_writer::run( std::string conninfo )
{
    std::unique_ptr<server_db> db;
    int last_pid = 0;
    std::vector<std::string> lines;
    steady::time_point next_attempt = steady::now();
    std::unique_lock<std::mutex> lk( m_ );
    try {
        // First connection right away, so the session exists (and is
        // labelled) before the first job; a failure is a transient one.
        {
            lk.unlock();
            outcome fail;
            const bool up = prepare_session( db, conninfo, last_pid, fail );
            lk.lock();
            st_.connected = up;
            st_.backend_pid = up ? db->backend_pid() : 0;
            if( !up ) {
                ++st_.retries;
                ++consecutive_failures_;
                ++failures_since_warn_;
                st_.last_error_class = "transient";
                st_.last_sqlstate = fail.sqlstate;
                next_attempt = steady::now() + backoff_locked();
                warn_transient_locked( lines, fail );
            }
        }
        while( true ) {
            if( !lines.empty() ) {
                lk.unlock();
                emit( lines );
                lines.clear();
                lk.lock();
            }
            // Wait for a job whose retry time has come, or for the stop.
            bool leave = false;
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
                if( have && now >= next_attempt ) {
                    break;
                }
                if( !have ) {
                    if( draining_ ) {
                        cv_.wait_until( lk, drain_deadline_ );
                    } else {
                        cv_.wait( lk );
                    }
                } else {
                    steady::time_point until = next_attempt;
                    if( draining_ && drain_deadline_ < until ) {
                        until = drain_deadline_;
                    }
                    cv_.wait_until( lk, until );
                }
            }
            if( leave ) {
                break;
            }

            job j = take_front_locked();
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
                    continue;
                }
                expected = cs->second.version;
                generation = cs->second.generation;
            }
            in_flight_ = true;
            lk.unlock();
            outcome o;
            if( prepare_session( db, conninfo, last_pid, o ) ) {
                o = execute( *db, j, expected );
            }
            lk.lock();
            in_flight_ = false;
            st_.connected = db && db->connected();
            st_.backend_pid = st_.connected ? db->backend_pid() : 0;

            const auto cs = is_char_job( j.kind ) ? chars_.find( j.key ) : chars_.end();
            const bool same_registration = cs != chars_.end() && cs->second.generation == generation;
            switch( o.kind ) {
                case outcome_kind::ok:
                    if( same_registration ) {
                        cs->second.version = o.new_version;
                        if( j.kind == job_kind::mark_dead ) {
                            cs->second.dead = true;
                        }
                    }
                    ++st_.completed;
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
                    db_event e;
                    e.kind = db_event_kind::permanent_failure;
                    e.job = job_name( j.kind );
                    e.character_id = is_char_job( j.kind ) ? j.key : std::string();
                    e.sqlstate = o.sqlstate;
                    e.message = o.message;
                    add_event_locked( std::move( e ) );
                    warn_permanent_locked( lines, j, o );
                    note_reachable_locked( lines );
                    next_attempt = steady::now();
                    break;
                }
                case outcome_kind::transient:
                    ++st_.retries;
                    ++consecutive_failures_;
                    ++failures_since_warn_;
                    st_.last_error_class = "transient";
                    st_.last_sqlstate = o.sqlstate;
                    reinsert_failed_locked( std::move( j ) );
                    next_attempt = steady::now() + backoff_locked();
                    warn_transient_locked( lines, o );
                    break;
            }
        }
    } catch( const std::exception &e ) {
        lines.push_back( std::string( "ERROR: el hilo del escritor terminó por una excepción: " ) + e.what() );
    } catch( ... ) {
        lines.push_back( "ERROR: el hilo del escritor terminó por una excepción desconocida" );
    }
    // Whatever is still queued was never written.
    st_.lost_on_stop += queue_.size();
    if( !queue_.empty() ) {
        lines.push_back( "AVISO: escritor parado con " + std::to_string( queue_.size() ) +
                         " trabajo(s) sin escribir (perdidos)" );
    }
    queue_.clear();
    droppable_.clear();
    last_char_job_.clear();
    pending_marks_.clear();
    clock_job_.clear();
    accepting_ = false;
    in_flight_ = false;
    st_.connected = false;
    st_.backend_pid = 0;
    lk.unlock();
    emit( lines );
    db.reset();
}
