#pragma once
#include <cstdint>
#include <cstring>

constexpr uint8_t  NET_CHANNEL_RELIABLE   = 0;
constexpr uint8_t  NET_CHANNEL_UNRELIABLE = 1;
constexpr uint8_t  NET_CHANNEL_COUNT      = 2;
constexpr uint32_t NET_PROTOCOL_VERSION   = 1;
constexpr uint16_t NET_DEFAULT_PORT       = 7777;
constexpr int      NET_MAX_CLIENTS        = 8;

enum class NetMsgType : uint8_t {
    HANDSHAKE     = 0,
    HANDSHAKE_ACK = 1,
    PING          = 2,
    PONG          = 3,
    DISCONNECT    = 4,
    PLAYER_STATE  = 10,  // Phase 2: position + basic stats sync
    // PLAYER_ACTION = 11,
    // CHAT          = 20,
};

#pragma pack(push, 1)

struct NetHeader {
    NetMsgType type;
    uint32_t   sequence;
};

struct NetHandshake {
    NetHeader header;
    uint32_t  protocol_version;
    char      player_name[32];
};

struct NetHandshakeAck {
    NetHeader header;
    uint8_t   accepted;
    uint32_t  player_id;
    char      reject_reason[64];
};

struct NetPing {
    NetHeader header;
    uint64_t  timestamp_ms;
};

struct NetPong {
    NetHeader header;
    uint64_t  timestamp_ms;
    uint32_t  server_tick;
};

struct NetPlayerState {
    NetHeader header;
    uint32_t  player_id;
    char      player_name[32];
    int32_t   abs_x;
    int32_t   abs_y;
    int32_t   abs_z;
    int32_t   hp;
    int32_t   hp_max;
    uint8_t   is_alive;
};

#pragma pack(pop)
