#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "discord_rpc.h"
#include "jsb_rpc_ipc.h"
#include "jsb_inproc_sidecar.h"

/* ------------------------------------------------------------------ */
/* Constants (legacy standalone sidecar values, now in-proc)           */
/* ------------------------------------------------------------------ */
static constexpr DWORD kPumpSleepMs                    = 25;
static constexpr int   kPumpPasses                     = 2;
static constexpr DWORD kInitSettleMs                   = 300;
static constexpr int   kInitPumpPasses                 = 5;
static constexpr DWORD kInitPumpSleepMs                = 30;
static constexpr DWORD kPostInitSettleMs               = 200;
static constexpr DWORD kCommitSettleMs                 = 50;
static constexpr DWORD kStartupReadyWaitMs             = 1500;
static constexpr DWORD kStartupColdReassertDelayMs     = 600;
static constexpr DWORD kChallengeMenuClearSettleMs       = 250;
static constexpr DWORD kChallengeMenuReassertDelayMs     = 250;
static constexpr DWORD kChallengeMenuSecondClearSettleMs = 75;
static constexpr DWORD kPlaylistMenuClearSettleMs        = 175;
static constexpr DWORD kPlaylistMenuReassertDelayMs      = 175;
static constexpr DWORD kPlaylistMenuSecondClearSettleMs  = 50;
static constexpr DWORD kPartyMenuClearSettleMs           = 250;
static constexpr DWORD kPartyMenuReassertDelayMs         = 250;
static constexpr DWORD kPartyMenuSecondClearSettleMs     = 75;
static constexpr DWORD kReadyPollMs                    = 50;

static constexpr const char* APP_ID = "454665246536105996";

static std::atomic_bool              g_rpc_ready{false};
static std::atomic<std::uint64_t>    g_rpc_ready_generation{0};
static std::atomic<ULONGLONG>        g_rpc_last_ready_ms{0};

/* ------------------------------------------------------------------ */
/* Discord RPC callbacks                                               */
/* ------------------------------------------------------------------ */
static void on_ready(const DiscordUser* user) {
    (void)user;
    g_rpc_ready_generation.fetch_add(1);
    g_rpc_ready.store(true);
    g_rpc_last_ready_ms.store(GetTickCount64());
}

static void on_disconnected(int errcode, const char* message) {
    (void)errcode;
    (void)message;
    g_rpc_ready.store(false);
}

static void on_error(int errcode, const char* message) {
    (void)errcode;
    (void)message;
    g_rpc_ready.store(false);
}

/* ------------------------------------------------------------------ */
/* Discord RPC pump                                                    */
/* ------------------------------------------------------------------ */
static void pump_callbacks_brief(const char* phase) {
    for (int i = 0; i < kPumpPasses; ++i) {
        Discord_RunCallbacks();
        if (i + 1 < kPumpPasses) Sleep(kPumpSleepMs);
    }
}

/* ------------------------------------------------------------------ */
/* RPC runtime state (identical to standalone sidecar)                */
/* ------------------------------------------------------------------ */
struct RpcRuntimeState {
    bool         initialized{false};
    bool         presence_active{false};
    bool         have_applied_state{false};
    bool         discord_ready{false};
    bool         pending_ready_reassert{false};
    JsbRpcStatePayload applied_state{};
    std::uint64_t active_session_id{0};
    std::uint64_t commit_count{0};
    std::uint64_t ready_generation{0};
    std::uint64_t applied_ready_generation{0};
    std::int64_t  session_start_timestamp{0};
    ULONGLONG     started_at_ms{0};
    ULONGLONG     last_ready_ms{0};
};

static std::string truncate_bytes(const char* src, std::size_t max_bytes) {
    if (!src || !*src) return {};
    std::string s(src);
    if (s.size() <= max_bytes) return s;
    std::size_t pos = max_bytes;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0u) == 0x80u)
        --pos;
    return s.substr(0, pos);
}

static bool state_payload_equal(const JsbRpcStatePayload& lhs,
                                const JsbRpcStatePayload& rhs) {
    return std::memcmp(lhs.details,     rhs.details,     sizeof(lhs.details))     == 0 &&
           std::memcmp(lhs.state,       rhs.state,       sizeof(lhs.state))       == 0 &&
           std::memcmp(lhs.large_image, rhs.large_image, sizeof(lhs.large_image)) == 0 &&
           std::memcmp(lhs.large_text,  rhs.large_text,  sizeof(lhs.large_text))  == 0 &&
           std::memcmp(lhs.small_image, rhs.small_image, sizeof(lhs.small_image)) == 0 &&
           std::memcmp(lhs.small_text,  rhs.small_text,  sizeof(lhs.small_text))  == 0 &&
           std::memcmp(lhs.party_id,    rhs.party_id,    sizeof(lhs.party_id))    == 0 &&
           lhs.party_current  == rhs.party_current  &&
           lhs.party_max      == rhs.party_max      &&
           lhs.start_timestamp == rhs.start_timestamp &&
           lhs.end_timestamp  == rhs.end_timestamp  &&
           lhs.instance       == rhs.instance       &&
           lhs.menu_only      == rhs.menu_only;
}

static bool is_menu_payload(const JsbRpcStatePayload& s) {
    if (s.menu_only) return true;
    return std::strcmp(s.details, "Main Menu") == 0;
}

static bool contains_ascii_icase(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;

    const auto lower = [](unsigned char c) -> unsigned char {
        if (c >= 'A' && c <= 'Z') return static_cast<unsigned char>(c - 'A' + 'a');
        return c;
    };

    const std::size_t needle_len = std::strlen(needle);
    for (const char* p = haystack; *p; ++p) {
        std::size_t i = 0;
        while (i < needle_len && p[i] && lower(static_cast<unsigned char>(p[i])) ==
                                      lower(static_cast<unsigned char>(needle[i]))) {
            ++i;
        }
        if (i == needle_len) return true;
    }
    return false;
}

static bool is_challenge_payload(const JsbRpcStatePayload& s) {
    if (std::strcmp(s.large_image, "mode_online")     == 0 ||
        std::strcmp(s.large_image, "mode_challenge")  == 0)  return true;
    return std::strncmp(s.details, "Online Challenge - ", 19) == 0 ||
           std::strncmp(s.details, "Challenge - ",        12) == 0 ||
           std::strncmp(s.details, "Local Challenge",     15) == 0 ||
           contains_ascii_icase(s.details, "challenge") ||
           contains_ascii_icase(s.state, "challenge") ||
           contains_ascii_icase(s.large_image, "challenge") ||
           contains_ascii_icase(s.large_text, "challenge");
}

static bool is_playlist_payload(const JsbRpcStatePayload& s) {
    return std::strcmp(s.large_image, "mode_playlist") == 0 ||
           std::strncmp(s.details, "Playlist - ", 11) == 0;
}

static bool is_party_payload(const JsbRpcStatePayload& s) {
    return std::strcmp(s.large_image, "mode_party") == 0 ||
           std::strncmp(s.details, "Party Mode", 10) == 0;
}

enum class PayloadKind { None, Menu, Playlist, Story, Party, Challenge, Other };

static PayloadKind classify_payload_kind(const JsbRpcStatePayload& s) {
    if (is_menu_payload(s))      return PayloadKind::Menu;
    if (is_challenge_payload(s)) return PayloadKind::Challenge;
    if (std::strcmp(s.large_image,   "mode_playlist") == 0 ||
        std::strncmp(s.details, "Playlist - ", 11)   == 0)  return PayloadKind::Playlist;
    if (std::strcmp(s.large_image,   "mode_story")   == 0 ||
        std::strncmp(s.details, "Story Mode", 10)    == 0)  return PayloadKind::Story;
    if (std::strcmp(s.large_image,   "mode_party")   == 0 ||
        std::strncmp(s.details, "Party Mode", 10)    == 0)  return PayloadKind::Party;
    if (s.details[0] == '\0' && s.state[0] == '\0' &&
        s.large_image[0] == '\0' && s.small_image[0] == '\0')
        return PayloadKind::None;
    return PayloadKind::Other;
}

static bool can_refine_in_place(const JsbRpcStatePayload& prev,
                                const JsbRpcStatePayload& next) {
    const PayloadKind pk = classify_payload_kind(prev);
    const PayloadKind nk = classify_payload_kind(next);
    if (pk != nk) return false;
    return nk == PayloadKind::Playlist ||
           nk == PayloadKind::Story;
}

static void sync_ready_state(RpcRuntimeState* runtime) {
    if (!runtime) return;
    runtime->discord_ready = g_rpc_ready.load();
    runtime->ready_generation = g_rpc_ready_generation.load();
    runtime->last_ready_ms = g_rpc_last_ready_ms.load();
}

static void build_presence(const JsbRpcStatePayload& state,
                           DiscordRichPresence* presence,
                           std::string* details,
                           std::string* status,
                           std::string* large_image,
                           std::string* large_text,
                           std::string* small_image,
                           std::string* small_text,
                           std::string* party_id) {
    *details     = truncate_bytes(state.details,     127);
    *status      = truncate_bytes(state.state,       127);
    *large_image = truncate_bytes(state.large_image,  31);
    *large_text  = truncate_bytes(state.large_text,  127);
    *small_image = truncate_bytes(state.small_image,  31);
    *small_text  = truncate_bytes(state.small_text,  127);
    *party_id    = truncate_bytes(state.party_id,    127);

    std::memset(presence, 0, sizeof(*presence));
    presence->details        = details->empty()     ? nullptr : details->c_str();
    presence->state          = status->empty()      ? nullptr : status->c_str();
    presence->largeImageKey  = large_image->empty() ? nullptr : large_image->c_str();
    presence->largeImageText = large_text->empty()  ? nullptr : large_text->c_str();
    presence->smallImageKey  = small_image->empty() ? nullptr : small_image->c_str();
    presence->smallImageText = small_text->empty()  ? nullptr : small_text->c_str();
    presence->partyId        = party_id->empty()    ? nullptr : party_id->c_str();
    presence->partySize      = state.party_current > 0 ? state.party_current : 0;
    presence->partyMax       = state.party_max      > 0 ? state.party_max      : 0;
    presence->startTimestamp = state.start_timestamp;
    presence->endTimestamp   = state.end_timestamp;
    presence->instance       = state.instance != 0 ? 1 : 0;
}

static bool ensure_rpc_initialized(RpcRuntimeState* runtime) {
    if (!runtime) return false;
    if (runtime->initialized) return true;

    DiscordEventHandlers handlers{};
    handlers.ready        = on_ready;
    handlers.disconnected = on_disconnected;
    handlers.errored      = on_error;

    g_rpc_ready.store(false);
    g_rpc_ready_generation.store(0);
    g_rpc_last_ready_ms.store(0);
    Discord_Initialize(APP_ID, &handlers, 1, nullptr);
    runtime->initialized    = true;
    runtime->started_at_ms  = GetTickCount64();
    runtime->session_start_timestamp = static_cast<std::int64_t>(std::time(nullptr));

    Sleep(kInitSettleMs);
    for (int i = 0; i < kInitPumpPasses; ++i) {
        Discord_RunCallbacks();
        Sleep(kInitPumpSleepMs);
    }

    Sleep(kPostInitSettleMs);
    sync_ready_state(runtime);
    return true;
}

static void shutdown_rpc(RpcRuntimeState* runtime) {
    if (!runtime || !runtime->initialized) return;
    Discord_ClearPresence();
    Discord_RunCallbacks();
    Sleep(kCommitSettleMs);
    Discord_Shutdown();
    runtime->initialized       = false;
    runtime->presence_active   = false;
    runtime->have_applied_state = false;
    runtime->discord_ready     = false;
    runtime->pending_ready_reassert = false;
    runtime->ready_generation  = 0;
    runtime->applied_ready_generation = 0;
    runtime->session_start_timestamp = 0;
    runtime->last_ready_ms = 0;
    g_rpc_ready.store(false);
    g_rpc_ready_generation.store(0);
    g_rpc_last_ready_ms.store(0);
    std::memset(&runtime->applied_state, 0, sizeof(runtime->applied_state));
}

static bool commit_clear(RpcRuntimeState* runtime, const char* reason) {
    if (!runtime || !runtime->initialized) return false;
    if (!runtime->presence_active && !runtime->have_applied_state) {
        return true;
    }

    Discord_ClearPresence();
    Discord_RunCallbacks();
    Sleep(kCommitSettleMs);
    runtime->presence_active    = false;
    runtime->have_applied_state = false;
    runtime->pending_ready_reassert = false;
    runtime->applied_ready_generation = 0;
    std::memset(&runtime->applied_state, 0, sizeof(runtime->applied_state));
    return true;
}

static bool reassert_current_state_post_ready(RpcRuntimeState* runtime, std::uint64_t ready_generation) {
    if (!runtime || !runtime->initialized || !runtime->have_applied_state) return false;

    DiscordRichPresence presence{};
    std::string details, status, large_image, large_text, small_image, small_text, party_id;
    build_presence(runtime->applied_state, &presence,
                   &details, &status, &large_image, &large_text,
                   &small_image, &small_text, &party_id);

    Discord_UpdatePresence(&presence);
    pump_callbacks_brief("post_ready_reassert");
    Sleep(kCommitSettleMs);

    runtime->discord_ready = true;
    runtime->ready_generation = ready_generation;
    runtime->applied_ready_generation = ready_generation;
    runtime->pending_ready_reassert = false;
    runtime->last_ready_ms = g_rpc_last_ready_ms.load();
    runtime->presence_active = true;
    return true;
}

static void wait_for_ready_window(RpcRuntimeState* runtime,
                                  std::uint64_t seq,
                                  const char* details) {
    if (!runtime || runtime->discord_ready) return;


    const ULONGLONG deadline = GetTickCount64() + kStartupReadyWaitMs;
    while (GetTickCount64() < deadline) {
        Discord_RunCallbacks();
        sync_ready_state(runtime);
        if (runtime->discord_ready) {
            return;
        }
        Sleep(kReadyPollMs);
    }

    sync_ready_state(runtime);
}

static bool commit_state(RpcRuntimeState* runtime, const JsbRpcStatePayload& desired) {
    if (!runtime || !ensure_rpc_initialized(runtime)) return false;
    sync_ready_state(runtime);

    const JsbRpcStatePayload prev_applied   = runtime->applied_state;
    const bool had_previous                 = runtime->have_applied_state &&
                                              runtime->presence_active;
    JsbRpcStatePayload normalized = desired;
    if (normalized.start_timestamp == 0 && normalized.end_timestamp == 0) {
        if (runtime->session_start_timestamp == 0)
            runtime->session_start_timestamp = static_cast<std::int64_t>(std::time(nullptr));
        normalized.start_timestamp = runtime->session_start_timestamp;
    }

    if (runtime->have_applied_state && runtime->presence_active &&
        !runtime->pending_ready_reassert &&
        runtime->applied_ready_generation == runtime->ready_generation &&
        state_payload_equal(runtime->applied_state, normalized)) {
        return true;
    }

    const bool refine = had_previous && can_refine_in_place(prev_applied, normalized);

    const bool challenge_to_menu = had_previous &&
                                   is_challenge_payload(prev_applied) &&
                                   is_menu_payload(normalized);
    const bool playlist_to_menu = had_previous &&
                                  is_playlist_payload(prev_applied) &&
                                  is_menu_payload(normalized);
    const bool party_to_menu = had_previous &&
                               is_party_payload(prev_applied) &&
                               is_menu_payload(normalized);
    if (!refine) {
        if (runtime->presence_active || runtime->have_applied_state) {
            commit_clear(runtime, "pre_state_replace");
        } else {
            Discord_ClearPresence();
            Discord_RunCallbacks();
            Sleep(kCommitSettleMs);
        }
        if (challenge_to_menu || playlist_to_menu || party_to_menu) {
            const DWORD clear_settle_ms = challenge_to_menu
                ? kChallengeMenuClearSettleMs
                : playlist_to_menu
                    ? kPlaylistMenuClearSettleMs
                    : kPartyMenuClearSettleMs;
            const DWORD second_clear_settle_ms = challenge_to_menu
                ? kChallengeMenuSecondClearSettleMs
                : playlist_to_menu
                    ? kPlaylistMenuSecondClearSettleMs
                    : kPartyMenuSecondClearSettleMs;
            Sleep(clear_settle_ms);
            Discord_ClearPresence();
            Discord_RunCallbacks();
            Sleep(second_clear_settle_ms);
        }
    }

    const bool cold_start_commit = (runtime->commit_count == 0) && !refine;
    if (cold_start_commit && !runtime->discord_ready) {
        wait_for_ready_window(runtime,
                              static_cast<unsigned long long>(normalized.seq),
                              normalized.details);
    }

    if (!runtime->discord_ready) {
    }

    DiscordRichPresence presence{};
    std::string details, status, large_image, large_text, small_image, small_text, party_id;
    build_presence(normalized, &presence,
                   &details, &status, &large_image, &large_text,
                   &small_image, &small_text, &party_id);

    Discord_UpdatePresence(&presence);
    pump_callbacks_brief("post_update");
    Sleep(kCommitSettleMs);

    const bool strong_reassert = !refine || challenge_to_menu || playlist_to_menu || party_to_menu;
    if (strong_reassert) {
        if (challenge_to_menu || playlist_to_menu || party_to_menu) {
            const DWORD reassert_delay_ms = challenge_to_menu
                ? kChallengeMenuReassertDelayMs
                : playlist_to_menu
                    ? kPlaylistMenuReassertDelayMs
                    : kPartyMenuReassertDelayMs;
            Sleep(reassert_delay_ms);
        }
        Discord_UpdatePresence(&presence);
        pump_callbacks_brief("post_reassert");
        Sleep(kCommitSettleMs);
    }

    if (cold_start_commit && !runtime->discord_ready) {
        Sleep(kStartupColdReassertDelayMs);
        Discord_ClearPresence();
        Discord_RunCallbacks();
        Sleep(kCommitSettleMs);
        Discord_UpdatePresence(&presence);
        pump_callbacks_brief("startup_cold_reassert");
        Sleep(kCommitSettleMs);
    }

    runtime->applied_state      = normalized;
    runtime->have_applied_state = true;
    runtime->presence_active    = true;
    runtime->applied_ready_generation = runtime->discord_ready ? runtime->ready_generation : 0;
    runtime->pending_ready_reassert = !runtime->discord_ready;
    if (!runtime->discord_ready) {
    }
    runtime->commit_count      += 1;
    return true;
}

/* ------------------------------------------------------------------ */
/* Message queue                                                       */
/* ------------------------------------------------------------------ */
enum class InprocMsgKind { STATE, CLEAR, GOODBYE, STOP };

struct InprocMsg {
    InprocMsgKind kind;
    JsbRpcStatePayload  state;   /* STATE */
    JsbRpcClearPayload  clear;   /* CLEAR / GOODBYE */
};

static std::mutex              g_queue_mu;
static std::condition_variable g_queue_cv;
static std::deque<InprocMsg>   g_queue;
static std::thread             g_thread;
static std::atomic_bool        g_started{false};

static void sidecar_thread_main() {
    RpcRuntimeState runtime{};

    for (;;) {
        InprocMsg msg{};
        bool have_msg = false;
        {
            std::unique_lock<std::mutex> lk(g_queue_mu);
            g_queue_cv.wait_for(lk, std::chrono::milliseconds(kReadyPollMs), [] { return !g_queue.empty(); });
            if (!g_queue.empty()) {
                msg = g_queue.front();
                g_queue.pop_front();
                have_msg = true;
            }
        }

        Discord_RunCallbacks();
        sync_ready_state(&runtime);
        if (runtime.discord_ready && runtime.pending_ready_reassert &&
            runtime.have_applied_state &&
            runtime.ready_generation > runtime.applied_ready_generation) {
            reassert_current_state_post_ready(&runtime, runtime.ready_generation);
        }
        if (!have_msg) continue;

        switch (msg.kind) {

        case InprocMsgKind::STOP:
            commit_clear(&runtime, "inproc_stop");
            shutdown_rpc(&runtime);
            return;

        case InprocMsgKind::GOODBYE:
            commit_clear(&runtime, "goodbye");
            runtime.active_session_id = 0;
            runtime.commit_count      = 0;
            break;

        case InprocMsgKind::CLEAR:
            if (runtime.active_session_id == 0)
                runtime.active_session_id = msg.clear.session_id;
            commit_clear(&runtime, "pipe_clear");
            runtime.commit_count = 0;
            break;

        case InprocMsgKind::STATE: {
            if (runtime.active_session_id != 0 &&
                msg.state.session_id != runtime.active_session_id) {
                break;
            }
            if (runtime.active_session_id == 0)
                runtime.active_session_id = msg.state.session_id;
            commit_state(&runtime, msg.state);
            break;
        }

        } /* switch */
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
void inproc_sidecar_ensure_started() {
    if (g_started.exchange(true)) return;
    g_thread = std::thread(sidecar_thread_main);
}

void inproc_sidecar_stop() {
    if (!g_started.load()) return;

    InprocMsg msg{};
    msg.kind = InprocMsgKind::STOP;
    {
        std::lock_guard<std::mutex> lk(g_queue_mu);
        g_queue.push_back(msg);
    }
    g_queue_cv.notify_one();

    if (g_thread.joinable()) g_thread.join();
    g_started.store(false);
}

bool inproc_sidecar_push_state(const JsbRpcStatePayload& payload) {
    if (!g_started.load()) return false;
    InprocMsg msg{};
    msg.kind  = InprocMsgKind::STATE;
    msg.state = payload;
    {
        std::lock_guard<std::mutex> lk(g_queue_mu);
        g_queue.push_back(msg);
    }
    g_queue_cv.notify_one();
    return true;
}

bool inproc_sidecar_push_clear(const JsbRpcClearPayload& payload) {
    if (!g_started.load()) return false;
    InprocMsg msg{};
    msg.kind  = InprocMsgKind::CLEAR;
    msg.clear = payload;
    {
        std::lock_guard<std::mutex> lk(g_queue_mu);
        g_queue.push_back(msg);
    }
    g_queue_cv.notify_one();
    return true;
}

void inproc_sidecar_push_goodbye(const JsbRpcGoodbyePayload& payload) {
    if (!g_started.load()) return;
    InprocMsg msg{};
    msg.kind          = InprocMsgKind::GOODBYE;
    msg.clear.session_id = payload.session_id;
    msg.clear.seq        = payload.seq;
    {
        std::lock_guard<std::mutex> lk(g_queue_mu);
        g_queue.push_back(msg);
    }
    g_queue_cv.notify_one();
}
