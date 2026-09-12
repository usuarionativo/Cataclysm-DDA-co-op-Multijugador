#pragma once
#include "net_protocol.h"
#include <cstdint>
#include <string>
#include <vector>

// Forward declarations to avoid pulling in heavy game headers
class NetClient;

struct CoopRemotePlayer {
    uint32_t id       = 0;
    char     name[32] = {};
    int32_t  abs_x    = 0;
    int32_t  abs_y    = 0;
    int32_t  abs_z    = 0;
    int32_t  hp       = 0;
    int32_t  hp_max   = 1;
    bool     alive    = false;
};

class CoopSession {
public:
    static CoopSession &instance();

    // Call before game starts (from CLI arg parsing)
    void configure( const std::string &host, uint16_t port, const std::string &player_name );

    // Called every game turn from do_turn.cpp
    void tick();

    void shutdown();

    bool is_active()    const { return active_; }
    bool is_configured() const { return !host_.empty(); }

    const std::vector<CoopRemotePlayer> &remote_players() const { return remote_players_; }

private:
    CoopSession();
    ~CoopSession();
    CoopSession( const CoopSession & ) = delete;
    CoopSession &operator=( const CoopSession & ) = delete;

    void try_connect();
    void send_local_state();
    void on_message( const uint8_t *data, size_t len );
    void register_draw_callback();

    std::string host_;
    uint16_t    port_          = NET_DEFAULT_PORT;
    std::string player_name_;

    NetClient  *client_        = nullptr;
    bool        active_        = false;
    bool        connect_tried_ = false;
    uint32_t    tick_count_    = 0;

    std::vector<CoopRemotePlayer> remote_players_;

    // Opaque draw callback handle — kept alive to keep callback registered
    void *draw_cb_handle_ = nullptr;
};
