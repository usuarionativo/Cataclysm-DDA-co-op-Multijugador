#pragma once
#include "net_protocol.h"
#include <cstdint>
#include <functional>
#include <string>

struct _ENetHost;
struct _ENetPeer;

class NetClient {
public:
    using ConnectCb    = std::function<void( uint32_t player_id )>;
    using DisconnectCb = std::function<void()>;
    using MessageCb    = std::function<void( const uint8_t *data, size_t len )>;

    NetClient();
    ~NetClient();

    bool connect( const std::string &host, uint16_t port,
                  const std::string &player_name,
                  uint32_t timeout_ms = 5000 );
    void poll( uint32_t timeout_ms = 0 );
    void disconnect();

    bool     is_connected() const { return peer_ != nullptr; }
    uint32_t player_id()    const { return player_id_; }
    uint32_t rtt_ms()       const;

    void on_connect( ConnectCb cb )       { on_connect_    = std::move( cb ); }
    void on_disconnect( DisconnectCb cb ) { on_disconnect_ = std::move( cb ); }
    void on_message( MessageCb cb )       { on_message_    = std::move( cb ); }

    void send_ping();
    void send_raw_public( const void *data, size_t len, bool reliable = true );

private:
    void send_raw( const void *data, size_t len, bool reliable = true );

    _ENetHost   *host_      = nullptr;
    _ENetPeer   *peer_      = nullptr;
    uint32_t     player_id_ = 0;
    uint32_t     seq_       = 0;
    std::string  player_name_;

    ConnectCb    on_connect_;
    DisconnectCb on_disconnect_;
    MessageCb    on_message_;
};
