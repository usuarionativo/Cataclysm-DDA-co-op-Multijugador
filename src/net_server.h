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
};

class NetServer {
public:
    using ConnectCb    = std::function<void( const NetClientInfo & )>;
    using DisconnectCb = std::function<void( uint32_t client_id )>;
    using MessageCb    = std::function<void( uint32_t client_id, const uint8_t *data, size_t len )>;

    NetServer();
    ~NetServer();

    bool start( uint16_t port = NET_DEFAULT_PORT, int max_clients = NET_MAX_CLIENTS );
    void poll( uint32_t timeout_ms = 0 );
    void stop();

    bool is_running() const { return host_ != nullptr; }
    int  client_count() const { return static_cast<int>( clients_.size() ); }

    void broadcast( const void *data, size_t len, bool reliable = true );
    void broadcast_except( uint32_t skip_id, const void *data, size_t len, bool reliable = true );
    void send_to( uint32_t client_id, const void *data, size_t len, bool reliable = true );

    void on_connect( ConnectCb cb )       { on_connect_    = std::move( cb ); }
    void on_disconnect( DisconnectCb cb ) { on_disconnect_ = std::move( cb ); }
    void on_message( MessageCb cb )       { on_message_    = std::move( cb ); }

private:
    void     handle_event( const _ENetEvent &ev );
    uint32_t next_id();

    _ENetHost                   *host_     = nullptr;
    std::vector<NetClientInfo>   clients_;
    uint32_t                     next_id_  = 1;

    ConnectCb    on_connect_;
    DisconnectCb on_disconnect_;
    MessageCb    on_message_;
};
