#include "net_client.h"
#include <enet/enet.h>
#include <cstdio>
#include <cstring>
#include <chrono>

static bool enet_init_once() {
    static bool done = false;
    if( !done ) {
        done = ( enet_initialize() == 0 );
        if( !done ) {
            fprintf( stderr, "[client] ENet init failed\n" );
        }
    }
    return done;
}

static uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
               duration_cast<milliseconds>( steady_clock::now().time_since_epoch() ).count() );
}

NetClient::NetClient() = default;

NetClient::~NetClient() {
    disconnect();
}

bool NetClient::connect( const std::string &host, uint16_t port,
                          const std::string &player_name, uint32_t timeout_ms ) {
    if( !enet_init_once() ) {
        return false;
    }

    player_name_ = player_name;

    host_ = enet_host_create( nullptr, 1, NET_CHANNEL_COUNT, 0, 0 );
    if( !host_ ) {
        fprintf( stderr, "[client] Failed to create ENet host\n" );
        return false;
    }

    ENetAddress addr;
    enet_address_set_host( &addr, host.c_str() );
    addr.port = port;

    peer_ = enet_host_connect( host_, &addr, NET_CHANNEL_COUNT, 0 );
    if( !peer_ ) {
        fprintf( stderr, "[client] No available peers for connection\n" );
        enet_host_destroy( host_ );
        host_ = nullptr;
        return false;
    }

    ENetEvent ev;
    if( enet_host_service( host_, &ev, timeout_ms ) > 0 &&
        ev.type == ENET_EVENT_TYPE_CONNECT ) {
        printf( "[client] Connected to %s:%u\n", host.c_str(), port );
    } else {
        fprintf( stderr, "[client] Connection to %s:%u timed out\n", host.c_str(), port );
        enet_peer_reset( peer_ );
        peer_ = nullptr;
        enet_host_destroy( host_ );
        host_ = nullptr;
        return false;
    }

    // Send handshake
    NetHandshake hs{};
    hs.header.type     = NetMsgType::HANDSHAKE;
    hs.header.sequence = ++seq_;
    hs.protocol_version = NET_PROTOCOL_VERSION;
    std::strncpy( hs.player_name, player_name_.c_str(), 31 );
    send_raw( &hs, sizeof( hs ), true );

    return true;
}

void NetClient::disconnect() {
    if( !peer_ ) {
        return;
    }
    enet_peer_disconnect( peer_, 0 );
    ENetEvent ev;
    enet_host_service( host_, &ev, 3000 );
    enet_peer_reset( peer_ );
    peer_      = nullptr;
    player_id_ = 0;
    if( host_ ) {
        enet_host_destroy( host_ );
        host_ = nullptr;
    }
    printf( "[client] Disconnected\n" );
}

void NetClient::poll( uint32_t timeout_ms ) {
    if( !host_ ) {
        return;
    }
    ENetEvent ev;
    while( enet_host_service( host_, &ev, timeout_ms ) > 0 ) {
        timeout_ms = 0;
        switch( ev.type ) {

            case ENET_EVENT_TYPE_RECEIVE: {
                if( ev.packet->dataLength >= sizeof( NetHeader ) ) {
                    const auto *hdr = reinterpret_cast<const NetHeader *>( ev.packet->data );

                    if( hdr->type == NetMsgType::HANDSHAKE_ACK &&
                        ev.packet->dataLength >= sizeof( NetHandshakeAck ) ) {
                        const auto *ack = reinterpret_cast<const NetHandshakeAck *>(
                                              ev.packet->data );
                        if( ack->accepted ) {
                            player_id_ = ack->player_id;
                            printf( "[client] Authenticated — player_id=%u\n", player_id_ );
                            if( on_connect_ ) {
                                on_connect_( player_id_ );
                            }
                        } else {
                            fprintf( stderr, "[client] Rejected: %.64s\n", ack->reject_reason );
                        }

                    } else if( hdr->type == NetMsgType::PONG &&
                               ev.packet->dataLength >= sizeof( NetPong ) ) {
                        const auto *pong = reinterpret_cast<const NetPong *>( ev.packet->data );
                        uint64_t rtt = now_ms() - pong->timestamp_ms;
                        printf( "[client] Pong received — RTT %llums\n",
                                static_cast<unsigned long long>( rtt ) );
                    }

                    if( on_message_ ) {
                        on_message_( ev.packet->data, ev.packet->dataLength );
                    }
                }
                enet_packet_destroy( ev.packet );
                break;
            }

            case ENET_EVENT_TYPE_DISCONNECT:
                printf( "[client] Server disconnected\n" );
                peer_      = nullptr;
                player_id_ = 0;
                if( on_disconnect_ ) {
                    on_disconnect_();
                }
                break;

            default:
                break;
        }
    }
}

void NetClient::send_ping() {
    NetPing ping{};
    ping.header.type     = NetMsgType::PING;
    ping.header.sequence = ++seq_;
    ping.timestamp_ms    = now_ms();
    send_raw( &ping, sizeof( ping ), false );
}

uint32_t NetClient::rtt_ms() const {
    if( !peer_ ) {
        return 0;
    }
    return peer_->roundTripTime;
}

void NetClient::send_raw_public( const void *data, size_t len, bool reliable ) {
    send_raw( data, len, reliable );
}

void NetClient::send_raw( const void *data, size_t len, bool reliable ) {
    if( !peer_ ) {
        return;
    }
    uint32_t flags = reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
    ENetPacket *pkt = enet_packet_create( data, len, flags );
    uint8_t ch = reliable ? NET_CHANNEL_RELIABLE : NET_CHANNEL_UNRELIABLE;
    enet_peer_send( peer_, ch, pkt );
    enet_host_flush( host_ );
}
