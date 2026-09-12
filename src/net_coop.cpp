#include "net_coop.h"
#include "net_client.h"
#include "avatar.h"
#include "game.h"
#include "map.h"
#include "coordinates.h"
#include "color.h"
#include "cursesdef.h"
#include "output.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

// How many game turns between position broadcasts (10 = ~1 second at default speed)
static constexpr uint32_t SYNC_INTERVAL = 10;

CoopSession::CoopSession() = default;
CoopSession::~CoopSession() {
    shutdown();
}

CoopSession &CoopSession::instance() {
    static CoopSession inst;
    return inst;
}

void CoopSession::configure( const std::string &host, uint16_t port,
                              const std::string &player_name ) {
    host_        = host;
    port_        = port;
    player_name_ = player_name;
    printf( "[coop] Configured — server=%s:%u  name=%s\n",
            host.c_str(), port, player_name.c_str() );
}

void CoopSession::tick() {
    if( host_.empty() ) {
        return;
    }

    if( !active_ && !connect_tried_ ) {
        try_connect();
    }

    if( !active_ ) {
        return;
    }

    // Poll incoming messages
    client_->poll( 0 );

    // Send local player state every SYNC_INTERVAL turns
    ++tick_count_;
    if( tick_count_ % SYNC_INTERVAL == 0 ) {
        send_local_state();
    }
}

void CoopSession::try_connect() {
    connect_tried_ = true;
    client_ = new NetClient();

    client_->on_connect( [this]( uint32_t player_id ) {
        printf( "[coop] Connected to server — player_id=%u\n", player_id );
        active_ = true;
        register_draw_callback();
    } );

    client_->on_disconnect( [this]() {
        printf( "[coop] Disconnected from server\n" );
        active_ = false;
    } );

    client_->on_message( [this]( const uint8_t *data, size_t len ) {
        on_message( data, len );
    } );

    if( !client_->connect( host_, port_, player_name_ ) ) {
        fprintf( stderr, "[coop] Could not connect to %s:%u\n", host_.c_str(), port_ );
        delete client_;
        client_ = nullptr;
        return;
    }

    // on_connect fires synchronously inside connect() on success
    // active_ is set there via the callback
}

void CoopSession::send_local_state() {
    if( !client_ || !client_->is_connected() ) {
        return;
    }

    const avatar &u = get_avatar();
    const tripoint_abs_ms abs_pos = u.pos_abs();

    NetPlayerState st{};
    st.header.type      = NetMsgType::PLAYER_STATE;
    st.header.sequence  = tick_count_;
    st.player_id        = client_->player_id();
    st.abs_x            = abs_pos.x();
    st.abs_y            = abs_pos.y();
    st.abs_z            = abs_pos.z();
    st.hp               = u.get_hp();
    st.hp_max           = u.get_hp_max();
    st.is_alive         = u.is_dead_state() ? 0 : 1;
    std::strncpy( st.player_name, player_name_.c_str(), 31 );

    // Send unreliably — position is continuously refreshed, drops are fine
    client_->send_raw_public( &st, sizeof( st ), false );
}

void CoopSession::on_message( const uint8_t *data, size_t len ) {
    if( len < sizeof( NetHeader ) ) {
        return;
    }
    const auto *hdr = reinterpret_cast<const NetHeader *>( data );

    if( hdr->type == NetMsgType::PLAYER_STATE && len >= sizeof( NetPlayerState ) ) {
        const auto *ps = reinterpret_cast<const NetPlayerState *>( data );

        auto it = std::find_if( remote_players_.begin(), remote_players_.end(),
        [ps]( const CoopRemotePlayer &r ) { return r.id == ps->player_id; } );

        if( it == remote_players_.end() ) {
            remote_players_.emplace_back();
            it = remote_players_.end() - 1;
            it->id = ps->player_id;
            printf( "[coop] New remote player %u '%.32s'\n", ps->player_id, ps->player_name );
        }

        it->abs_x  = ps->abs_x;
        it->abs_y  = ps->abs_y;
        it->abs_z  = ps->abs_z;
        it->hp     = ps->hp;
        it->hp_max = ps->hp_max;
        it->alive  = ps->is_alive != 0;
        std::memcpy( it->name, ps->player_name, 32 );
    }
}

void CoopSession::register_draw_callback() {
    if( !g || draw_cb_handle_ ) {
        return;
    }

    auto cb = make_shared_fast<game::draw_callback_t>( [this]() {
        if( remote_players_.empty() ) {
            return;
        }

        const map   &here   = get_map();
        const avatar &u     = get_avatar();
        const tripoint_bub_ms center = u.pos_bub( here ) + u.view_offset;

        for( const CoopRemotePlayer &rp : remote_players_ ) {
            if( !rp.alive ) {
                continue;
            }
            const tripoint_abs_ms abs_pos( rp.abs_x, rp.abs_y, rp.abs_z );
            const tripoint_bub_ms bub = here.get_bub( abs_pos );
            if( bub.z() != center.z() ) {
                continue;
            }
            const int mx = POSX + ( bub.x() - center.x() );
            const int my = POSY + ( bub.y() - center.y() );
            if( is_valid_in_w_terrain( point_rel_ms( mx, my ) ) ) {
                mvwputch( g->w_terrain, point( mx, my ), c_cyan, '@' );
            }
        }
    } );

    g->add_draw_callback( cb );
    // Store raw pointer to prevent the shared_ptr from being destroyed
    // CoopSession owns the lifetime; the game holds a weak_ptr
    draw_cb_handle_ = new shared_ptr_fast<game::draw_callback_t>( std::move( cb ) );
}

void CoopSession::shutdown() {
    active_ = false;
    if( draw_cb_handle_ ) {
        delete static_cast<shared_ptr_fast<game::draw_callback_t> *>( draw_cb_handle_ );
        draw_cb_handle_ = nullptr;
    }
    if( client_ ) {
        client_->disconnect();
        delete client_;
        client_ = nullptr;
    }
}
