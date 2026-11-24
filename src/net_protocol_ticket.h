#pragma once
#ifndef CATA_SRC_NET_PROTOCOL_TICKET_H
#define CATA_SRC_NET_PROTOCOL_TICKET_H

// Ticket handshake of the dedicated server (I3, Task 9). A NEW server-side
// header: net_protocol.h (included by the game's main.cpp) is NOT modified;
// this header only reuses its NetHeader / NetMsgType. Included by the server
// (net_server.cpp, server_admission.cpp, net_ticket_client.cpp and the
// selftest); no engine object includes it.
//
// Wire format: packed structs (#pragma pack 1), native byte order (little
// endian on every supported platform), exactly like the legacy messages.
// A receiver MUST check that a packet's length is EXACTLY sizeof the struct
// before reading it, and must never trust the NUL of `ticket`: it copies the
// field with an explicit bound and rejects it if no NUL is inside the field.
//
//   NET_MSG_HANDSHAKE_TICKET      (6) client -> server  NetHandshakeTicket     1034 bytes
//   NET_MSG_HANDSHAKE_TICKET_ACK  (7) server -> client  NetHandshakeTicketAck    75 bytes
//
// The ack is ALSO the notice sent before the server disconnects a client
// (reject_code = replaced when a newer connection of the same account was
// admitted): the legacy DISCONNECT message (4) has no struct and no reason.
// The ENet disconnect that follows carries the reject code as its data.

#include "net_protocol.h"

#include <cstddef>
#include <cstdint>

constexpr NetMsgType NET_MSG_HANDSHAKE_TICKET = static_cast<NetMsgType>( 6 );
constexpr NetMsgType NET_MSG_HANDSHAKE_TICKET_ACK = static_cast<NetMsgType>( 7 );
constexpr uint32_t NET_PROTOCOL_VERSION_TICKET = 2;
// 1024 bytes of ticket at most + its terminating NUL.
constexpr size_t NET_TICKET_FIELD_BYTES = 1025;

// Coarse reason sent to the client (the detail goes only to the server log).
enum class NetReject : uint8_t {
    none = 0,              // accepted
    version = 1,           // protocol_version != 2, or a legacy HANDSHAKE in ticket mode
    ticket_malformed = 2,  // bad frame size, no NUL in the field, bad ticket structure/payload
    ticket_signature = 3,  // bad signature, or a validly signed ticket of an unknown account
    ticket_expired = 4,    // now >= exp
    ticket_world = 5,      // the ticket is for another world
    banned = 6,            // accounts.banned = true
    unavailable = 7,       // database down/failing, server stopping, internal error
    server_full = 8,       // the admission queue is full
    replaced = 9,          // notice: a newer connection of the same account was admitted
};

#pragma pack(push, 1)

struct NetHandshakeTicket {
    NetHeader header;          // type = NET_MSG_HANDSHAKE_TICKET
    uint32_t  protocol_version; // NET_PROTOCOL_VERSION_TICKET
    char      ticket[NET_TICKET_FIELD_BYTES]; // NUL-terminated, 1024 bytes at most
};

struct NetHandshakeTicketAck {
    NetHeader header;          // type = NET_MSG_HANDSHAKE_TICKET_ACK
    uint8_t   accepted;        // 1 = admitted, 0 = rejected / notice
    NetReject reject_code;     // none when accepted
    uint32_t  player_id;       // the server's client id when accepted, else 0
    char      reject_reason[64]; // fixed English text of the code, NUL-terminated
};

#pragma pack(pop)

static_assert( sizeof( NetHeader ) == 5, "NetHeader must stay packed (5 bytes)" );
static_assert( sizeof( NetHandshakeTicket ) == 1034, "NetHandshakeTicket wire size" );
static_assert( sizeof( NetHandshakeTicketAck ) == 75, "NetHandshakeTicketAck wire size" );
static_assert( sizeof( NetReject ) == 1, "NetReject is one byte on the wire" );

// Stable short name of a code (logs, tests, the probe of Task 11).
inline const char *net_reject_name( NetReject r )
{
    switch( r ) {
        case NetReject::none:
            return "none";
        case NetReject::version:
            return "version";
        case NetReject::ticket_malformed:
            return "ticket_malformed";
        case NetReject::ticket_signature:
            return "ticket_signature";
        case NetReject::ticket_expired:
            return "ticket_expired";
        case NetReject::ticket_world:
            return "ticket_world";
        case NetReject::banned:
            return "banned";
        case NetReject::unavailable:
            return "unavailable";
        case NetReject::server_full:
            return "server_full";
        case NetReject::replaced:
            return "replaced";
    }
    return "unknown";
}

// Fixed text that goes into reject_reason (never built from runtime data: no
// DSN, no SQL error, no ticket can reach the client). Each is < 64 bytes.
inline const char *net_reject_reason_text( NetReject r )
{
    switch( r ) {
        case NetReject::none:
            return "";
        case NetReject::version:
            return "protocol version not supported (ticket handshake v2 required)";
        case NetReject::ticket_malformed:
            return "malformed ticket";
        case NetReject::ticket_signature:
            return "invalid ticket";
        case NetReject::ticket_expired:
            return "ticket expired";
        case NetReject::ticket_world:
            return "ticket is for another world";
        case NetReject::banned:
            return "account banned";
        case NetReject::unavailable:
            return "server unavailable, try again later";
        case NetReject::server_full:
            return "server busy, try again later";
        case NetReject::replaced:
            return "replaced by a newer connection of this account";
    }
    return "rejected";
}

#endif // CATA_SRC_NET_PROTOCOL_TICKET_H
