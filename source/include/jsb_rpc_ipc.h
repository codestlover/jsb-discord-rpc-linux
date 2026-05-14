#ifndef JSB_RPC_IPC_H_
#define JSB_RPC_IPC_H_

#include <stdint.h>

static const char JSB_RPC_PIPE_NAME[] = "\\\\.\\pipe\\jsb-rpc-sidecar-v1";
static const char JSB_RPC_MUTEX_NAME[] = "Local\\jsb-rpc-sidecar-v1";
static const uint32_t JSB_RPC_MAGIC = 0x4a534252u; /* JSBR */
static const uint32_t JSB_RPC_VERSION = 1u;

static const uint32_t JSB_RPC_FIELD_CHARS = 128u;

/* Discord application ID for Just Shapes & Beats. Single source of truth.
   Two forms: discord-rpc's Discord_Initialize() takes the string, the
   Discord Game SDK activity struct takes the int64 -- keep them in sync. */
static const char    JSB_DISCORD_APP_ID_STR[] = "454665246536105996";
static const int64_t JSB_DISCORD_APP_ID       = 454665246536105996LL;

enum JsbRpcMessageType : uint32_t {
    JSB_RPC_MSG_HELLO = 1u,
    JSB_RPC_MSG_STATE = 2u,
    JSB_RPC_MSG_CLEAR = 3u,
    JSB_RPC_MSG_GOODBYE = 4u,
};

#pragma pack(push, 1)

struct JsbRpcPipeHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t type;
    uint32_t payload_size;
};

struct JsbRpcHelloPayload {
    uint64_t session_id;
    uint64_t seq;
    uint32_t game_pid;
    uint32_t reserved;
};

struct JsbRpcStatePayload {
    uint64_t session_id;
    uint64_t seq;
    char details[JSB_RPC_FIELD_CHARS];
    char state[JSB_RPC_FIELD_CHARS];
    char large_image[JSB_RPC_FIELD_CHARS];
    char large_text[JSB_RPC_FIELD_CHARS];
    char small_image[JSB_RPC_FIELD_CHARS];
    char small_text[JSB_RPC_FIELD_CHARS];
    char party_id[JSB_RPC_FIELD_CHARS];
    int32_t party_current;
    int32_t party_max;
    int64_t start_timestamp;
    int64_t end_timestamp;
    uint8_t instance;
    uint8_t menu_only;
    uint8_t reserved[6];
};

struct JsbRpcClearPayload {
    uint64_t session_id;
    uint64_t seq;
};

struct JsbRpcGoodbyePayload {
    uint64_t session_id;
    uint64_t seq;
};

#pragma pack(pop)

#endif
