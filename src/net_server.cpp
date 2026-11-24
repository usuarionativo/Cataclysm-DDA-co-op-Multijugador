#include "net_server.h"
#include "net_protocol_ticket.h"
#include <enet/enet.h>
#include <algorithm>
#include <cstdio>

static bool enet_init_once() {
    static bool done = false;
    if( !done ) {
        done = ( enet_initialize() == 0 );
        if( !done ) {
            fprintf( stderr, "[server] ENet init failed\n" );
        }
    }
    return done;
}

NetServer::NetServer() = default;

NetServer::~NetServer() {
    stop();
}

bool NetServer::start( uint16_t port, int max_clients, const char *bind_ip ) {
    if( !enet_init_once() ) {
        return false;
    }

    ENetAddress addr;
    addr.host = ENET_HOST_ANY;
    addr.port = port;
    if( bind_ip != nullptr && enet_address_set_host_ip( &addr, bind_ip ) != 0 ) {
        fprintf( stderr, "[server] Invalid bind address %s\n", bind_ip );
        return false;
    }

    // peer_reserve_ is 0 unless set_peer_reserve() was called (ticket mode).
    host_ = enet_host_create( &addr, static_cast<size_t>( max_clients ) +
                              static_cast<size_t>( peer_reserve_ ),
                               NET_CHANNEL_COUNT, 0, 0 );
    if( !host_ ) {
        fprintf( stderr, "[server] Failed to bind port %u\n", port );
        return false;
    }

    printf( "[server] Listening on port %u  (max %d players)\n", port, max_clients );
    return true;
}

void NetServer::stop() {
    if( !host_ ) {
        return;
    }
    for( auto &c : clients_ ) {
        if( c.peer ) {
            enet_peer_disconnect_now( c.peer, 0 );
        }
    }
    clients_.clear();
    enet_host_destroy( host_ );
    host_ = nullptr;
    printf( "[server] Stopped\n" );
}

void NetServer::poll( uint32_t timeout_ms ) {
    if( !host_ ) {
        return;
    }
    ENetEvent ev;
    while( enet_host_service( host_, &ev, timeout_ms ) > 0 ) {
        handle_event( ev );
        timeout_ms = 0;
    }
}

void NetServer::handle_event( const ENetEvent &ev ) {
    switch( ev.type ) {

        case ENET_EVENT_TYPE_CONNECT: {
            NetClientInfo info;
            info.id   = next_id();
            info.peer = ev.peer;
            char buf[64] = {};
            enet_address_get_host_ip( &ev.peer->address, buf, sizeof( buf ) );
            info.address = buf;
            ev.peer->data = reinterpret_cast<void *>( static_cast<uintptr_t>( info.id ) );
            clients_.push_back( info );
            printf( "[server] Client %u connected from %s\n", info.id, info.address.c_str() );
            if( on_connect_ ) {
                on_connect_( info );
            }
            break;
        }

        case ENET_EVENT_TYPE_RECEIVE: {
            auto cid = static_cast<uint32_t>( reinterpret_cast<uintptr_t>( ev.peer->data ) );

            if( ticket_mode_ ) {
                // Ticket mode has its own path; the legacy one below is
                // unchanged and only runs with ticket mode OFF (the default).
                handle_receive_ticket_mode( cid, ev.packet->data, ev.packet->dataLength );
                enet_packet_destroy( ev.packet );
                break;
            }

            if( on_message_ ) {
                on_message_( cid, ev.packet->data, ev.packet->dataLength );
            }

            if( ev.packet->dataLength >= sizeof( NetHeader ) ) {
                const auto *hdr = reinterpret_cast<const NetHeader *>( ev.packet->data );

                if( hdr->type == NetMsgType::HANDSHAKE &&
                    ev.packet->dataLength >= sizeof( NetHandshake ) ) {

                    const auto *hs = reinterpret_cast<const NetHandshake *>( ev.packet->data );
                    auto it = std::find_if( clients_.begin(), clients_.end(),
                    [cid]( const NetClientInfo &c ) { return c.id == cid; } );
                    if( it != clients_.end() ) {
                        std::memcpy( it->player_name, hs->player_name, 32 );
                        it->authenticated = true;
                    }

                    NetHandshakeAck ack{};
                    ack.header.type    = NetMsgType::HANDSHAKE_ACK;
                    ack.header.sequence = hdr->sequence;
                    ack.accepted       = 1;
                    ack.player_id      = cid;
                    send_to( cid, &ack, sizeof( ack ), true );
                    printf( "[server] Client %u authenticated as '%.32s'\n",
                            cid, hs->player_name );

                } else if( hdr->type == NetMsgType::PING &&
                           ev.packet->dataLength >= sizeof( NetPing ) ) {

                    const auto *ping = reinterpret_cast<const NetPing *>( ev.packet->data );
                    NetPong pong{};
                    pong.header.type     = NetMsgType::PONG;
                    pong.header.sequence = ping->header.sequence;
                    pong.timestamp_ms    = ping->timestamp_ms;
                    pong.server_tick     = 0;
                    send_to( cid, &pong, sizeof( pong ), false );
                }
            }

            enet_packet_destroy( ev.packet );
            break;
        }

        case ENET_EVENT_TYPE_DISCONNECT: {
            auto cid = static_cast<uint32_t>( reinterpret_cast<uintptr_t>( ev.peer->data ) );
            clients_.erase( std::remove_if( clients_.begin(), clients_.end(),
            [cid]( const NetClientInfo &c ) { return c.id == cid; } ), clients_.end() );
            printf( "[server] Client %u disconnected\n", cid );
            if( on_disconnect_ ) {
                on_disconnect_( cid );
            }
            ev.peer->data = nullptr;
            break;
        }

        default:
            break;
    }
}

void NetServer::broadcast( const void *data, size_t len, bool reliable ) {
    if( !host_ ) {
        return;
    }
    uint32_t flags = reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
    ENetPacket *pkt = enet_packet_create( data, len, flags );
    uint8_t ch = reliable ? NET_CHANNEL_RELIABLE : NET_CHANNEL_UNRELIABLE;
    enet_host_broadcast( host_, ch, pkt );
}

void NetServer::broadcast_except( uint32_t skip_id, const void *data, size_t len, bool reliable ) {
    for( const auto &c : clients_ ) {
        if( c.id != skip_id ) {
            send_to( c.id, data, len, reliable );
        }
    }
}

void NetServer::send_to( uint32_t client_id, const void *data, size_t len, bool reliable ) {
    auto it = std::find_if( clients_.begin(), clients_.end(),
    [client_id]( const NetClientInfo &c ) { return c.id == client_id; } );
    if( it == clients_.end() || !it->peer ) {
        return;
    }
    uint32_t flags = reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
    ENetPacket *pkt = enet_packet_create( data, len, flags );
    uint8_t ch = reliable ? NET_CHANNEL_RELIABLE : NET_CHANNEL_UNRELIABLE;
    enet_peer_send( it->peer, ch, pkt );
}

uint32_t NetServer::next_id() {
    return next_id_++;
}

uint16_t NetServer::bound_port() const {
    return host_ != nullptr ? host_->address.port : 0;
}

// ---------------------------------------------------------------------------
// Ticket mode (I3, Task 9). Only reached when set_ticket_mode( true ) was
// called; with the default (false) none of this runs.
// ---------------------------------------------------------------------------

void NetServer::handle_receive_ticket_mode( uint32_t cid, const uint8_t *data, size_t len ) {
    auto it = std::find_if( clients_.begin(), clients_.end(),
    [cid]( const NetClientInfo &c ) { return c.id == cid; } );
    if( it == clients_.end() || it->closing ) {
        ++ticket_stats_.unauthenticated_dropped;
        return;
    }
    const bool authenticated = it->authenticated;
    if( len < sizeof( NetHeader ) ) {
        // Too short for a header: only an authenticated client's packets
        // reach on_message (as in legacy mode); garbage of others is dropped.
        if( authenticated && on_message_ ) {
            on_message_( cid, data, len );
        } else if( !authenticated ) {
            ++ticket_stats_.unauthenticated_dropped;
        }
        return;
    }
    NetHeader hdr;
    std::memcpy( &hdr, data, sizeof( hdr ) );

    if( hdr.type == NetMsgType::HANDSHAKE ) {
        // The legacy handshake never authenticates in ticket mode (whatever
        // its size) and is not delivered. Answered in the legacy format so a
        // legacy client prints the reason.
        ++ticket_stats_.legacy_handshakes_rejected;
        NetHandshakeAck ack{};
        ack.header.type     = NetMsgType::HANDSHAKE_ACK;
        ack.header.sequence = hdr.sequence;
        ack.accepted        = 0;
        ack.player_id       = 0;
        std::strncpy( ack.reject_reason, "ticket handshake required (protocol 2)",
                      sizeof( ack.reject_reason ) - 1 );
        send_to( cid, &ack, sizeof( ack ), true );
        // Once per connection: the client is closed (closing = true), so a
        // second legacy handshake is dropped above without an answer or log.
        printf( "[server] Client %u: legacy handshake refused (ticket mode); disconnecting\n", cid );
        disconnect_client( cid, 1 /* NetReject::version */ );
        return;
    }

    const bool deliver = authenticated || hdr.type == NET_MSG_HANDSHAKE_TICKET ||
                         hdr.type == NetMsgType::PING;
    if( !deliver ) {
        ++ticket_stats_.unauthenticated_dropped;
        return;
    }
    if( on_message_ ) {
        // `it` is not used after this call (the callback may touch clients_).
        on_message_( cid, data, len );
    }
    if( hdr.type == NetMsgType::PING && len >= sizeof( NetPing ) ) {
        NetPing ping;
        std::memcpy( &ping, data, sizeof( ping ) );
        NetPong pong{};
        pong.header.type     = NetMsgType::PONG;
        pong.header.sequence = ping.header.sequence;
        pong.timestamp_ms    = ping.timestamp_ms;
        pong.server_tick     = 0;
        send_to( cid, &pong, sizeof( pong ), false );
    }
}

bool NetServer::set_client_authenticated( uint32_t client_id, bool authenticated ) {
    auto it = std::find_if( clients_.begin(), clients_.end(),
    [client_id]( const NetClientInfo &c ) { return c.id == client_id; } );
    if( it == clients_.end() ) {
        return false;
    }
    // A closing client never becomes authenticated again.
    it->authenticated = authenticated && !it->closing;
    return it->authenticated == authenticated;
}

bool NetServer::is_client_authenticated( uint32_t client_id ) const {
    auto it = std::find_if( clients_.begin(), clients_.end(),
    [client_id]( const NetClientInfo &c ) { return c.id == client_id; } );
    return it != clients_.end() && it->authenticated;
}

bool NetServer::has_client( uint32_t client_id ) const {
    return std::any_of( clients_.begin(), clients_.end(),
    [client_id]( const NetClientInfo &c ) { return c.id == client_id; } );
}

bool NetServer::disconnect_client( uint32_t client_id, uint32_t reason ) {
    auto it = std::find_if( clients_.begin(), clients_.end(),
    [client_id]( const NetClientInfo &c ) { return c.id == client_id; } );
    if( it == clients_.end() ) {
        return false;
    }
    it->authenticated = false;
    if( !it->closing && it->peer != nullptr ) {
        it->closing = true;
        // _later: the packets already queued (ack, notice) go out first
        // (enet_peer_disconnect would drop them: it resets the queues).
        enet_peer_disconnect_later( it->peer, reason );
        if( host_ != nullptr ) {
            enet_host_flush( host_ );
        }
    }
    return true;
}

bool NetServer::drop_client( uint32_t client_id, uint32_t reason ) {
    auto it = std::find_if( clients_.begin(), clients_.end(),
    [client_id]( const NetClientInfo &c ) { return c.id == client_id; } );
    if( it == clients_.end() ) {
        return false;
    }
    ENetPeer *peer = it->peer;
    // Remove the entry BEFORE any callback (no iterator survives this).
    clients_.erase( it );
    if( peer != nullptr ) {
        // No later ENet event can name this client: the peer is reset now and
        // its data cleared (a reused slot gets a fresh id on CONNECT).
        peer->data = nullptr;
        enet_peer_disconnect_now( peer, reason );
    }
    printf( "[server] Client %u dropped\n", client_id );
    if( on_disconnect_ ) {
        on_disconnect_( client_id );
    }
    return true;
}

int NetServer::active_peer_count() const {
    if( host_ == nullptr ) {
        return 0;
    }
    int n = 0;
    for( size_t i = 0; i < host_->peerCount; ++i ) {
        if( host_->peers[i].state != ENET_PEER_STATE_DISCONNECTED ) {
            ++n;
        }
    }
    return n;
}
