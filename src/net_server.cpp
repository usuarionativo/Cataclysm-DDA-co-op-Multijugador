#include "net_server.h"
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

bool NetServer::start( uint16_t port, int max_clients ) {
    if( !enet_init_once() ) {
        return false;
    }

    ENetAddress addr;
    addr.host = ENET_HOST_ANY;
    addr.port = port;

    host_ = enet_host_create( &addr, static_cast<size_t>( max_clients ),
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
