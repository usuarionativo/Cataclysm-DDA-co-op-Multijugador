#pragma once
#ifndef CATA_SRC_NET_TICKET_CLIENT_H
#define CATA_SRC_NET_TICKET_CLIENT_H

// Minimal ENet client of the ticket handshake (I3, Task 9), for the
// --admission-selftest and the cataclysm-probe of Task 11. Server-side only
// (SERVER_DB_SOURCES): NOT the game's NetClient (net_client.* is untouched).
// Not thread-safe: one thread per instance. Never prints the ticket.

#include "net_protocol_ticket.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

struct _ENetHost;
struct _ENetPeer;

class NetTicketClient
{
    public:
        enum class ack_kind { none, ticket, legacy };

        NetTicketClient();
        // Disconnects (briefly waiting for the server) and releases ENet.
        ~NetTicketClient();
        NetTicketClient( const NetTicketClient & ) = delete;
        NetTicketClient &operator=( const NetTicketClient & ) = delete;

        // ENet connection only (no handshake). False with err on failure or
        // timeout.
        bool open( const std::string &host, uint16_t port, uint32_t timeout_ms, std::string &err );
        // open() + send_ticket() + wait for the answer. True when an answer
        // arrived in time: a NetHandshakeTicketAck (copied into `ack`) or a
        // legacy-format NetHandshakeAck (converted: accepted as sent,
        // reject_code = version when rejected, the reason copied). False with
        // err otherwise (no answer, connection failure).
        bool connect( const std::string &host, uint16_t port, const std::string &ticket,
                      uint32_t timeout_ms, NetHandshakeTicketAck &ack, std::string &err );

        // Sends a NetHandshakeTicket (ticket copied with its NUL; false if it
        // is longer than 1024 bytes or not connected).
        bool send_ticket( const std::string &ticket,
                          uint32_t protocol_version = NET_PROTOCOL_VERSION_TICKET );
        // Sends a legacy NetHandshake (protocol 1) with this player name.
        bool send_legacy_handshake( const std::string &player_name );
        bool send_raw( const void *data, size_t len, bool reliable = true );

        // Services the connection for up to timeout_ms and stores what
        // arrives (acks, other packets, the disconnection).
        void pump( uint32_t timeout_ms );
        // The next unread ack (ticket or legacy), waiting up to timeout_ms.
        ack_kind wait_ack( uint32_t timeout_ms, NetHandshakeTicketAck &ack, NetHandshakeAck &legacy );
        // Waits until the server disconnects this client; `data` = the ENet
        // disconnect data (the NetReject code for gate disconnections).
        bool wait_disconnect( uint32_t timeout_ms, uint32_t &data );

        // Graceful disconnection, waiting up to wait_ms for the server.
        void disconnect( uint32_t wait_ms = 1000 );

        bool connected() const {
            return peer_ != nullptr;
        }
        bool disconnected_by_server() const {
            return server_disconnected_;
        }
        uint32_t disconnect_data() const {
            return disconnect_data_;
        }
        // Packets received (raw bytes), in order; at most max_received are
        // kept (the oldest half is dropped when full).
        static constexpr size_t max_received = 1024;
        const std::vector<std::vector<uint8_t>> &received() const {
            return received_;
        }
        void clear_received() {
            received_.clear();
        }

    private:
        void close_host();

        bool enet_ready_ = false;
        _ENetHost *host_ = nullptr;
        _ENetPeer *peer_ = nullptr;
        uint32_t seq_ = 0;
        bool server_disconnected_ = false;
        uint32_t disconnect_data_ = 0;
        std::deque<NetHandshakeTicketAck> ticket_acks_;
        std::deque<NetHandshakeAck> legacy_acks_;
        std::deque<ack_kind> ack_order_;
        std::vector<std::vector<uint8_t>> received_;
};

#endif // CATA_SRC_NET_TICKET_CLIENT_H
