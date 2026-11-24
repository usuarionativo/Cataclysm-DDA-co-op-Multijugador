#include "net_ticket_client.h"

#include <enet/enet.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace
{

long long steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() ).count();
}

} // namespace

NetTicketClient::NetTicketClient() = default;

NetTicketClient::~NetTicketClient()
{
    disconnect( 300 );
    if( enet_ready_ ) {
        // Reference-counted on every platform ENet supports (WSAStartup /
        // WSACleanup on Windows): a NetServer in the same process keeps its
        // own initialization.
        enet_deinitialize();
        enet_ready_ = false;
    }
}

void NetTicketClient::close_host()
{
    if( peer_ != nullptr ) {
        enet_peer_reset( peer_ );
        peer_ = nullptr;
    }
    if( host_ != nullptr ) {
        enet_host_destroy( host_ );
        host_ = nullptr;
    }
}

bool NetTicketClient::open( const std::string &host, uint16_t port, uint32_t timeout_ms,
                            std::string &err )
{
    err.clear();
    if( !enet_ready_ ) {
        if( enet_initialize() != 0 ) {
            err = "enet_initialize failed";
            return false;
        }
        enet_ready_ = true;
    }
    close_host();
    server_disconnected_ = false;
    disconnect_data_ = 0;
    ticket_acks_.clear();
    legacy_acks_.clear();
    ack_order_.clear();
    received_.clear();

    host_ = enet_host_create( nullptr, 1, NET_CHANNEL_COUNT, 0, 0 );
    if( host_ == nullptr ) {
        err = "enet_host_create failed";
        return false;
    }
    ENetAddress addr;
    if( enet_address_set_host( &addr, host.c_str() ) != 0 ) {
        err = "cannot resolve the server address";
        close_host();
        return false;
    }
    addr.port = port;
    peer_ = enet_host_connect( host_, &addr, NET_CHANNEL_COUNT, 0 );
    if( peer_ == nullptr ) {
        err = "enet_host_connect failed";
        close_host();
        return false;
    }
    const long long deadline = steady_ms() + timeout_ms;
    while( steady_ms() < deadline ) {
        ENetEvent ev;
        const long long left = std::max( 0LL, deadline - steady_ms() );
        const int got = enet_host_service( host_, &ev, static_cast<enet_uint32>( std::min( left, 50LL ) ) );
        if( got < 0 ) {
            break;
        }
        if( got > 0 ) {
            if( ev.type == ENET_EVENT_TYPE_CONNECT ) {
                // Send our acknowledgement of the server's VERIFY_CONNECT now:
                // the server only reports the connection once it arrives.
                enet_host_flush( host_ );
                return true;
            }
            if( ev.type == ENET_EVENT_TYPE_DISCONNECT ) {
                peer_ = nullptr;
                break;
            }
            if( ev.type == ENET_EVENT_TYPE_RECEIVE ) {
                enet_packet_destroy( ev.packet );
            }
        }
    }
    err = "connection timed out";
    close_host();
    return false;
}

bool NetTicketClient::send_raw( const void *data, size_t len, bool reliable )
{
    if( peer_ == nullptr || host_ == nullptr ) {
        return false;
    }
    const enet_uint32 flags = reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
    ENetPacket *pkt = enet_packet_create( data, len, flags );
    if( pkt == nullptr ) {
        return false;
    }
    const uint8_t ch = reliable ? NET_CHANNEL_RELIABLE : NET_CHANNEL_UNRELIABLE;
    if( enet_peer_send( peer_, ch, pkt ) != 0 ) {
        enet_packet_destroy( pkt );
        return false;
    }
    enet_host_flush( host_ );
    return true;
}

bool NetTicketClient::send_ticket( const std::string &ticket, uint32_t protocol_version )
{
    if( ticket.size() >= NET_TICKET_FIELD_BYTES ) {
        return false;
    }
    NetHandshakeTicket hs;
    std::memset( &hs, 0, sizeof( hs ) );
    hs.header.type = NET_MSG_HANDSHAKE_TICKET;
    hs.header.sequence = ++seq_;
    hs.protocol_version = protocol_version;
    std::memcpy( hs.ticket, ticket.data(), ticket.size() );
    const bool sent = send_raw( &hs, sizeof( hs ), true );
    std::memset( &hs, 0, sizeof( hs ) );
    return sent;
}

bool NetTicketClient::send_legacy_handshake( const std::string &player_name )
{
    NetHandshake hs;
    std::memset( &hs, 0, sizeof( hs ) );
    hs.header.type = NetMsgType::HANDSHAKE;
    hs.header.sequence = ++seq_;
    hs.protocol_version = NET_PROTOCOL_VERSION;
    std::memcpy( hs.player_name, player_name.data(),
                 std::min( player_name.size(), sizeof( hs.player_name ) - 1 ) );
    return send_raw( &hs, sizeof( hs ), true );
}

void NetTicketClient::pump( uint32_t timeout_ms )
{
    if( host_ == nullptr ) {
        return;
    }
    ENetEvent ev;
    while( host_ != nullptr && enet_host_service( host_, &ev, timeout_ms ) > 0 ) {
        timeout_ms = 0;
        switch( ev.type ) {
            case ENET_EVENT_TYPE_RECEIVE: {
                const uint8_t *d = ev.packet->data;
                const size_t len = ev.packet->dataLength;
                if( received_.size() >= max_received ) {
                    // Bounded: keep the newest half.
                    received_.erase( received_.begin(), received_.begin() + max_received / 2 );
                }
                received_.emplace_back( d, d + len );
                if( len >= sizeof( NetHeader ) ) {
                    NetHeader hdr;
                    std::memcpy( &hdr, d, sizeof( hdr ) );
                    if( hdr.type == NET_MSG_HANDSHAKE_TICKET_ACK && len == sizeof( NetHandshakeTicketAck ) ) {
                        NetHandshakeTicketAck a;
                        std::memcpy( &a, d, sizeof( a ) );
                        a.reject_reason[sizeof( a.reject_reason ) - 1] = '\0';
                        ticket_acks_.push_back( a );
                        ack_order_.push_back( ack_kind::ticket );
                    } else if( hdr.type == NetMsgType::HANDSHAKE_ACK && len == sizeof( NetHandshakeAck ) ) {
                        NetHandshakeAck a;
                        std::memcpy( &a, d, sizeof( a ) );
                        a.reject_reason[sizeof( a.reject_reason ) - 1] = '\0';
                        legacy_acks_.push_back( a );
                        ack_order_.push_back( ack_kind::legacy );
                    }
                }
                enet_packet_destroy( ev.packet );
                break;
            }
            case ENET_EVENT_TYPE_DISCONNECT:
                server_disconnected_ = true;
                disconnect_data_ = ev.data;
                peer_ = nullptr;
                break;
            default:
                break;
        }
    }
}

NetTicketClient::ack_kind NetTicketClient::wait_ack( uint32_t timeout_ms, NetHandshakeTicketAck &ack,
        NetHandshakeAck &legacy )
{
    const long long deadline = steady_ms() + timeout_ms;
    for( ;; ) {
        if( !ack_order_.empty() ) {
            const ack_kind k = ack_order_.front();
            ack_order_.pop_front();
            if( k == ack_kind::ticket ) {
                ack = ticket_acks_.front();
                ticket_acks_.pop_front();
            } else {
                legacy = legacy_acks_.front();
                legacy_acks_.pop_front();
            }
            return k;
        }
        const long long left = deadline - steady_ms();
        if( left <= 0 || host_ == nullptr ) {
            return ack_kind::none;
        }
        pump( static_cast<uint32_t>( std::min( left, 20LL ) ) );
    }
}

bool NetTicketClient::wait_disconnect( uint32_t timeout_ms, uint32_t &data )
{
    const long long deadline = steady_ms() + timeout_ms;
    for( ;; ) {
        if( server_disconnected_ ) {
            data = disconnect_data_;
            return true;
        }
        const long long left = deadline - steady_ms();
        if( left <= 0 || host_ == nullptr ) {
            return false;
        }
        pump( static_cast<uint32_t>( std::min( left, 20LL ) ) );
    }
}

bool NetTicketClient::connect( const std::string &host, uint16_t port, const std::string &ticket,
                               uint32_t timeout_ms, NetHandshakeTicketAck &ack, std::string &err )
{
    std::memset( &ack, 0, sizeof( ack ) );
    const long long start = steady_ms();
    if( !open( host, port, timeout_ms, err ) ) {
        return false;
    }
    if( !send_ticket( ticket ) ) {
        err = "cannot send the ticket handshake (ticket longer than 1024 bytes?)";
        return false;
    }
    const long long left = std::max( 1LL, static_cast<long long>( timeout_ms ) - ( steady_ms() - start ) );
    NetHandshakeAck legacy;
    std::memset( &legacy, 0, sizeof( legacy ) );
    switch( wait_ack( static_cast<uint32_t>( left ), ack, legacy ) ) {
        case ack_kind::ticket:
            return true;
        case ack_kind::legacy:
            ack.header = legacy.header;
            ack.accepted = legacy.accepted;
            ack.reject_code = legacy.accepted ? NetReject::none : NetReject::version;
            ack.player_id = legacy.player_id;
            std::memcpy( ack.reject_reason, legacy.reject_reason, sizeof( ack.reject_reason ) );
            ack.reject_reason[sizeof( ack.reject_reason ) - 1] = '\0';
            return true;
        case ack_kind::none:
            break;
    }
    err = server_disconnected_ ? "disconnected by the server without an answer" :
          "no answer to the ticket handshake";
    return false;
}

void NetTicketClient::disconnect( uint32_t wait_ms )
{
    if( host_ == nullptr ) {
        return;
    }
    if( peer_ != nullptr ) {
        enet_peer_disconnect( peer_, 0 );
        const long long deadline = steady_ms() + wait_ms;
        ENetEvent ev;
        while( peer_ != nullptr && steady_ms() < deadline ) {
            const int got = enet_host_service( host_, &ev, 20 );
            if( got < 0 ) {
                break;
            }
            if( got > 0 ) {
                if( ev.type == ENET_EVENT_TYPE_DISCONNECT ) {
                    peer_ = nullptr;
                } else if( ev.type == ENET_EVENT_TYPE_RECEIVE ) {
                    enet_packet_destroy( ev.packet );
                }
            }
        }
    }
    close_host();
}
