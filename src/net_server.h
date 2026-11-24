#pragma once
#include "net_protocol.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct _ENetHost;
struct _ENetPeer;
struct _ENetEvent;

struct NetClientInfo {
    uint32_t    id          = 0;
    std::string address;
    _ENetPeer  *peer        = nullptr;
    bool        authenticated = false;
    char        player_name[32] = {};
    // Ticket mode only: disconnect_client() was called; nothing more from
    // this client is delivered while ENet finishes the disconnection.
    bool        closing     = false;
};

// Counters of ticket mode (all zero in legacy mode).
struct NetTicketModeStats {
    // Legacy HANDSHAKE messages answered with a legacy-format rejection.
    uint64_t legacy_handshakes_rejected = 0;
    // Messages of unauthenticated (or closing) clients that were NOT
    // delivered to on_message (everything but HANDSHAKE_TICKET and PING).
    uint64_t unauthenticated_dropped = 0;
};

class NetServer {
public:
    using ConnectCb    = std::function<void( const NetClientInfo & )>;
    using DisconnectCb = std::function<void( uint32_t client_id )>;
    using MessageCb    = std::function<void( uint32_t client_id, const uint8_t *data, size_t len )>;

    NetServer();
    ~NetServer();

    // bind_ip: nullptr (default) = every interface, as always; e.g.
    // "127.0.0.1" for the loopback-only selftests. port 0 = ephemeral (see
    // bound_port()).
    bool start( uint16_t port = NET_DEFAULT_PORT, int max_clients = NET_MAX_CLIENTS,
                const char *bind_ip = nullptr );
    void poll( uint32_t timeout_ms = 0 );
    void stop();

    bool is_running() const { return host_ != nullptr; }
    int  client_count() const { return static_cast<int>( clients_.size() ); }
    // Port actually bound (useful with start(0)); 0 when not running.
    uint16_t bound_port() const;

    void broadcast( const void *data, size_t len, bool reliable = true );
    void broadcast_except( uint32_t skip_id, const void *data, size_t len, bool reliable = true );
    void send_to( uint32_t client_id, const void *data, size_t len, bool reliable = true );

    void on_connect( ConnectCb cb )       { on_connect_    = std::move( cb ); }
    void on_disconnect( DisconnectCb cb ) { on_disconnect_ = std::move( cb ); }
    void on_message( MessageCb cb )       { on_message_    = std::move( cb ); }

    // ---- Ticket mode (I3, Task 9; default OFF = legacy behaviour unchanged).
    // ON: a legacy HANDSHAKE is answered ONCE with a legacy-format
    // NetHandshakeAck (accepted=0, "ticket handshake required"), NEVER
    // authenticates, and the connection is closed (disconnect_client); a
    // client is authenticated only through set_client_authenticated() (the
    // admission gate); messages of unauthenticated or closing clients are NOT
    // delivered to on_message, except NET_MSG_HANDSHAKE_TICKET and PING (PING
    // is still answered with PONG, as in legacy mode).
    void set_ticket_mode( bool on ) { ticket_mode_ = on; }
    bool ticket_mode() const { return ticket_mode_; }
    // False if the client is unknown.
    bool set_client_authenticated( uint32_t client_id, bool authenticated );
    bool is_client_authenticated( uint32_t client_id ) const;
    bool has_client( uint32_t client_id ) const;
    // Graceful disconnection: packets already queued for the client (an ack,
    // a notice) are delivered first (enet_peer_disconnect_later), then ENet
    // disconnects it; `reason` travels as the ENet disconnect data. The client
    // stays listed (closing = true, authenticated = false) until the
    // disconnect event, which calls on_disconnect as usual. False if unknown.
    bool disconnect_client( uint32_t client_id, uint32_t reason = 0 );
    // Immediate drop (enet_peer_disconnect_now: one unsequenced DISCONNECT,
    // the ENet slot is freed at once; nothing queued is delivered). ENet
    // emits NO disconnect event for it, so the entry is removed here and
    // on_disconnect is called from inside this call. For mute peers (idle
    // timeout, slot caps). False if unknown.
    bool drop_client( uint32_t client_id, uint32_t reason = 0 );
    // Extra ENet peers beyond max_clients (start() creates the host with
    // max_clients + reserve), so connections not admitted yet do not take
    // the players' slots. Call before start(). Default 0 (as before).
    void set_peer_reserve( int reserve ) { peer_reserve_ = reserve < 0 ? 0 : reserve; }
    // ENet peers not in the DISCONNECTED state (slots in use); 0 if stopped.
    int active_peer_count() const;
    const NetTicketModeStats &ticket_mode_stats() const { return ticket_stats_; }

private:
    void     handle_event( const _ENetEvent &ev );
    // Ticket-mode RECEIVE path (the legacy path is not touched).
    void     handle_receive_ticket_mode( uint32_t cid, const uint8_t *data, size_t len );
    uint32_t next_id();

    _ENetHost                   *host_     = nullptr;
    std::vector<NetClientInfo>   clients_;
    uint32_t                     next_id_  = 1;
    bool                         ticket_mode_ = false;
    int                          peer_reserve_ = 0;
    NetTicketModeStats           ticket_stats_;

    ConnectCb    on_connect_;
    DisconnectCb on_disconnect_;
    MessageCb    on_message_;
};
