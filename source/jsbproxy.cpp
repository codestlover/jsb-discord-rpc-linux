#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define DiscordVersion DiscordVersionType
#pragma pack(push, 8)
#include "discord_game_sdk.h"
#pragma pack(pop)
#undef DiscordVersion
#include "jsb_inproc_sidecar.h"

static constexpr std::int64_t APP_ID = 454665246536105996LL;
static constexpr int kInjectAfterTicks = 6;
static constexpr ULONGLONG kSteamPresenceSettleMs = 80;
static constexpr ULONGLONG kPlaylistOverviewSettleMs = 1500;
static constexpr ULONGLONG kPartyOverviewSettleMs = 1500;
static constexpr ULONGLONG kMenuModeOverviewGuardMs = 900;
static constexpr ULONGLONG kRegisterSteamSettleMs = 700;
static constexpr bool kEnableAutoMethodProbes = false;
static constexpr bool kEnableVerboseTickLogging = false;

static HMODULE g_self = nullptr;
static HMODULE g_real = nullptr;
static HANDLE g_worker_thread = nullptr;
static DWORD g_worker_thread_id = 0;
static std::atomic_bool g_shutdown{false};
static std::atomic_bool g_probe_hooks_installed{false};

using DiscordCreateFn =
    EDiscordResult(__cdecl*)(DiscordVersionType version,
                             DiscordCreateParams* params,
                             IDiscordCore** result);

using DiscordVersionFn = std::uint32_t(__cdecl*)();
using RustEhPersonalityFn = void(*)();

static DiscordCreateFn g_real_DiscordCreate = nullptr;
static DiscordVersionFn g_real_DiscordVersion = nullptr;
static RustEhPersonalityFn g_real_rust_eh_personality = nullptr;

/* ---------- API probe hook types ---------- */

using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
using LoadLibraryAFn = HMODULE(WINAPI*)(LPCSTR);
using LoadLibraryWFn = HMODULE(WINAPI*)(LPCWSTR);
using LoadLibraryExAFn = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using SteamSetRichPresenceFn = bool(__cdecl*)(void*, const char*, const char*);
using SteamClearRichPresenceFn = void(__cdecl*)(void*);
using SteamJoinLobbyFn = std::uint64_t(__cdecl*)(void*, std::uint64_t);
using SteamLeaveLobbyFn = void(__cdecl*)(void*, std::uint64_t);
using SteamSetLobbyDataFn = bool(__cdecl*)(void*, std::uint64_t, const char*, const char*);
using SteamGetLobbyDataFn = const char*(__cdecl*)(void*, std::uint64_t, const char*);
using SteamGetNumLobbyMembersFn = int(__cdecl*)(void*, std::uint64_t);
using SteamGetLobbyMemberLimitFn = int(__cdecl*)(void*, std::uint64_t);
using SteamGetLobbyMemberByIndexFn = std::uint64_t(__cdecl*)(void*, std::uint64_t, int);
using SteamGetLobbyOwnerFn = std::uint64_t(__cdecl*)(void*, std::uint64_t);
using SteamSetLobbyMemberDataFn = void(__cdecl*)(void*, std::uint64_t, const char*, const char*);
using SteamGetLobbyMemberDataFn = const char*(__cdecl*)(void*, std::uint64_t, std::uint64_t, const char*);

static GetProcAddressFn g_orig_GetProcAddress = nullptr;
static LoadLibraryAFn g_orig_LoadLibraryA = nullptr;
static LoadLibraryWFn g_orig_LoadLibraryW = nullptr;
static LoadLibraryExAFn g_orig_LoadLibraryExA = nullptr;
static LoadLibraryExWFn g_orig_LoadLibraryExW = nullptr;
static SteamSetRichPresenceFn g_orig_SteamSetRichPresence = nullptr;
static SteamClearRichPresenceFn g_orig_SteamClearRichPresence = nullptr;
static SteamJoinLobbyFn g_orig_SteamJoinLobby = nullptr;
static SteamLeaveLobbyFn g_orig_SteamLeaveLobby = nullptr;
static SteamSetLobbyDataFn g_orig_SteamSetLobbyData = nullptr;
static SteamGetLobbyDataFn g_orig_SteamGetLobbyData = nullptr;
static SteamGetNumLobbyMembersFn g_orig_SteamGetNumLobbyMembers = nullptr;
static SteamGetLobbyMemberLimitFn g_orig_SteamGetLobbyMemberLimit = nullptr;
static SteamGetLobbyMemberByIndexFn g_orig_SteamGetLobbyMemberByIndex = nullptr;
static SteamGetLobbyOwnerFn g_orig_SteamGetLobbyOwner = nullptr;
static SteamSetLobbyMemberDataFn g_orig_SteamSetLobbyMemberData = nullptr;
static SteamGetLobbyMemberDataFn g_orig_SteamGetLobbyMemberData = nullptr;

template <typename T>
static T proc_cast(FARPROC fp) {
    static_assert(std::is_pointer_v<T>, "proc_cast requires a function pointer type");
    return std::bit_cast<T>(fp);
}

template <typename T>
static FARPROC farproc_from_fn(T fn) {
    static_assert(std::is_pointer_v<T>, "farproc_from_fn requires a function pointer type");
    return std::bit_cast<FARPROC>(fn);
}

/* ---------- Proxy structs ---------- */

struct ProxyCore;
struct ProxyActivityManager {
    IDiscordActivityManager api; // must be first
    ProxyCore* owner;
};

using DiscordResultCallbackFn = void(DISCORD_API*)(void*, EDiscordResult);

struct PendingSyntheticCallback {
    void* callback_data;
    DiscordResultCallbackFn callback;
    EDiscordResult result;
    std::uint64_t generation;
    const char* source;
};

struct ProxyCore {
    IDiscordCore api; // must be first
    IDiscordCore* real;
    std::atomic_bool activity_sent;
    std::atomic_bool activity_pending;
    std::atomic_bool last_sent_menu_only;
    std::atomic_bool destroy_requested;
    std::atomic_int ticks;
    std::atomic_int last_sent_mode_kind;
    std::atomic_int last_menu_exit_source_mode_kind;
    std::atomic_ullong last_menu_sent_ms;
    std::atomic_ullong lifecycle_generation;
    std::atomic_ullong last_register_steam_ms;
    std::atomic_uint registered_steam_id;
    std::atomic_bool steam_registered_on_real;
    std::uint64_t sidecar_session_id;
    std::uint64_t sidecar_next_seq;
    ProxyActivityManager* activity_proxy;
};

struct SteamPresenceState {
    std::mutex mu;
    std::unordered_map<std::string, std::string> kv;
    bool seen{false};
    bool dirty{false};
    bool clear_requested{false};
    std::uint64_t revision{0};
    ULONGLONG last_change_ms{0};
};

struct SteamLobbyState {
    std::mutex mu;
    bool joined{false};
    bool dirty{false};
    std::uint64_t lobby_id{0};
    std::uint64_t owner_id{0};
    int member_count{0};
    int member_limit{0};
    std::unordered_map<std::string, std::string> data;
};

enum class TraceModeKind {
    Unknown = 0,
    Menu,
    Playlist,
    Challenge,
    Story,
    Party,
    Other,
};

static ProxyCore* g_proxy = nullptr;
static std::mutex g_synthetic_callbacks_mu;
static std::vector<PendingSyntheticCallback> g_synthetic_callbacks;
static const char* s(const char* p);
static void clear_synthetic_callbacks();
static bool is_steam_menu_marker_value(const char* value);
static bool is_menu_only_activity(const DiscordActivity& a);
static bool activity_is_game_menu_signal(const DiscordActivity* a);

static void clear_transition_retry_state(ProxyCore* proxy) {
    if (!proxy) return;
    proxy->last_menu_exit_source_mode_kind.store(static_cast<int>(TraceModeKind::Unknown));
    proxy->last_menu_sent_ms.store(0);
}

static void reset_proxy_core_state(ProxyCore* proxy) {
    if (!proxy) return;

    proxy->activity_sent.store(false);
    proxy->activity_pending.store(false);
    proxy->last_sent_menu_only.store(false);
    proxy->destroy_requested.store(false);
    proxy->ticks.store(0);
    proxy->lifecycle_generation.store(1);
    proxy->last_sent_mode_kind.store(static_cast<int>(TraceModeKind::Unknown));
    proxy->last_menu_exit_source_mode_kind.store(static_cast<int>(TraceModeKind::Unknown));
    proxy->last_menu_sent_ms.store(0);
    proxy->last_register_steam_ms.store(0);
    proxy->registered_steam_id.store(0);
    proxy->steam_registered_on_real.store(false);
    proxy->sidecar_session_id = 0;
    proxy->sidecar_next_seq = 1;
    clear_transition_retry_state(proxy);

    if (proxy->activity_proxy) {
        proxy->activity_proxy->owner = proxy;
    }
    clear_synthetic_callbacks();
}

static void clear_synthetic_callbacks() {
    std::size_t dropped = 0;
    {
        std::lock_guard<std::mutex> lock(g_synthetic_callbacks_mu);
        dropped = g_synthetic_callbacks.size();
        g_synthetic_callbacks.clear();
    }
    (void)dropped;
}

static void queue_synthetic_callback(ProxyCore* proxy,
                                     void* callback_data,
                                     DiscordResultCallbackFn callback,
                                     EDiscordResult result,
                                     const char* source) {
    if (!proxy || !callback) return;

    PendingSyntheticCallback entry{};
    entry.callback_data = callback_data;
    entry.callback = callback;
    entry.result = result;
    entry.generation = proxy->lifecycle_generation.load();
    entry.source = source;

    std::lock_guard<std::mutex> lock(g_synthetic_callbacks_mu);
    g_synthetic_callbacks.push_back(entry);
}

static void pump_synthetic_callbacks(ProxyCore* proxy, const char* reason) {
    if (!proxy) return;

    std::vector<PendingSyntheticCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(g_synthetic_callbacks_mu);
        if (g_synthetic_callbacks.empty()) return;
        callbacks.swap(g_synthetic_callbacks);
    }

    const auto current_generation = proxy->lifecycle_generation.load();
    std::size_t delivered = 0;
    std::size_t dropped = 0;
    for (const auto& entry : callbacks) {
        if (!entry.callback) continue;
        if (entry.generation != 0 && entry.generation != current_generation) {
            ++dropped;
            continue;
        }
        entry.callback(entry.callback_data, entry.result);
        ++delivered;
    }

    if (delivered != 0 || dropped != 0) {
    }
}

static void invalidate_real_steam_registration(ProxyCore* proxy) {
    if (!proxy) return;
    proxy->steam_registered_on_real.store(false);
}

static SteamPresenceState g_steam_presence;
static SteamLobbyState g_steam_lobby;

/* ---------- Logging ---------- */

static const char* s(const char* p) {
    return p ? p : "<null>";
}

/* ---------- Helpers ---------- */

static char lower_ascii(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

static bool contains_icase(const char* haystack, const char* needle) {
    if (!haystack || !needle || !*needle) return false;

    const size_t nh = std::strlen(haystack);
    const size_t nn = std::strlen(needle);
    if (nn > nh) return false;

    for (size_t i = 0; i + nn <= nh; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nn; ++j) {
            if (lower_ascii(haystack[i + j]) != lower_ascii(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

static std::string lower_copy(const std::string& in) {
    std::string out = in;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

static TraceModeKind classify_activity_mode(const DiscordActivity* activity) {
    if (!activity) return TraceModeKind::Unknown;
    if (is_menu_only_activity(*activity) || activity_is_game_menu_signal(activity)) {
        return TraceModeKind::Menu;
    }

    const std::string details = lower_copy(activity->details);
    const std::string state = lower_copy(activity->state);
    const std::string large_image = lower_copy(activity->assets.large_image);

    if (large_image == "mode_playlist" || details.rfind("playlist - ", 0) == 0) {
        return TraceModeKind::Playlist;
    }
    if (large_image == "mode_online" || large_image == "mode_challenge" ||
        details.find("challenge") != std::string::npos ||
        state.find("challenge") != std::string::npos) {
        return TraceModeKind::Challenge;
    }
    if (large_image == "mode_story" ||
        details.find("story") != std::string::npos ||
        state.find("story") != std::string::npos) {
        return TraceModeKind::Story;
    }
    if (large_image == "mode_party" ||
        details.find("party") != std::string::npos ||
        state.find("party") != std::string::npos) {
        return TraceModeKind::Party;
    }
    if (activity->details[0] != '\0' ||
        activity->state[0] != '\0' ||
        activity->assets.large_image[0] != '\0' ||
        activity->assets.small_image[0] != '\0') {
        return TraceModeKind::Other;
    }
    return TraceModeKind::Unknown;
}

static void* caller_pc() {
#if defined(__GNUC__)
    return __builtin_extract_return_addr(__builtin_return_address(0));
#else
    return _ReturnAddress();
#endif
}

static void module_name_from_handle(HMODULE mod, char* out, DWORD out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';

    if (!mod) {
        std::strncpy(out, "<null>", out_size - 1);
        out[out_size - 1] = '\0';
        return;
    }

    if (GetModuleFileNameA(mod, out, out_size) == 0) {
        std::strncpy(out, "<unknown>", out_size - 1);
        out[out_size - 1] = '\0';
    }
}

static void caller_module_name(void* addr, char* out, DWORD out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';

    HMODULE mod = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr),
            &mod)) {
        module_name_from_handle(mod, out, out_size);
        return;
    }

    std::strncpy(out, "<caller-unknown>", out_size - 1);
    out[out_size - 1] = '\0';
}

static bool interesting_module_name(const char* name) {
    if (!name) return false;

    return
        contains_icase(name, "discord") ||
        contains_icase(name, "steam") ||
        contains_icase(name, "gameassembly") ||
        contains_icase(name, "unityplayer") ||
        contains_icase(name, "baselib");
}

static bool load_real() {
    if (g_real) return true;

    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(g_self, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;

    char* slash = std::strrchr(path, '\\');
    if (slash) {
        std::strcpy(slash + 1, "discord_game_sdk.real.dll");
    } else {
        std::strcpy(path, "discord_game_sdk.real.dll");
    }

    g_real = LoadLibraryA(path);
    if (!g_real) {
        return false;
    }

    g_real_DiscordCreate =
        proc_cast<DiscordCreateFn>(GetProcAddress(g_real, "DiscordCreate"));
    g_real_DiscordVersion =
        proc_cast<DiscordVersionFn>(GetProcAddress(g_real, "DiscordVersion"));
    g_real_rust_eh_personality =
        proc_cast<RustEhPersonalityFn>(GetProcAddress(g_real, "rust_eh_personality"));


    return g_real_DiscordCreate && g_real_DiscordVersion;
}

/* forward declarations for probe hooks */
static FARPROC WINAPI hook_GetProcAddress(HMODULE module, LPCSTR proc);
static HMODULE WINAPI hook_LoadLibraryA(LPCSTR name);
static HMODULE WINAPI hook_LoadLibraryW(LPCWSTR name);
static HMODULE WINAPI hook_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags);
static HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags);
static void install_probe_hooks();

static std::uint64_t __cdecl hook_SteamAPI_ISteamMatchmaking_JoinLobby(void* self, std::uint64_t lobby);
static void __cdecl hook_SteamAPI_ISteamMatchmaking_LeaveLobby(void* self, std::uint64_t lobby);
static bool __cdecl hook_SteamAPI_ISteamMatchmaking_SetLobbyData(void* self, std::uint64_t lobby, const char* key, const char* value);
static const char* __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyData(void* self, std::uint64_t lobby, const char* key);
static int __cdecl hook_SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(void* self, std::uint64_t lobby);
static int __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit(void* self, std::uint64_t lobby);
static std::uint64_t __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex(void* self, std::uint64_t lobby, int index);
static std::uint64_t __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyOwner(void* self, std::uint64_t lobby);
static void __cdecl hook_SteamAPI_ISteamMatchmaking_SetLobbyMemberData(void* self, std::uint64_t lobby, const char* key, const char* value);
static const char* __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberData(void* self, std::uint64_t lobby, std::uint64_t member, const char* key);


/* ---------- Steam presence state ---------- */

static void steam_presence_set(const char* key, const char* value) {
    if (!key || !*key) return;

    std::lock_guard<std::mutex> lock(g_steam_presence.mu);
    g_steam_presence.seen = true;
    g_steam_presence.dirty = true;
    g_steam_presence.clear_requested = false;
    ++g_steam_presence.revision;
    g_steam_presence.last_change_ms = GetTickCount64();

    if (!value || !*value) {
        g_steam_presence.kv.erase(key);
    } else {
        g_steam_presence.kv[key] = value;
    }
}

static void steam_presence_clear_all() {
    std::lock_guard<std::mutex> lock(g_steam_presence.mu);
    g_steam_presence.seen = true;
    g_steam_presence.dirty = true;
    g_steam_presence.clear_requested = true;
    ++g_steam_presence.revision;
    g_steam_presence.last_change_ms = GetTickCount64();
    g_steam_presence.kv.clear();
}

static std::string steam_dump_locked(const SteamPresenceState& st) {
    std::string out;
    bool first = true;
    for (const auto& kv : st.kv) {
        if (!first) out += " | ";
        first = false;
        out += kv.first;
        out += '=';
        out += kv.second;
    }
    return out;
}

static void steam_lobby_join(std::uint64_t lobby) {
    std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
    g_steam_lobby.joined = true;
    g_steam_lobby.dirty = true;
    g_steam_lobby.lobby_id = lobby;
    if (g_steam_lobby.member_count <= 0) g_steam_lobby.member_count = 1;
}

static void steam_lobby_leave(std::uint64_t lobby) {
    std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
    if (g_steam_lobby.lobby_id == 0 || g_steam_lobby.lobby_id == lobby) {
        g_steam_lobby.joined = false;
        g_steam_lobby.dirty = true;
        g_steam_lobby.lobby_id = 0;
        g_steam_lobby.owner_id = 0;
        g_steam_lobby.member_count = 0;
        g_steam_lobby.member_limit = 0;
        g_steam_lobby.data.clear();
    }
}

static void steam_lobby_set_data(std::uint64_t lobby, const char* key, const char* value) {
    if (!key || !*key) return;
    std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
    if (lobby) g_steam_lobby.lobby_id = lobby;
    g_steam_lobby.joined = true;
    g_steam_lobby.dirty = true;
    if (!value || !*value) g_steam_lobby.data.erase(key);
    else g_steam_lobby.data[key] = value;
}

static void steam_lobby_set_member_count(std::uint64_t lobby, int count) {
    std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
    if (lobby) g_steam_lobby.lobby_id = lobby;
    g_steam_lobby.joined = true;
    g_steam_lobby.dirty = true;
    if (count >= 0) g_steam_lobby.member_count = count;
}

static void steam_lobby_set_member_limit(std::uint64_t lobby, int limit) {
    std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
    if (lobby) g_steam_lobby.lobby_id = lobby;
    g_steam_lobby.joined = true;
    g_steam_lobby.dirty = true;
    if (limit >= 0) g_steam_lobby.member_limit = limit;
}

static void steam_lobby_set_owner(std::uint64_t lobby, std::uint64_t owner) {
    std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
    if (lobby) g_steam_lobby.lobby_id = lobby;
    g_steam_lobby.joined = true;
    g_steam_lobby.dirty = true;
    g_steam_lobby.owner_id = owner;
}

static std::string find_exact_locked(const std::unordered_map<std::string, std::string>& kv,
                                     std::initializer_list<const char*> keys) {
    for (const char* key : keys) {
        auto it = kv.find(key);
        if (it != kv.end() && !it->second.empty()) {
            return it->second;
        }
    }
    return {};
}

static std::string find_fuzzy_locked(const std::unordered_map<std::string, std::string>& kv,
                                     std::initializer_list<const char*> name_fragments) {
    for (const auto& [k, v] : kv) {
        if (v.empty()) continue;
        std::string lk = lower_copy(k);
        for (const char* frag : name_fragments) {
            if (lk.find(lower_copy(frag)) != std::string::npos) {
                return v;
            }
        }
    }
    return {};
}

static int parse_int_safe(const std::string& s) {
    if (s.empty()) return 0;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str()) return 0;
    return (int)v;
}

static std::string join_nonempty(std::initializer_list<std::string> items, const char* sep) {
    std::string out;
    bool first = true;
    for (const auto& item : items) {
        if (item.empty()) continue;
        if (!first) out += sep;
        first = false;
        out += item;
    }
    return out;
}

static void copy_trunc(char* dst, size_t dst_size, const std::string& src) {
    if (!dst || dst_size == 0) return;
    std::strncpy(dst, src.c_str(), dst_size - 1);
    dst[dst_size - 1] = '\0';
}

static void push_unique_ptr(std::vector<void*>& items, void* value) {
    if (!value) return;
    if (std::find(items.begin(), items.end(), value) != items.end()) return;
    items.push_back(value);
}

enum class CaptureHookKind {
    JsbUpdatePresence,
    DiscordUpdatePresenceNative,
    GenericPresence,
};

enum class CapturePatchAction {
    Capture,
    Probe,
};

enum class CaptureTargetKind {
    Callsite,
    MethodEntry,
};

static const char* capture_hook_kind_name(CaptureHookKind kind) {
    switch (kind) {
        case CaptureHookKind::JsbUpdatePresence:
            return "JSBRichPresence::UpdatePresence";
        case CaptureHookKind::DiscordUpdatePresenceNative:
            return "DiscordRpc::UpdatePresenceNative";
        case CaptureHookKind::GenericPresence:
            return "GenericPresence";
    }
    return "Unknown";
}

static bool is_rel32_branch_opcode(unsigned char opcode) {
    return opcode == 0xE8 || opcode == 0xE9;
}

struct CallsitePatchSpec {
    std::string name;
    CaptureTargetKind target_kind{CaptureTargetKind::Callsite};
    std::uint32_t caller_rva{0};
    std::uint32_t callee_rva{0};
    std::vector<unsigned char> expected_call;
    std::string class_name;
    std::string method_name;
    std::vector<std::string> param_types;
    std::string return_type;
    bool have_method_argc{false};
    std::uint32_t method_argc{0};
    CaptureHookKind hook_kind{CaptureHookKind::JsbUpdatePresence};
    CapturePatchAction action{CapturePatchAction::Capture};
    bool suppress_original{false};
};

static bool read_file_bytes(const char* path, std::vector<unsigned char>& out) {
    out.clear();
    if (!path || !*path) return false;

    FILE* f = std::fopen(path, "rb");
    if (!f) return false;

    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    long size = std::ftell(f);
    if (size < 0) {
        std::fclose(f);
        return false;
    }
    if (std::fseek(f, 0, SEEK_SET) != 0) {
        std::fclose(f);
        return false;
    }

    out.resize(static_cast<size_t>(size));
    if (!out.empty()) {
        size_t n = std::fread(out.data(), 1, out.size(), f);
        if (n != out.size()) {
            std::fclose(f);
            out.clear();
            return false;
        }
    }

    std::fclose(f);
    return true;
}

static std::string read_text_file(const char* path) {
    std::vector<unsigned char> data;
    if (!read_file_bytes(path, data)) return {};
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}

static char hex_lower(unsigned value) {
    static constexpr char kHex[] = "0123456789abcdef";
    return kHex[value & 0xf];
}

static std::string bytes_to_hex(const unsigned char* data, size_t size) {
    std::string out;
    out.resize(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out[i * 2 + 0] = hex_lower(data[i] >> 4);
        out[i * 2 + 1] = hex_lower(data[i]);
    }
    return out;
}

static bool hex_value(char c, unsigned& out) {
    if (c >= '0' && c <= '9') {
        out = static_cast<unsigned>(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        out = static_cast<unsigned>(10 + c - 'a');
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        out = static_cast<unsigned>(10 + c - 'A');
        return true;
    }
    return false;
}

static bool parse_hex_bytes(std::string text, std::vector<unsigned char>& out) {
    out.clear();
    text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) {
        return std::isspace(c) || c == '_';
    }), text.end());

    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.erase(0, 2);
    }
    if ((text.size() & 1u) != 0) return false;

    out.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        unsigned hi = 0;
        unsigned lo = 0;
        if (!hex_value(text[i], hi) || !hex_value(text[i + 1], lo)) return false;
        out.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }
    return true;
}

static bool parse_u32_string(std::string text, std::uint32_t& out) {
    text.erase(std::remove_if(text.begin(), text.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    }), text.end());
    if (text.empty()) return false;

    int base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text.erase(0, 2);
        base = 16;
    }

    char* end = nullptr;
    unsigned long value = std::strtoul(text.c_str(), &end, base);
    if (!end || *end != '\0' || value > 0xffffffffUL) return false;
    out = static_cast<std::uint32_t>(value);
    return true;
}

struct Sha256State {
    std::uint64_t total_size{0};
    std::array<unsigned char, 64> buffer{};
    size_t buffer_size{0};
    std::array<std::uint32_t, 8> h{
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
};

static std::uint32_t rotr32(std::uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(Sha256State& st, const unsigned char* chunk) {
    static constexpr std::uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    std::uint32_t w[64]{};
    for (int i = 0; i < 16; ++i) {
        size_t o = static_cast<size_t>(i) * 4;
        w[i] = (static_cast<std::uint32_t>(chunk[o + 0]) << 24) |
               (static_cast<std::uint32_t>(chunk[o + 1]) << 16) |
               (static_cast<std::uint32_t>(chunk[o + 2]) << 8) |
               (static_cast<std::uint32_t>(chunk[o + 3]) << 0);
    }
    for (int i = 16; i < 64; ++i) {
        std::uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        std::uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = st.h[0];
    std::uint32_t b = st.h[1];
    std::uint32_t c = st.h[2];
    std::uint32_t d = st.h[3];
    std::uint32_t e = st.h[4];
    std::uint32_t f = st.h[5];
    std::uint32_t g = st.h[6];
    std::uint32_t h = st.h[7];

    for (int i = 0; i < 64; ++i) {
        std::uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        std::uint32_t ch = (e & f) ^ ((~e) & g);
        std::uint32_t temp1 = h + s1 + ch + k[i] + w[i];
        std::uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        std::uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    st.h[0] += a;
    st.h[1] += b;
    st.h[2] += c;
    st.h[3] += d;
    st.h[4] += e;
    st.h[5] += f;
    st.h[6] += g;
    st.h[7] += h;
}

static void sha256_update(Sha256State& st, const unsigned char* data, size_t size) {
    if (!data || size == 0) return;
    st.total_size += static_cast<std::uint64_t>(size);

    while (size > 0) {
        size_t take = std::min<size_t>(64 - st.buffer_size, size);
        std::memcpy(st.buffer.data() + st.buffer_size, data, take);
        st.buffer_size += take;
        data += take;
        size -= take;

        if (st.buffer_size == 64) {
            sha256_transform(st, st.buffer.data());
            st.buffer_size = 0;
        }
    }
}

static std::array<unsigned char, 32> sha256_final(Sha256State& st) {
    std::uint64_t bit_size = st.total_size * 8;

    st.buffer[st.buffer_size++] = 0x80;
    if (st.buffer_size > 56) {
        while (st.buffer_size < 64) st.buffer[st.buffer_size++] = 0;
        sha256_transform(st, st.buffer.data());
        st.buffer_size = 0;
    }
    while (st.buffer_size < 56) st.buffer[st.buffer_size++] = 0;
    for (int i = 7; i >= 0; --i) {
        st.buffer[st.buffer_size++] = static_cast<unsigned char>((bit_size >> (i * 8)) & 0xffu);
    }
    sha256_transform(st, st.buffer.data());

    std::array<unsigned char, 32> out{};
    for (size_t i = 0; i < st.h.size(); ++i) {
        out[i * 4 + 0] = static_cast<unsigned char>((st.h[i] >> 24) & 0xffu);
        out[i * 4 + 1] = static_cast<unsigned char>((st.h[i] >> 16) & 0xffu);
        out[i * 4 + 2] = static_cast<unsigned char>((st.h[i] >> 8) & 0xffu);
        out[i * 4 + 3] = static_cast<unsigned char>((st.h[i] >> 0) & 0xffu);
    }
    return out;
}

static std::string sha256_file_hex(const char* path) {
    std::vector<unsigned char> data;
    if (!read_file_bytes(path, data)) return {};
    Sha256State st;
    sha256_update(st, data.data(), data.size());
    auto digest = sha256_final(st);
    return bytes_to_hex(digest.data(), digest.size());
}

struct MiniJsonParser {
    const std::string& text;
    size_t pos{0};

    void skip_ws() {
        while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) ++pos;
    }

    bool consume(char c) {
        skip_ws();
        if (pos >= text.size() || text[pos] != c) return false;
        ++pos;
        return true;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (pos >= text.size() || text[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < text.size()) {
            char c = text[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= text.size()) return false;
                char esc = text[pos++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number_token(std::string& out) {
        skip_ws();
        size_t start = pos;
        if (pos < text.size() && (text[pos] == '-' || text[pos] == '+')) ++pos;
        while (pos < text.size()) {
            char c = text[pos];
            if ((c >= '0' && c <= '9') || c == 'x' || c == 'X' ||
                (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
                ++pos;
                continue;
            }
            break;
        }
        if (pos == start) return false;
        out.assign(text.data() + start, pos - start);
        return true;
    }

    bool skip_value() {
        skip_ws();
        if (pos >= text.size()) return false;
        char c = text[pos];
        if (c == '"') {
            std::string tmp;
            return parse_string(tmp);
        }
        if (c == '{') {
            ++pos;
            skip_ws();
            if (pos < text.size() && text[pos] == '}') {
                ++pos;
                return true;
            }
            while (pos < text.size()) {
                std::string key;
                if (!parse_string(key)) return false;
                if (!consume(':')) return false;
                if (!skip_value()) return false;
                skip_ws();
                if (pos < text.size() && text[pos] == '}') {
                    ++pos;
                    return true;
                }
                if (!consume(',')) return false;
            }
            return false;
        }
        if (c == '[') {
            ++pos;
            skip_ws();
            if (pos < text.size() && text[pos] == ']') {
                ++pos;
                return true;
            }
            while (pos < text.size()) {
                if (!skip_value()) return false;
                skip_ws();
                if (pos < text.size() && text[pos] == ']') {
                    ++pos;
                    return true;
                }
                if (!consume(',')) return false;
            }
            return false;
        }
        if (text.compare(pos, 4, "true") == 0) {
            pos += 4;
            return true;
        }
        if (text.compare(pos, 5, "false") == 0) {
            pos += 5;
            return true;
        }
        if (text.compare(pos, 4, "null") == 0) {
            pos += 4;
            return true;
        }
        std::string number;
        return parse_number_token(number);
    }
};

static std::string module_sibling_path(HMODULE mod, const char* filename) {
    if (!mod || !filename || !*filename) return {};

    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};

    char* slash = std::strrchr(path, '\\');
    if (slash) {
        std::strcpy(slash + 1, filename);
    } else {
        std::strcpy(path, filename);
    }
    return std::string(path);
}

static std::uint64_t generate_sidecar_session_id() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER now{};
    now.LowPart = ft.dwLowDateTime;
    now.HighPart = ft.dwHighDateTime;
    std::uint64_t value =
        (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^
        now.QuadPart ^
        0x6a73627273696465ULL;
    if (value == 0) {
        value = (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) | 1ULL;
    }
    return value;
}

static void ensure_sidecar_session(ProxyCore* proxy) {
    if (!proxy) return;
    inproc_sidecar_ensure_started();
    if (proxy->sidecar_session_id != 0) return;
    proxy->sidecar_session_id = generate_sidecar_session_id();
    proxy->sidecar_next_seq = 1;
}

static bool send_sidecar_state(ProxyCore* proxy,
                               const DiscordActivity& activity,
                               bool menu_only) {
    if (!proxy) return false;
    ensure_sidecar_session(proxy);

    JsbRpcStatePayload payload{};
    payload.session_id = proxy->sidecar_session_id;
    payload.seq = proxy->sidecar_next_seq++;
    copy_trunc(payload.details, sizeof(payload.details), s(activity.details));
    copy_trunc(payload.state, sizeof(payload.state), s(activity.state));
    copy_trunc(payload.large_image, sizeof(payload.large_image), s(activity.assets.large_image));
    copy_trunc(payload.large_text, sizeof(payload.large_text), s(activity.assets.large_text));
    copy_trunc(payload.small_image, sizeof(payload.small_image), s(activity.assets.small_image));
    copy_trunc(payload.small_text, sizeof(payload.small_text), s(activity.assets.small_text));
    copy_trunc(payload.party_id, sizeof(payload.party_id), s(activity.party.id));
    payload.party_current = activity.party.size.current_size;
    payload.party_max = activity.party.size.max_size;
    payload.start_timestamp = activity.timestamps.start;
    payload.end_timestamp = activity.timestamps.end;
    payload.instance = activity.instance ? 1 : 0;
    payload.menu_only = menu_only ? 1 : 0;
    return inproc_sidecar_push_state(payload);
}

static bool send_sidecar_clear(ProxyCore* proxy) {
    if (!proxy) return false;
    ensure_sidecar_session(proxy);

    JsbRpcClearPayload payload{};
    payload.session_id = proxy->sidecar_session_id;
    payload.seq = proxy->sidecar_next_seq++;
    return inproc_sidecar_push_clear(payload);
}

static void send_sidecar_goodbye(ProxyCore* proxy) {
    if (!proxy || proxy->sidecar_session_id == 0) return;

    JsbRpcGoodbyePayload payload{};
    payload.session_id = proxy->sidecar_session_id;
    payload.seq = proxy->sidecar_next_seq++;
    inproc_sidecar_push_goodbye(payload);
    proxy->sidecar_session_id = 0;
    proxy->sidecar_next_seq = 1;
}

static bool derive_metadata_path_from_gameassembly(const std::string& ga_path, std::string& out) {
    out.clear();
    if (ga_path.empty()) return false;

    size_t slash = ga_path.find_last_of("\\/");
    if (slash == std::string::npos) return false;
    std::string root = ga_path.substr(0, slash + 1);
    out = root + "JSB_Data\\il2cpp_data\\Metadata\\global-metadata.dat";
    return true;
}

static bool parse_target_map_kind(const std::string& in, CaptureHookKind& out) {
    if (in == "jsb_update_presence" || in == "JSBRichPresence::UpdatePresence") {
        out = CaptureHookKind::JsbUpdatePresence;
        return true;
    }
    if (in == "discord_update_presence_native" || in == "DiscordRpc::UpdatePresenceNative") {
        out = CaptureHookKind::DiscordUpdatePresenceNative;
        return true;
    }
    if (in == "generic_presence" || in == "GenericPresence") {
        out = CaptureHookKind::GenericPresence;
        return true;
    }
    return false;
}

static bool parse_target_patch_kind(const std::string& in, CaptureTargetKind& out) {
    std::string kind = lower_copy(in);
    if (kind.empty() || kind == "callsite") {
        out = CaptureTargetKind::Callsite;
        return true;
    }
    if (kind == "method_entry" || kind == "method") {
        out = CaptureTargetKind::MethodEntry;
        return true;
    }
    return false;
}

static bool parse_target_map_action(const std::string& in, CapturePatchAction& out) {
    std::string action = lower_copy(in);
    if (action == "capture") {
        out = CapturePatchAction::Capture;
        return true;
    }
    if (action == "probe") {
        out = CapturePatchAction::Probe;
        return true;
    }
    return false;
}

static bool parse_json_string_array(MiniJsonParser& p, std::vector<std::string>& out) {
    out.clear();
    if (!p.consume('[')) return false;
    p.skip_ws();
    if (p.pos < p.text.size() && p.text[p.pos] == ']') {
        ++p.pos;
        return true;
    }
    while (p.pos < p.text.size()) {
        std::string value;
        if (!p.parse_string(value)) return false;
        out.push_back(std::move(value));
        p.skip_ws();
        if (p.pos < p.text.size() && p.text[p.pos] == ']') {
            ++p.pos;
            return true;
        }
        if (!p.consume(',')) return false;
    }
    return false;
}

static bool parse_json_u32_or_string(MiniJsonParser& p, std::uint32_t& out) {
    p.skip_ws();
    if (p.pos >= p.text.size()) return false;
    std::string token;
    if (p.text[p.pos] == '"') {
        if (!p.parse_string(token)) return false;
    } else {
        if (!p.parse_number_token(token)) return false;
    }
    return parse_u32_string(token, out);
}

static bool parse_json_bool(MiniJsonParser& p, bool& out) {
    p.skip_ws();
    if (p.pos >= p.text.size()) return false;
    if (p.text.compare(p.pos, 4, "true") == 0) {
        p.pos += 4;
        out = true;
        return true;
    }
    if (p.text.compare(p.pos, 5, "false") == 0) {
        p.pos += 5;
        out = false;
        return true;
    }
    return false;
}

static bool parse_target_map_patch_object(MiniJsonParser& p, CallsitePatchSpec& out) {
    if (!p.consume('{')) return false;

    bool have_name = false;
    bool have_hook = false;
    out = CallsitePatchSpec{};

    p.skip_ws();
    if (p.pos < p.text.size() && p.text[p.pos] == '}') {
        ++p.pos;
        return false;
    }

    while (p.pos < p.text.size()) {
        std::string key;
        if (!p.parse_string(key)) return false;
        if (!p.consume(':')) return false;

        if (key == "name") {
            have_name = p.parse_string(out.name);
            if (!have_name) return false;
        } else if (key == "target_kind") {
            std::string kind;
            if (!p.parse_string(kind)) return false;
            if (!parse_target_patch_kind(kind, out.target_kind)) return false;
        } else if (key == "caller_rva") {
            if (!parse_json_u32_or_string(p, out.caller_rva)) return false;
        } else if (key == "callee_rva") {
            if (!parse_json_u32_or_string(p, out.callee_rva)) return false;
        } else if (key == "expected_call_hex" || key == "expected_site_hex") {
            std::string hex;
            if (!p.parse_string(hex)) return false;
            if (!hex.empty() && !parse_hex_bytes(hex, out.expected_call)) return false;
        } else if (key == "class_name") {
            if (!p.parse_string(out.class_name)) return false;
        } else if (key == "method_name") {
            if (!p.parse_string(out.method_name)) return false;
        } else if (key == "argc") {
            out.have_method_argc = parse_json_u32_or_string(p, out.method_argc);
            if (!out.have_method_argc) return false;
        } else if (key == "param_types") {
            if (!parse_json_string_array(p, out.param_types)) return false;
        } else if (key == "return_type") {
            if (!p.parse_string(out.return_type)) return false;
        } else if (key == "hook") {
            std::string hook;
            if (!p.parse_string(hook)) return false;
            have_hook = parse_target_map_kind(hook, out.hook_kind);
            if (!have_hook) return false;
        } else if (key == "action") {
            std::string action;
            if (!p.parse_string(action)) return false;
            if (!parse_target_map_action(action, out.action)) return false;
        } else if (key == "suppress_original") {
            if (!parse_json_bool(p, out.suppress_original)) return false;
        } else {
            if (!p.skip_value()) return false;
        }

        p.skip_ws();
        if (p.pos < p.text.size() && p.text[p.pos] == '}') {
            ++p.pos;
            break;
        }
        if (!p.consume(',')) return false;
    }

    const bool have_callsite = out.caller_rva != 0 && out.callee_rva != 0;
    const bool have_method = !out.class_name.empty() && !out.method_name.empty();
    if (!have_name || !have_hook) return false;
    if (out.target_kind == CaptureTargetKind::Callsite) return have_callsite;
    return have_method;
}

static bool parse_target_map_json(const std::string& text,
                                  std::string& gameassembly_sha256,
                                  std::string& metadata_sha256,
                                  std::vector<CallsitePatchSpec>& patches) {
    gameassembly_sha256.clear();
    metadata_sha256.clear();
    patches.clear();

    MiniJsonParser p{text};
    if (!p.consume('{')) return false;

    while (p.pos < p.text.size()) {
        p.skip_ws();
        if (p.pos < p.text.size() && p.text[p.pos] == '}') {
            ++p.pos;
            break;
        }

        std::string key;
        if (!p.parse_string(key)) return false;
        if (!p.consume(':')) return false;

        if (key == "gameassembly_sha256") {
            if (!p.parse_string(gameassembly_sha256)) return false;
        } else if (key == "global_metadata_sha256") {
            if (!p.parse_string(metadata_sha256)) return false;
        } else if (key == "patches") {
            if (!p.consume('[')) return false;
            p.skip_ws();
            if (p.pos < p.text.size() && p.text[p.pos] == ']') {
                ++p.pos;
            } else {
                while (p.pos < p.text.size()) {
                    CallsitePatchSpec patch;
                    if (!parse_target_map_patch_object(p, patch)) return false;
                    patches.push_back(std::move(patch));
                    p.skip_ws();
                    if (p.pos < p.text.size() && p.text[p.pos] == ']') {
                        ++p.pos;
                        break;
                    }
                    if (!p.consume(',')) return false;
                }
            }
        } else {
            if (!p.skip_value()) return false;
        }

        p.skip_ws();
        if (p.pos < p.text.size() && p.text[p.pos] == '}') {
            ++p.pos;
            break;
        }
        if (!p.consume(',')) return false;
    }

    gameassembly_sha256 = lower_copy(gameassembly_sha256);
    metadata_sha256 = lower_copy(metadata_sha256);
    return !gameassembly_sha256.empty() && !metadata_sha256.empty();
}


/* ---------- IL2CPP internal rich presence bridge ---------- */

struct Il2CppBridge {
    HMODULE ga{nullptr};
    bool resolved{false};
    bool scanned{false};
    std::mutex mu;

    using domain_get_t = void* (*)();
    using domain_get_assemblies_t = const void** (*)(void*, size_t*);
    using assembly_get_image_t = const void* (*)(const void*);
    using image_get_name_t = const char* (*)(const void*);
    using image_get_class_count_t = size_t (*)(const void*);
    using image_get_class_t = void* (*)(const void*, size_t);
    using class_get_name_t = const char* (*)(void*);
    using class_get_namespace_t = const char* (*)(void*);
    using class_get_parent_t = void* (*)(void*);
    using class_get_element_class_t = void* (*)(void*);
    using array_length_t = uintptr_t (*)(void*);
    using class_get_fields_t = void* (*)(void*, void**);
    using class_get_methods_t = void* (*)(void*, void**);
    using method_get_name_t = const char* (*)(void*);
    using method_get_param_t = const void* (*)(void*, uint32_t);
    using method_get_param_count_t = uint32_t (*)(void*);
    using method_get_return_type_t = const void* (*)(void*);
    using method_get_flags_t = uint32_t (*)(void*, uint32_t*);
    using method_get_class_t = void* (*)(void*);
    using field_get_name_t = const char* (*)(void*);
    using field_get_flags_t = uint32_t (*)(void*);
    using field_get_type_t = const void* (*)(void*);
    using class_from_type_t = void* (*)(const void*);
    using field_static_get_value_t = void (*)(void*, void*);
    using field_get_value_t = void (*)(void*, void*, void*);
    using string_length_t = int32_t (*)(void*);
    using string_chars_t = const wchar_t* (*)(void*);
    using is_vm_thread_t = bool (*)();

    domain_get_t domain_get{nullptr};
    domain_get_assemblies_t domain_get_assemblies{nullptr};
    assembly_get_image_t assembly_get_image{nullptr};
    image_get_name_t image_get_name{nullptr};
    image_get_class_count_t image_get_class_count{nullptr};
    image_get_class_t image_get_class{nullptr};
    class_get_name_t class_get_name{nullptr};
    class_get_namespace_t class_get_namespace{nullptr};
    class_get_parent_t class_get_parent{nullptr};
    class_get_element_class_t class_get_element_class{nullptr};
    array_length_t array_length{nullptr};
    class_get_fields_t class_get_fields{nullptr};
    class_get_methods_t class_get_methods{nullptr};
    method_get_name_t method_get_name{nullptr};
    method_get_param_t method_get_param{nullptr};
    method_get_param_count_t method_get_param_count{nullptr};
    method_get_return_type_t method_get_return_type{nullptr};
    method_get_flags_t method_get_flags{nullptr};
    method_get_class_t method_get_class{nullptr};
    field_get_name_t field_get_name{nullptr};
    field_get_flags_t field_get_flags{nullptr};
    field_get_type_t field_get_type{nullptr};
    class_from_type_t class_from_type{nullptr};
    field_static_get_value_t field_static_get_value{nullptr};
    field_get_value_t field_get_value{nullptr};
    string_length_t string_length{nullptr};
    string_chars_t string_chars{nullptr};
    is_vm_thread_t is_vm_thread{nullptr};

    void* class_discord_rpc{nullptr};
    void* class_discord_rich_presence{nullptr};
    void* class_meta_rich{nullptr};
    void* class_rich_presence{nullptr};
    void* class_rich_presence_struct{nullptr};
    void* class_jsb_rich{nullptr};

    void* field_discord_presence{nullptr};
    void* field_jsb_song_playing{nullptr};
    void* field_meta_mode_details{nullptr};
    void* field_meta_small_image{nullptr};
    void* field_meta_small_image_desc{nullptr};
    void* field_meta_large_image{nullptr};
    void* field_meta_large_image_desc{nullptr};
    void* field_meta_party_id{nullptr};
    void* field_meta_party_size{nullptr};
    void* field_meta_party_max{nullptr};

    void* method_jsb_update_presence{nullptr};
    void* method_discord_update_native{nullptr};

    std::vector<void*> static_discord_candidates;
    std::vector<void*> static_jsb_candidates;
    std::vector<void*> static_meta_candidates;
    std::vector<void*> static_hero_candidates;
    std::unordered_map<std::string, void*> jsb_icon_static_fields;
    std::unordered_set<void*> hero_classes;
    std::unordered_set<void*> known_classes;
};

struct InternalPresenceState {
    std::mutex mu;
    bool valid{false};
    std::string mode_details;
    std::string small_image;
    std::string small_image_desc;
    std::string large_image;
    std::string large_image_desc;
    std::string party_id;
    int party_size{0};
    int party_max{0};
    std::string song_playing;
    std::unordered_map<std::string, std::string> icon_ids;
};

struct HeroSelectionSnapshot {
    bool found{false};
    int player_shape_id{-1};
    std::string source_label;
    std::string source_class;
};

struct HeroSelectionState {
    std::mutex mu;
    bool valid{false};
    int player_shape_id{-1};
    std::string source_label;
    std::string source_class;
};

struct MetaPresenceSnapshot {
    bool found_fields{false};
    void* source_obj{nullptr};
    std::string source_label;
    std::string source_class;
    std::string mode_details;
    std::string small_image;
    std::string small_image_desc;
    std::string large_image;
    std::string large_image_desc;
    std::string party_id;
    int party_size{0};
    int party_max{0};
};

struct DiscoveredMethodInfo {
    void* method{nullptr};
    void* klass{nullptr};
    void* slot0{nullptr};
    std::string class_name;
    std::string method_name;
    std::vector<std::string> param_types;
    std::string return_type;
    std::uint32_t argc{0};
    std::uint32_t flags{0};
};

static Il2CppBridge g_il2cpp;
static InternalPresenceState g_internal_presence;
static HeroSelectionState g_hero_selection;

#if defined(_WIN64)
#define HOOKCALL
#else
#define HOOKCALL __fastcall
#endif

struct InstalledCallsitePatch {
    std::string name;
    void* caller{nullptr};
    void* relay{nullptr};
    void* callee{nullptr};
    unsigned char site_opcode{0};
    CaptureHookKind hook_kind{CaptureHookKind::JsbUpdatePresence};
    CapturePatchAction action{CapturePatchAction::Capture};
    bool suppress_original{false};
};

static bool should_suppress_original_call(const InstalledCallsitePatch* patch) {
    if (!patch) return false;
    return patch->suppress_original;
}

static bool patch_requires_suppression(const CallsitePatchSpec& patch) {
    return patch.target_kind == CaptureTargetKind::Callsite &&
           patch.hook_kind == CaptureHookKind::DiscordUpdatePresenceNative;
}

struct InstalledMethodEntryHook {
    std::string name;
    std::string class_name;
    std::string method_name;
    std::string return_type;
    std::vector<std::string> param_types;
    std::uint32_t argc{0};
    std::uint32_t flags{0};
    void* method{nullptr};
    void* target{nullptr};
    unsigned char original_byte{0};
    CapturePatchAction action{CapturePatchAction::Probe};
    CaptureHookKind hook_kind{CaptureHookKind::JsbUpdatePresence};
    bool auto_selected{false};
};

struct PendingMethodInvocation {
    InstalledMethodEntryHook* hook{nullptr};
    void* return_addr{nullptr};
    void* self{nullptr};
    void* arg1{nullptr};
    void* arg2{nullptr};
    void* arg3{nullptr};
};

struct ReturnBreakpointSite {
    void* addr{nullptr};
    unsigned char original_byte{0};
    std::size_t refcount{0};
};

enum class PendingSingleStepKind {
    None,
    RearmMethodEntry,
    RearmReturnSite,
};

struct PendingSingleStepState {
    PendingSingleStepKind kind{PendingSingleStepKind::None};
    void* addr{nullptr};
    unsigned char original_byte{0};
    bool rearm{false};
};

struct TargetMapState {
    std::mutex mu;
    bool attempted{false};
    bool loaded{false};
    bool hashes_match{false};
    bool patches_installed{false};
    std::string map_path;
    std::string gameassembly_path;
    std::string metadata_path;
    std::string expected_gameassembly_sha256;
    std::string expected_metadata_sha256;
    std::string actual_gameassembly_sha256;
    std::string actual_metadata_sha256;
    std::vector<CallsitePatchSpec> patches;
    std::vector<std::unique_ptr<InstalledCallsitePatch>> installed;
    std::vector<DiscoveredMethodInfo> discovered_methods;
};

static TargetMapState g_target_map;

static bool load_target_map_once();
static void install_target_map_patches();
static void HOOKCALL callsite_patch_dispatch(InstalledCallsitePatch* patch, void* self, void* arg1);
static void install_method_entry_hooks();
static void il2cpp_refresh_snapshot(const char* reason);

struct MethodHookState {
    std::mutex mu;
    bool veh_installed{false};
    bool inventory_logged{false};
    bool auto_probes_installed{false};
    void* veh_handle{nullptr};
    std::vector<std::unique_ptr<InstalledMethodEntryHook>> installed;
    std::unordered_map<void*, InstalledMethodEntryHook*> by_target;
    std::unordered_map<void*, ReturnBreakpointSite> return_sites;
    std::unordered_map<DWORD, std::vector<PendingMethodInvocation>> pending_by_thread;
    std::unordered_map<DWORD, PendingSingleStepState> single_step_by_thread;
};

static MethodHookState g_method_hooks;


static std::string utf16_to_utf8(const wchar_t* data, int len) {
    if (!data || len <= 0) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, data, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, data, len, out.data(), needed, nullptr, nullptr);
    return out;
}

static std::string il2cpp_string_to_utf8(void* s) {
    if (!s || !g_il2cpp.string_length || !g_il2cpp.string_chars) return {};
    int32_t len = g_il2cpp.string_length(s);
    const wchar_t* chars = g_il2cpp.string_chars(s);
    return utf16_to_utf8(chars, len);
}

static void* resolve_ga(const char* name) {
    return g_il2cpp.ga ? reinterpret_cast<void*>(GetProcAddress(g_il2cpp.ga, name)) : nullptr;
}

static bool load_target_map_once() {
    std::lock_guard<std::mutex> lock(g_target_map.mu);
    if (g_target_map.attempted) return g_target_map.loaded && g_target_map.hashes_match;
    g_target_map.attempted = true;

    if (!g_il2cpp.ga) {
        return false;
    }

    g_target_map.map_path = module_sibling_path(g_self, "jsbproxy.il2cpp-map.json");
    if (g_target_map.map_path.empty()) {
        return false;
    }

    std::string text = read_text_file(g_target_map.map_path.c_str());
    if (text.empty()) {
        return false;
    }

    std::vector<CallsitePatchSpec> patches;
    if (!parse_target_map_json(text,
                               g_target_map.expected_gameassembly_sha256,
                               g_target_map.expected_metadata_sha256,
                               patches)) {
        return false;
    }

    char ga_path[MAX_PATH];
    DWORD ga_n = GetModuleFileNameA(g_il2cpp.ga, ga_path, MAX_PATH);
    if (ga_n == 0 || ga_n >= MAX_PATH) {
        return false;
    }
    g_target_map.gameassembly_path.assign(ga_path, ga_n);
    if (!derive_metadata_path_from_gameassembly(g_target_map.gameassembly_path, g_target_map.metadata_path)) {
        return false;
    }

    g_target_map.actual_gameassembly_sha256 = sha256_file_hex(g_target_map.gameassembly_path.c_str());
    g_target_map.actual_metadata_sha256 = sha256_file_hex(g_target_map.metadata_path.c_str());
    if (g_target_map.actual_gameassembly_sha256.empty() || g_target_map.actual_metadata_sha256.empty()) {
        return false;
    }

    if (g_target_map.actual_gameassembly_sha256 != g_target_map.expected_gameassembly_sha256 ||
        g_target_map.actual_metadata_sha256 != g_target_map.expected_metadata_sha256) {
        return false;
    }

    g_target_map.patches = std::move(patches);
    g_target_map.loaded = true;
    g_target_map.hashes_match = true;
    return true;
}

static bool il2cpp_resolve() {
    std::lock_guard<std::mutex> lock(g_il2cpp.mu);
    if (g_il2cpp.resolved) return true;

    g_il2cpp.ga = GetModuleHandleA("GameAssembly.dll");
    if (!g_il2cpp.ga) return false;

    g_il2cpp.domain_get = reinterpret_cast<Il2CppBridge::domain_get_t>(resolve_ga("il2cpp_domain_get"));
    g_il2cpp.domain_get_assemblies = reinterpret_cast<Il2CppBridge::domain_get_assemblies_t>(resolve_ga("il2cpp_domain_get_assemblies"));
    g_il2cpp.assembly_get_image = reinterpret_cast<Il2CppBridge::assembly_get_image_t>(resolve_ga("il2cpp_assembly_get_image"));
    g_il2cpp.image_get_name = reinterpret_cast<Il2CppBridge::image_get_name_t>(resolve_ga("il2cpp_image_get_name"));
    g_il2cpp.image_get_class_count = reinterpret_cast<Il2CppBridge::image_get_class_count_t>(resolve_ga("il2cpp_image_get_class_count"));
    g_il2cpp.image_get_class = reinterpret_cast<Il2CppBridge::image_get_class_t>(resolve_ga("il2cpp_image_get_class"));
    g_il2cpp.class_get_name = reinterpret_cast<Il2CppBridge::class_get_name_t>(resolve_ga("il2cpp_class_get_name"));
    g_il2cpp.class_get_namespace = reinterpret_cast<Il2CppBridge::class_get_namespace_t>(resolve_ga("il2cpp_class_get_namespace"));
    g_il2cpp.class_get_parent = reinterpret_cast<Il2CppBridge::class_get_parent_t>(resolve_ga("il2cpp_class_get_parent"));
    g_il2cpp.class_get_element_class = reinterpret_cast<Il2CppBridge::class_get_element_class_t>(resolve_ga("il2cpp_class_get_element_class"));
    g_il2cpp.array_length = reinterpret_cast<Il2CppBridge::array_length_t>(resolve_ga("il2cpp_array_length"));
    g_il2cpp.class_get_fields = reinterpret_cast<Il2CppBridge::class_get_fields_t>(resolve_ga("il2cpp_class_get_fields"));
    g_il2cpp.class_get_methods = reinterpret_cast<Il2CppBridge::class_get_methods_t>(resolve_ga("il2cpp_class_get_methods"));
    g_il2cpp.method_get_name = reinterpret_cast<Il2CppBridge::method_get_name_t>(resolve_ga("il2cpp_method_get_name"));
    g_il2cpp.method_get_param = reinterpret_cast<Il2CppBridge::method_get_param_t>(resolve_ga("il2cpp_method_get_param"));
    g_il2cpp.method_get_param_count = reinterpret_cast<Il2CppBridge::method_get_param_count_t>(resolve_ga("il2cpp_method_get_param_count"));
    g_il2cpp.method_get_return_type = reinterpret_cast<Il2CppBridge::method_get_return_type_t>(resolve_ga("il2cpp_method_get_return_type"));
    g_il2cpp.method_get_flags = reinterpret_cast<Il2CppBridge::method_get_flags_t>(resolve_ga("il2cpp_method_get_flags"));
    g_il2cpp.method_get_class = reinterpret_cast<Il2CppBridge::method_get_class_t>(resolve_ga("il2cpp_method_get_class"));
    g_il2cpp.field_get_name = reinterpret_cast<Il2CppBridge::field_get_name_t>(resolve_ga("il2cpp_field_get_name"));
    g_il2cpp.field_get_flags = reinterpret_cast<Il2CppBridge::field_get_flags_t>(resolve_ga("il2cpp_field_get_flags"));
    g_il2cpp.field_get_type = reinterpret_cast<Il2CppBridge::field_get_type_t>(resolve_ga("il2cpp_field_get_type"));
    g_il2cpp.class_from_type = reinterpret_cast<Il2CppBridge::class_from_type_t>(resolve_ga("il2cpp_class_from_type"));
    g_il2cpp.field_static_get_value = reinterpret_cast<Il2CppBridge::field_static_get_value_t>(resolve_ga("il2cpp_field_static_get_value"));
    g_il2cpp.field_get_value = reinterpret_cast<Il2CppBridge::field_get_value_t>(resolve_ga("il2cpp_field_get_value"));
    g_il2cpp.string_length = reinterpret_cast<Il2CppBridge::string_length_t>(resolve_ga("il2cpp_string_length"));
    g_il2cpp.string_chars = reinterpret_cast<Il2CppBridge::string_chars_t>(resolve_ga("il2cpp_string_chars"));
    g_il2cpp.is_vm_thread = reinterpret_cast<Il2CppBridge::is_vm_thread_t>(resolve_ga("il2cpp_is_vm_thread"));

    g_il2cpp.resolved = g_il2cpp.domain_get && g_il2cpp.domain_get_assemblies &&
                        g_il2cpp.assembly_get_image && g_il2cpp.image_get_name &&
                        g_il2cpp.image_get_class_count && g_il2cpp.image_get_class &&
                        g_il2cpp.class_get_name && g_il2cpp.class_get_namespace &&
                        g_il2cpp.class_get_parent &&
                        g_il2cpp.class_get_element_class && g_il2cpp.array_length &&
                        g_il2cpp.class_get_fields && g_il2cpp.class_get_methods &&
                        g_il2cpp.method_get_name && g_il2cpp.method_get_param &&
                        g_il2cpp.method_get_param_count && g_il2cpp.method_get_return_type &&
                        g_il2cpp.method_get_flags && g_il2cpp.method_get_class &&
                        g_il2cpp.field_get_name &&
                        g_il2cpp.field_get_flags && g_il2cpp.field_get_type &&
                        g_il2cpp.class_from_type && g_il2cpp.field_static_get_value &&
                        g_il2cpp.field_get_value && g_il2cpp.string_length && g_il2cpp.string_chars;

    if (g_il2cpp.resolved) {
        load_target_map_once();
    }
    return g_il2cpp.resolved;
}

static std::string class_name_of_type(const void* type) {
    if (!type || !g_il2cpp.class_from_type || !g_il2cpp.class_get_name) return {};
    void* cls = g_il2cpp.class_from_type(type);
    if (!cls) return {};
    const char* n = g_il2cpp.class_get_name(cls);
    return n ? std::string(n) : std::string();
}

static bool string_eq_icase(const std::string& a, const std::string& b) {
    return lower_copy(a) == lower_copy(b);
}

static std::string il2cpp_method_return_type_name(void* method) {
    if (!method || !g_il2cpp.method_get_return_type) return {};
    return class_name_of_type(g_il2cpp.method_get_return_type(method));
}

static std::vector<std::string> il2cpp_method_param_type_names(void* method, std::uint32_t argc) {
    std::vector<std::string> out;
    if (!method || !g_il2cpp.method_get_param) return out;
    out.reserve(argc);
    for (std::uint32_t i = 0; i < argc; ++i) {
        out.push_back(class_name_of_type(g_il2cpp.method_get_param(method, i)));
    }
    return out;
}

static bool il2cpp_method_matches_signature(const DiscoveredMethodInfo& info, const CallsitePatchSpec& spec) {
    if (!string_eq_icase(info.class_name, spec.class_name) || info.method_name != spec.method_name) return false;
    if (spec.have_method_argc && info.argc != spec.method_argc) return false;
    if (!spec.return_type.empty() && !string_eq_icase(info.return_type, spec.return_type)) return false;
    if (!spec.param_types.empty()) {
        if (spec.param_types.size() != info.param_types.size()) return false;
        for (size_t i = 0; i < spec.param_types.size(); ++i) {
            if (!string_eq_icase(info.param_types[i], spec.param_types[i])) return false;
        }
    }
    return true;
}

static bool class_should_inventory_methods(const std::string& class_name) {
    return class_name == "DiscordRpc" || contains_icase(class_name.c_str(), "Presence");
}

static bool method_name_contains_any(const std::string& method_name, std::initializer_list<const char*> patterns) {
    for (const char* pattern : patterns) {
        if (contains_icase(method_name.c_str(), pattern)) return true;
    }
    return false;
}

static bool method_should_auto_probe(const DiscoveredMethodInfo& info) {
    if (!info.slot0) return false;
    if (info.class_name == "DiscordRpc") {
        return method_name_contains_any(info.method_name, {"Presence"});
    }
    if (contains_icase(info.class_name.c_str(), "Presence")) {
        if (info.method_name == ".ctor") return true;
        return method_name_contains_any(info.method_name, {"Presence", "Hero", "Build", "Create", "Refresh", "Update"});
    }
    return false;
}

static void* il2cpp_method_slot0_pointer(void* method) {
    return method ? *reinterpret_cast<void**>(method) : nullptr;
}

static bool pointer_readable(void* p) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    DWORD prot = mbi.Protect & 0xff;
    if (prot == PAGE_NOACCESS || prot == PAGE_EXECUTE) return false;
    if (mbi.Protect & PAGE_GUARD) return false;
    return true;
}

static bool pointer_executable(void* p) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & PAGE_GUARD) return false;
    DWORD prot = mbi.Protect & 0xff;
    return prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ ||
           prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
}

static bool il2cpp_class_is_known(void* cls) {
    if (!cls) return false;
    std::lock_guard<std::mutex> lock(g_il2cpp.mu);
    return g_il2cpp.known_classes.find(cls) != g_il2cpp.known_classes.end();
}

static void* normalize_il2cpp_object_ptr(void* obj) {
    if (!pointer_readable(obj)) return nullptr;

    auto class_at = [](void* candidate) -> void* {
        if (!candidate || !pointer_readable(candidate)) return nullptr;
        void* cls = *reinterpret_cast<void**>(candidate);
        return il2cpp_class_is_known(cls) ? cls : nullptr;
    };

    if (class_at(obj)) return obj;

    unsigned char* bytes = static_cast<unsigned char*>(obj);
    constexpr ptrdiff_t kHeaderDeltas[] = {-0x10, -0x8};
    for (ptrdiff_t delta : kHeaderDeltas) {
        void* candidate = bytes + delta;
        if (class_at(candidate)) return candidate;
    }
    return nullptr;
}

static bool resolve_managed_object(void* obj, void* cls_hint, void** out_obj, void** out_cls) {
    if (out_obj) *out_obj = nullptr;
    if (out_cls) *out_cls = nullptr;

    void* normalized = normalize_il2cpp_object_ptr(obj);
    if (normalized) {
        if (out_obj) *out_obj = normalized;
        if (out_cls) *out_cls = *reinterpret_cast<void**>(normalized);
        return true;
    }
    if (obj && pointer_readable(obj) && cls_hint) {
        if (out_obj) *out_obj = obj;
        if (out_cls) *out_cls = cls_hint;
        return true;
    }
    return false;
}

static void* il2cpp_object_class(void* obj) {
    void* normalized = normalize_il2cpp_object_ptr(obj);
    if (!normalized) return nullptr;
    return *reinterpret_cast<void**>(normalized);
}

static std::string il2cpp_object_class_name(void* obj) {
    void* cls = il2cpp_object_class(obj);
    if (!cls || !g_il2cpp.class_get_name) return {};
    const char* n = g_il2cpp.class_get_name(cls);
    return n ? std::string(n) : std::string();
}

static std::string il2cpp_class_name(void* cls) {
    if (!cls || !g_il2cpp.class_get_name) return {};
    const char* n = g_il2cpp.class_get_name(cls);
    return n ? std::string(n) : std::string();
}

static std::string il2cpp_read_string_field(void* obj, void* field);
static int il2cpp_read_int_field(void* obj, void* field);
static void il2cpp_scan_metadata();
static void il2cpp_dump_object_fields(void* cls, void* obj, const char* tag);
static void refresh_internal_presence_from_snapshot_family(const MetaPresenceSnapshot& snapshot);

static bool is_scalar_field_type(const std::string& field_type) {
    return field_type == "String" ||
           field_type == "Int32" ||
           field_type == "UInt32" ||
           field_type == "Boolean" ||
           field_type == "Int64" ||
           field_type == "UInt64" ||
           field_type == "Single" ||
           field_type == "Double";
}

static bool field_name_is_one_of(const std::string& name,
                                 std::initializer_list<const char*> candidates) {
    for (const char* candidate : candidates) {
        if (name == candidate) return true;
    }
    return false;
}

static bool field_name_is_player_shape_id(const std::string& name) {
    return field_name_is_one_of(name, {
        "playerShapeId",
        "shapeId",
        "heroId",
        "heroShapeId",
        "selectedHeroId",
        "selectedShapeId",
        "currentHeroId",
        "currentShapeId",
        "heroShape",
    });
}

static bool field_name_is_player_hero_related(const std::string& name) {
    return field_name_is_one_of(name, {"playerShapeId", "playerTextureId", "playerTrailId", "playerFireworkId", "playerIconMc"}) ||
           contains_icase(name.c_str(), "player") ||
           contains_icase(name.c_str(), "shape") ||
           contains_icase(name.c_str(), "hero") ||
           contains_icase(name.c_str(), "save") ||
           contains_icase(name.c_str(), "profile");
}

static bool class_name_is_player_hero_related(const std::string& name) {
    return contains_icase(name.c_str(), "player") ||
           contains_icase(name.c_str(), "shape") ||
           contains_icase(name.c_str(), "hero") ||
           contains_icase(name.c_str(), "save") ||
           contains_icase(name.c_str(), "profile");
}

static bool field_name_is_singleton_root(const std::string& name) {
    return field_name_is_one_of(name, {"instance", "_instance", "Instance", "_Instance", "singleton", "_singleton"});
}

static bool field_name_is_strong_hero_root(const std::string& name) {
    return field_name_is_one_of(name, {"saveData", "profile", "profileRef"}) ||
           field_name_is_singleton_root(name);
}

static bool class_name_is_strong_hero_root(const std::string& name) {
    return name == "PlayerManager" ||
           name == "SaveGameManager" ||
           name == "PlayerIOJSB" ||
           name == "ISaveData" ||
           name == "SaveData" ||
           name == "Profile" ||
           contains_icase(name.c_str(), "SaveGame") ||
           contains_icase(name.c_str(), "SaveData") ||
           contains_icase(name.c_str(), "ProfileData") ||
           contains_icase(name.c_str(), "PlayerManager") ||
           contains_icase(name.c_str(), "PlayerIO");
}

static bool class_name_is_container_like(const std::string& name) {
    return contains_icase(name.c_str(), "VectorFlash") ||
           contains_icase(name.c_str(), "Hashtable") ||
           contains_icase(name.c_str(), "Dictionary") ||
           contains_icase(name.c_str(), "List") ||
           contains_icase(name.c_str(), "Array") ||
           name.find("[]") != std::string::npos;
}

static bool label_path_is_container_like(const std::string& label) {
    return contains_icase(label.c_str(), "metaPlayers") ||
           contains_icase(label.c_str(), "theProxy") ||
           contains_icase(label.c_str(), "_items") ||
           contains_icase(label.c_str(), "players") ||
           contains_icase(label.c_str(), "saveData") ||
           contains_icase(label.c_str(), "profile");
}

static bool field_name_is_container_link(const std::string& name) {
    return field_name_is_one_of(name, {
        "metaPlayers",
        "theProxy",
        "proxy",
        "players",
        "player",
        "saveData",
        "profile",
        "profileRef",
        "items",
        "_items",
        "_list",
        "list",
        "array",
        "_array",
        "table",
        "buckets",
        "values",
        "keys",
        "data",
    }) ||
           contains_icase(name.c_str(), "player") ||
           contains_icase(name.c_str(), "hero") ||
           contains_icase(name.c_str(), "profile") ||
           contains_icase(name.c_str(), "save");
}

static bool try_decode_shape_index_from_field(const std::string& field_name, int raw_value, int& out_shape_id) {
    if (!field_name_is_player_shape_id(field_name)) return false;
    if (raw_value >= 0 && raw_value <= 3) {
        out_shape_id = raw_value;
        return true;
    }
    if ((field_name == "heroId" || field_name == "heroShape" || field_name == "heroShapeId" ||
         field_name == "selectedHeroId" || field_name == "currentHeroId") &&
        raw_value >= 1 && raw_value <= 4) {
        out_shape_id = raw_value - 1;
        return true;
    }
    return false;
}

static bool try_decode_shape_index_from_shape_id_string(const std::string& value, int& out_shape_id) {
    if (value.empty()) return false;
    if (contains_icase(value.c_str(), "square")) {
        out_shape_id = 0;
        return true;
    }
    if (contains_icase(value.c_str(), "triangle")) {
        out_shape_id = 1;
        return true;
    }
    if (contains_icase(value.c_str(), "pentagon") || contains_icase(value.c_str(), "pentagone")) {
        out_shape_id = 2;
        return true;
    }
    if (contains_icase(value.c_str(), "circle")) {
        out_shape_id = 3;
        return true;
    }
    return false;
}

static bool try_read_named_string_field(void* obj, const char* wanted_name, std::string& out) {
    out.clear();
    obj = normalize_il2cpp_object_ptr(obj);
    if (!obj || !wanted_name || !*wanted_name || !g_il2cpp.class_get_fields || !g_il2cpp.field_get_name ||
        !g_il2cpp.field_get_type) {
        return false;
    }
    void* cls = il2cpp_object_class(obj);
    if (!cls) return false;
    for (void* walk = cls; walk; walk = g_il2cpp.class_get_parent ? g_il2cpp.class_get_parent(walk) : nullptr) {
        void* iter = nullptr;
        while (void* field = g_il2cpp.class_get_fields(walk, &iter)) {
            const char* fname = g_il2cpp.field_get_name(field);
            if (!fname || std::strcmp(fname, wanted_name) != 0) continue;
            if (class_name_of_type(g_il2cpp.field_get_type(field)) != "String") continue;
            out = il2cpp_read_string_field(obj, field);
            return true;
        }
    }
    return false;
}

static const char* hero_icon_key_for_shape_index(int shape_id) {
    switch (shape_id) {
        case 0:
            return "SQUARE_IMG_ID";
        case 1:
            return "TRIANGLE_IMG_ID";
        case 2:
            return "PENTAGON_IMG_ID";
        case 3:
            return "CIRCLE_IMG_ID";
    }
    return nullptr;
}

static const char* hero_icon_literal_for_shape_index(int shape_id) {
    switch (shape_id) {
        case 0:
            return "hero_square";
        case 1:
            return "hero_triangle";
        case 2:
            return "hero_pentagon";
        case 3:
            return "hero_circle";
    }
    return nullptr;
}

static const char* hero_display_name_for_shape_index(int shape_id) {
    switch (shape_id) {
        case 0:
            return "Square";
        case 1:
            return "Triangle";
        case 2:
            return "Pentagon";
        case 3:
            return "Circle";
    }
    return nullptr;
}

static std::string hero_icon_id_for_shape_index_locked(const std::unordered_map<std::string, std::string>& icons,
                                                       int shape_id) {
    const char* key = hero_icon_key_for_shape_index(shape_id);
    if (key && *key) {
        auto it = icons.find(key);
        if (it != icons.end() && !it->second.empty()) return it->second;
    }
    const char* literal = hero_icon_literal_for_shape_index(shape_id);
    return literal ? std::string(literal) : std::string();
}

static bool try_read_presence_snapshot_from_meta(void* meta_obj, const char* label, MetaPresenceSnapshot& out) {
    meta_obj = normalize_il2cpp_object_ptr(meta_obj);
    if (!meta_obj) return false;
    if (il2cpp_object_class(meta_obj) != g_il2cpp.class_meta_rich) return false;
    const bool have_known_fields = g_il2cpp.field_meta_mode_details ||
                                   g_il2cpp.field_meta_small_image ||
                                   g_il2cpp.field_meta_small_image_desc ||
                                   g_il2cpp.field_meta_large_image ||
                                   g_il2cpp.field_meta_large_image_desc ||
                                   g_il2cpp.field_meta_party_id ||
                                   g_il2cpp.field_meta_party_size ||
                                   g_il2cpp.field_meta_party_max;
    if (!have_known_fields) return false;

    out = MetaPresenceSnapshot{};
    out.found_fields = true;
    out.source_obj = meta_obj;
    out.source_label = label ? label : "meta";
    out.source_class = il2cpp_object_class_name(meta_obj);
    out.mode_details = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_mode_details);
    out.small_image = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_small_image);
    out.small_image_desc = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_small_image_desc);
    out.large_image = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_large_image);
    out.large_image_desc = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_large_image_desc);
    out.party_id = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_party_id);
    out.party_size = il2cpp_read_int_field(meta_obj, g_il2cpp.field_meta_party_size);
    out.party_max = il2cpp_read_int_field(meta_obj, g_il2cpp.field_meta_party_max);
    return true;
}

static bool try_read_presence_snapshot_generic(void* obj,
                                               const std::string& label,
                                               int depth,
                                               MetaPresenceSnapshot& out) {
    obj = normalize_il2cpp_object_ptr(obj);
    if (!obj || !g_il2cpp.class_get_fields || !g_il2cpp.field_get_name || !g_il2cpp.field_get_value) {
        return false;
    }

    void* cls = il2cpp_object_class(obj);
    if (!cls) return false;

    MetaPresenceSnapshot current{};
    current.source_obj = obj;
    current.source_label = label;
    current.source_class = il2cpp_object_class_name(obj);

    struct NestedPresenceCandidate {
        void* obj{nullptr};
        std::string label;
    };
    std::vector<NestedPresenceCandidate> nested_candidates;

    for (void* walk = cls; walk; walk = g_il2cpp.class_get_parent ? g_il2cpp.class_get_parent(walk) : nullptr) {
        void* iter = nullptr;
        while (void* field = g_il2cpp.class_get_fields(walk, &iter)) {
            const char* fname = g_il2cpp.field_get_name(field);
            if (!fname) continue;
            uint32_t flags = g_il2cpp.field_get_flags ? g_il2cpp.field_get_flags(field) : 0;
            if ((flags & 0x10u) != 0) continue;

            std::string field_name(fname);
            std::string field_type = class_name_of_type(g_il2cpp.field_get_type(field));

            if (field_name_is_one_of(field_name, {"m_modeDetails", "modeDetails", "details"})) {
                current.mode_details = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name == "state" && current.mode_details.empty()) {
                current.mode_details = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_smallImage", "smallImage", "smallImageKey"})) {
                current.small_image = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_smallImageDesc", "smallImageDesc", "smallImageText"})) {
                current.small_image_desc = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_largeImage", "largeImage", "largeImageKey"})) {
                current.large_image = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_largeImageDesc", "largeImageDesc", "largeImageText"})) {
                current.large_image_desc = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_partyId", "partyId"})) {
                current.party_id = il2cpp_read_string_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_partySize", "partySize"})) {
                current.party_size = il2cpp_read_int_field(obj, field);
                current.found_fields = true;
            } else if (field_name_is_one_of(field_name, {"m_partyMax", "partyMax"})) {
                current.party_max = il2cpp_read_int_field(obj, field);
                current.found_fields = true;
            } else if (depth < 1 &&
                       !is_scalar_field_type(field_type) &&
                       (contains_icase(fname, "presence") || contains_icase(field_type.c_str(), "presence"))) {
                void* nested = nullptr;
                g_il2cpp.field_get_value(obj, field, &nested);
                if (nested && nested != obj && pointer_readable(nested)) {
                    nested_candidates.push_back({nested, label + "." + field_name});
                }
            }
        }
    }

    if (current.found_fields) {
        out = std::move(current);
        return true;
    }

    for (const auto& nested : nested_candidates) {
        if (try_read_presence_snapshot_generic(nested.obj, nested.label, depth + 1, out)) {
            return true;
        }
    }
    return false;
}

static void refresh_internal_presence_from_snapshot(const MetaPresenceSnapshot& snapshot, const char* reason) {
    refresh_internal_presence_from_snapshot_family(snapshot);
}

struct PresenceObjectCandidate {
    void* obj{nullptr};
    const char* label{nullptr};
};

static bool try_capture_presence_snapshot_from_candidate(void* obj, const char* label, MetaPresenceSnapshot& out) {
    obj = normalize_il2cpp_object_ptr(obj);
    if (!obj) return false;
    std::string cls = il2cpp_object_class_name(obj);
    if (cls == "MetaRichPresence" && try_read_presence_snapshot_from_meta(obj, label, out)) {
        return true;
    }
    if (cls == "DiscordRpc" && g_il2cpp.field_discord_presence) {
        void* meta = nullptr;
        g_il2cpp.field_get_value(obj, g_il2cpp.field_discord_presence, &meta);
        if (meta) {
            std::string nested_label = std::string(label ? label : "obj") + "._presence";
            if (try_read_presence_snapshot_from_meta(meta, nested_label.c_str(), out)) return true;
            if (try_read_presence_snapshot_generic(meta, nested_label, 1, out)) return true;
        }
    }
    return try_read_presence_snapshot_generic(obj, label ? label : "obj", 0, out);
}

static bool try_capture_presence_snapshot_from_candidates(const PresenceObjectCandidate* candidates,
                                                          size_t count,
                                                          MetaPresenceSnapshot& out) {
    if (!candidates) return false;
    for (size_t i = 0; i < count; ++i) {
        if (try_capture_presence_snapshot_from_candidate(candidates[i].obj, candidates[i].label, out)) {
            return true;
        }
    }
    return false;
}

static bool try_capture_presence_snapshot_from_objects(void* self, void* arg1, MetaPresenceSnapshot& out) {
    const PresenceObjectCandidate candidates[] = {
        {arg1, "arg1"},
        {self, "self"},
    };
    return try_capture_presence_snapshot_from_candidates(candidates, sizeof(candidates) / sizeof(candidates[0]), out);
}

static bool try_capture_hero_selection_from_object(void* obj,
                                                   void* cls_hint,
                                                   const std::string& label,
                                                   int depth,
                                                   std::unordered_set<void*>& visited,
                                                   HeroSelectionSnapshot& out) {
    void* typed_obj = nullptr;
    void* cls = nullptr;
    if (!resolve_managed_object(obj, cls_hint, &typed_obj, &cls) ||
        !g_il2cpp.class_get_fields || !g_il2cpp.field_get_name || !g_il2cpp.field_get_value) {
        return false;
    }
    if (!visited.insert(typed_obj).second) return false;

    const std::string class_name = il2cpp_class_name(cls);
    const bool class_is_hero_related =
        class_name_is_strong_hero_root(class_name) ||
        g_il2cpp.hero_classes.find(cls) != g_il2cpp.hero_classes.end() ||
        class_name_is_player_hero_related(class_name);
    const bool class_is_container_like = class_name_is_container_like(class_name);
    const bool path_is_container_like = label_path_is_container_like(label);
    const bool class_is_meta_player = class_name == "MetaPlayer";
    const bool class_is_player_shape =
        class_name == "ModelPlayerShape" ||
        contains_icase(class_name.c_str(), "PlayerShape") ||
        contains_icase(label.c_str(), "modelPlayerShape") ||
        contains_icase(label.c_str(), "defaultSkin");
    bool meta_player_local = false;

    if (class_is_container_like && g_il2cpp.array_length && class_name.find("[]") != std::string::npos) {
        size_t length = static_cast<size_t>(g_il2cpp.array_length(typed_obj));
        if (length > 64) length = 64;
        void* element_cls = g_il2cpp.class_get_element_class ? g_il2cpp.class_get_element_class(cls) : nullptr;
        unsigned char* bytes = static_cast<unsigned char*>(typed_obj);
        constexpr size_t kManagedArrayDataOffset = sizeof(void*) * 4;
        for (size_t i = 0; i < length; ++i) {
            void* element = *reinterpret_cast<void**>(bytes + kManagedArrayDataOffset + i * sizeof(void*));
            if (!element) continue;
            std::string child_label = label + "[" + std::to_string(i) + "]";
            if (try_capture_hero_selection_from_object(element, element_cls, child_label, depth + 1, visited, out)) {
                return true;
            }
        }
    }

    HeroSelectionSnapshot current{};
    current.source_label = label;
    current.source_class = class_name;

    struct NestedHeroCandidate {
        void* obj{nullptr};
        void* cls{nullptr};
        std::string label;
    };
    std::vector<NestedHeroCandidate> nested_candidates;

    for (void* walk = cls; walk; walk = g_il2cpp.class_get_parent ? g_il2cpp.class_get_parent(walk) : nullptr) {
        void* iter = nullptr;
        while (void* field = g_il2cpp.class_get_fields(walk, &iter)) {
            const char* fname = g_il2cpp.field_get_name(field);
            if (!fname) continue;
            uint32_t flags = g_il2cpp.field_get_flags ? g_il2cpp.field_get_flags(field) : 0;
            if ((flags & 0x10u) != 0) continue;

            std::string field_name(fname);
            std::string field_type = class_name_of_type(g_il2cpp.field_get_type(field));
            if (field_name_is_player_shape_id(field_name)) {
                int decoded_shape_id = -1;
                current.player_shape_id = il2cpp_read_int_field(typed_obj, field);
                current.found = try_decode_shape_index_from_field(field_name, current.player_shape_id, decoded_shape_id);
                if (current.found) {
                    current.player_shape_id = decoded_shape_id;
                    out = std::move(current);
                    return true;
                }
            }
            if (class_is_player_shape && field_name == "id" && field_type == "String") {
                std::string shape_id = il2cpp_read_string_field(typed_obj, field);
                int decoded_shape_id = -1;
                if (try_decode_shape_index_from_shape_id_string(shape_id, decoded_shape_id)) {
                    current.found = true;
                    current.player_shape_id = decoded_shape_id;
                    out = std::move(current);
                    return true;
                }
            }

            if (class_is_meta_player) {
                if (field_name == "playerName" && field_type == "String") {
                    const std::string player_name = il2cpp_read_string_field(typed_obj, field);
                    if (!player_name.empty()) current.source_label = label + "('" + player_name + "')";
                } else if (field_name == "modelPlayerType") {
                    void* model_player_type = nullptr;
                    g_il2cpp.field_get_value(typed_obj, field, &model_player_type);
                    std::string type_id;
                    if (try_read_named_string_field(model_player_type, "id", type_id) &&
                        string_eq_icase(type_id, "Local")) {
                        meta_player_local = true;
                    }
                }
            }

            if (depth >= 6 || is_scalar_field_type(field_type)) continue;

            void* field_cls = nullptr;
            if (g_il2cpp.class_from_type) field_cls = g_il2cpp.class_from_type(g_il2cpp.field_get_type(field));
            const bool field_cls_is_hero_related =
                field_cls && g_il2cpp.hero_classes.find(field_cls) != g_il2cpp.hero_classes.end();
            const bool field_is_strong_root =
                field_name_is_strong_hero_root(field_name) ||
                class_name_is_strong_hero_root(field_type);
            const bool field_is_container_like =
                field_name_is_container_link(field_name) || class_name_is_container_like(field_type);
            if (!(field_is_strong_root || field_cls_is_hero_related || class_is_hero_related ||
                  class_is_container_like || path_is_container_like || field_is_container_like ||
                  field_name_is_player_hero_related(field_name) || class_name_is_player_hero_related(field_type))) {
                continue;
            }

            void* nested = nullptr;
            g_il2cpp.field_get_value(typed_obj, field, &nested);
            void* nested_obj = nullptr;
            void* nested_cls = nullptr;
            if (resolve_managed_object(nested, field_cls, &nested_obj, &nested_cls) &&
                nested_obj != typed_obj && pointer_readable(nested_obj)) {
                nested_candidates.push_back({nested_obj, nested_cls, label + "." + field_name});
            }
        }
    }

    for (const auto& nested : nested_candidates) {
        HeroSelectionSnapshot candidate{};
        if (!try_capture_hero_selection_from_object(nested.obj, nested.cls, nested.label, depth + 1, visited, candidate)) {
            continue;
        }
        if (class_is_meta_player) {
            if (!meta_player_local) continue;
        }
        out = std::move(candidate);
        return true;
    }
    return false;
}

static bool try_capture_hero_selection_from_candidate(void* obj,
                                                      const char* label,
                                                      HeroSelectionSnapshot& out) {
    std::unordered_set<void*> visited;
    return try_capture_hero_selection_from_object(obj, nullptr, label ? label : "obj", 0, visited, out);
}

static bool try_capture_hero_selection_from_candidates(const PresenceObjectCandidate* candidates,
                                                       size_t count,
                                                       HeroSelectionSnapshot& out) {
    if (!candidates) return false;
    for (size_t i = 0; i < count; ++i) {
        if (try_capture_hero_selection_from_candidate(candidates[i].obj, candidates[i].label, out)) {
            return true;
        }
    }
    return false;
}

static void refresh_hero_selection_from_snapshot_family(const HeroSelectionSnapshot& snapshot, const char* reason) {
    if (!snapshot.found) return;

    std::lock_guard<std::mutex> lock(g_hero_selection.mu);
    const bool changed = !g_hero_selection.valid ||
                         g_hero_selection.player_shape_id != snapshot.player_shape_id ||
                         g_hero_selection.source_label != snapshot.source_label ||
                         g_hero_selection.source_class != snapshot.source_class;
    if (!changed) return;

    g_hero_selection.valid = true;
    g_hero_selection.player_shape_id = snapshot.player_shape_id;
    g_hero_selection.source_label = snapshot.source_label;
    g_hero_selection.source_class = snapshot.source_class;
}

static void HOOKCALL callsite_patch_dispatch(InstalledCallsitePatch* patch, void* self, void* arg1) {
    if (!patch) return;
    if (!il2cpp_resolve()) return;
    if (g_il2cpp.is_vm_thread && !g_il2cpp.is_vm_thread()) return;
    il2cpp_scan_metadata();

    MetaPresenceSnapshot snapshot;
    const bool found = try_capture_presence_snapshot_from_objects(self, arg1, snapshot);

    if (patch->action == CapturePatchAction::Probe) return;

    if (found) {
        refresh_internal_presence_from_snapshot(snapshot, capture_hook_kind_name(patch->hook_kind));
    }
}

static void il2cpp_scan_metadata() {
    if (!il2cpp_resolve()) return;
    std::lock_guard<std::mutex> lock(g_il2cpp.mu);
    if (g_il2cpp.scanned) return;

    void* domain = g_il2cpp.domain_get();
    if (!domain) return;
    size_t asm_count = 0;
    const void** assemblies = g_il2cpp.domain_get_assemblies(domain, &asm_count);
    if (!assemblies) return;

    for (size_t ai = 0; ai < asm_count; ++ai) {
        const void* image = g_il2cpp.assembly_get_image(assemblies[ai]);
        if (!image) continue;
        size_t class_count = g_il2cpp.image_get_class_count(image);
        for (size_t ci = 0; ci < class_count; ++ci) {
            void* cls = g_il2cpp.image_get_class(image, ci);
            if (!cls) continue;
            g_il2cpp.known_classes.insert(cls);
            const char* cname = g_il2cpp.class_get_name(cls);
            if (!cname) continue;
            std::string name(cname);
            bool class_has_hero_fields = false;

            if (name == "DiscordRpc" && !g_il2cpp.class_discord_rpc) {
                g_il2cpp.class_discord_rpc = cls;
            } else if (name == "DiscordRichPresence" && !g_il2cpp.class_discord_rich_presence) {
                g_il2cpp.class_discord_rich_presence = cls;
            } else if (name == "MetaRichPresence" && !g_il2cpp.class_meta_rich) {
                g_il2cpp.class_meta_rich = cls;
            } else if (name == "RichPresence" && !g_il2cpp.class_rich_presence) {
                g_il2cpp.class_rich_presence = cls;
            } else if (name == "RichPresenceStruct" && !g_il2cpp.class_rich_presence_struct) {
                g_il2cpp.class_rich_presence_struct = cls;
            } else if (name == "JSBRichPresence" && !g_il2cpp.class_jsb_rich) {
                g_il2cpp.class_jsb_rich = cls;
            }

            void* iter = nullptr;
            while (void* field = g_il2cpp.class_get_fields(cls, &iter)) {
                const char* fname = g_il2cpp.field_get_name(field);
                if (!fname) continue;
                uint32_t flags = g_il2cpp.field_get_flags ? g_il2cpp.field_get_flags(field) : 0;
                bool is_static = (flags & 0x10u) != 0;
                std::string field_name(fname);
                std::string field_type = class_name_of_type(g_il2cpp.field_get_type(field));

                if (field_name_is_player_shape_id(field_name) ||
                    field_name_is_one_of(field_name, {"playerTextureId", "playerTrailId", "playerFireworkId", "playerIconMc"})) {
                    class_has_hero_fields = true;
                }

                if (g_il2cpp.class_discord_rpc == cls) {
                    if (!g_il2cpp.field_discord_presence && (field_name == "_presence" || contains_icase(fname, "presence"))) {
                        g_il2cpp.field_discord_presence = field;
                    }
                }
                if (g_il2cpp.class_jsb_rich == cls) {
                    if (!g_il2cpp.field_jsb_song_playing && field_name == "songPlaying") {
                        g_il2cpp.field_jsb_song_playing = field;
                    }
                    if (is_static && field_name.size() > 7 && field_name.rfind("_IMG_ID") == field_name.size() - 7) {
                        g_il2cpp.jsb_icon_static_fields[field_name] = field;
                    }
                }
                if (g_il2cpp.class_meta_rich == cls) {
                    if (field_name == "m_modeDetails") g_il2cpp.field_meta_mode_details = field;
                    else if (field_name == "m_smallImage") g_il2cpp.field_meta_small_image = field;
                    else if (field_name == "m_smallImageDesc") g_il2cpp.field_meta_small_image_desc = field;
                    else if (field_name == "m_largeImage") g_il2cpp.field_meta_large_image = field;
                    else if (field_name == "m_largeImageDesc") g_il2cpp.field_meta_large_image_desc = field;
                    else if (field_name == "m_partyId") g_il2cpp.field_meta_party_id = field;
                    else if (field_name == "m_partySize") g_il2cpp.field_meta_party_size = field;
                    else if (field_name == "m_partyMax") g_il2cpp.field_meta_party_max = field;
                }

                if (is_static && field_type == "DiscordRpc") {
                    g_il2cpp.static_discord_candidates.push_back(field);
                } else if (is_static && field_type == "JSBRichPresence") {
                    g_il2cpp.static_jsb_candidates.push_back(field);
                } else if (is_static && field_type == "MetaRichPresence") {
                    g_il2cpp.static_meta_candidates.push_back(field);
                }
            }

            if (class_has_hero_fields) {
                g_il2cpp.hero_classes.insert(cls);
            }

            if (g_il2cpp.class_get_methods && g_il2cpp.method_get_name && g_il2cpp.method_get_param_count) {
                void* mit = nullptr;
                while (void* m = g_il2cpp.class_get_methods(cls, &mit)) {
                    const char* mname = g_il2cpp.method_get_name(m);
                    uint32_t argc = g_il2cpp.method_get_param_count(m);
                    if (!mname) continue;
                    if (class_should_inventory_methods(name)) {
                        DiscoveredMethodInfo info;
                        info.method = m;
                        info.klass = cls;
                        info.slot0 = il2cpp_method_slot0_pointer(m);
                        info.class_name = name;
                        info.method_name = mname;
                        info.argc = argc;
                        info.param_types = il2cpp_method_param_type_names(m, argc);
                        info.return_type = il2cpp_method_return_type_name(m);
                        info.flags = g_il2cpp.method_get_flags ? g_il2cpp.method_get_flags(m, nullptr) : 0;
                        g_target_map.discovered_methods.push_back(std::move(info));

                    }
                    if (g_il2cpp.class_jsb_rich == cls && std::strcmp(mname, "UpdatePresence") == 0 && argc == 1) {
                        g_il2cpp.method_jsb_update_presence = m;
                    }
                    if (g_il2cpp.class_discord_rpc == cls && std::strcmp(mname, "UpdatePresenceNative") == 0 && argc == 1) {
                        g_il2cpp.method_discord_update_native = m;
                    }
                }
            }
        }
    }

    for (size_t ai = 0; ai < asm_count; ++ai) {
        const void* image = g_il2cpp.assembly_get_image(assemblies[ai]);
        if (!image) continue;
        size_t class_count = g_il2cpp.image_get_class_count(image);
        for (size_t ci = 0; ci < class_count; ++ci) {
            void* cls = g_il2cpp.image_get_class(image, ci);
            if (!cls) continue;
            const char* cname = g_il2cpp.class_get_name(cls);
            if (!cname) continue;
            const bool declaring_is_strong_root = class_name_is_strong_hero_root(cname);

            void* iter = nullptr;
            while (void* field = g_il2cpp.class_get_fields(cls, &iter)) {
                uint32_t flags = g_il2cpp.field_get_flags ? g_il2cpp.field_get_flags(field) : 0;
                if ((flags & 0x10u) == 0) continue;

                const char* fname = g_il2cpp.field_get_name(field);
                if (!fname) continue;
                std::string field_name(fname);
                std::string field_type = class_name_of_type(g_il2cpp.field_get_type(field));
                if (is_scalar_field_type(field_type)) continue;

                void* field_cls = nullptr;
                if (g_il2cpp.class_from_type) field_cls = g_il2cpp.class_from_type(g_il2cpp.field_get_type(field));
                const bool field_cls_is_strong_root =
                    field_cls &&
                    class_name_is_strong_hero_root(
                        g_il2cpp.class_get_name ? s(g_il2cpp.class_get_name(field_cls)) : field_type);
                const bool field_is_hero_root =
                    field_name == "saveData" ||
                    ((field_name_is_singleton_root(field_name) || contains_icase(field_name.c_str(), "manager")) &&
                     (class_name_is_strong_hero_root(field_type) || declaring_is_strong_root || field_cls_is_strong_root)) ||
                    ((field_name == "profile" || field_name == "profileRef") &&
                     (class_name_is_strong_hero_root(field_type) || declaring_is_strong_root));
                if (!field_is_hero_root) continue;

                push_unique_ptr(g_il2cpp.static_hero_candidates, field);
            }
        }
    }

    g_il2cpp.scanned = true;
}

static void* il2cpp_first_static_object(const std::vector<void*>& fields) {
    if (!g_il2cpp.field_static_get_value) return nullptr;
    for (void* field : fields) {
        void* obj = nullptr;
        g_il2cpp.field_static_get_value(field, &obj);
        if (obj) return obj;
    }
    return nullptr;
}

static std::string il2cpp_read_string_field(void* obj, void* field) {
    if (!obj || !field || !g_il2cpp.field_get_value) return {};
    void* str = nullptr;
    g_il2cpp.field_get_value(obj, field, &str);
    return il2cpp_string_to_utf8(str);
}

static int il2cpp_read_int_field(void* obj, void* field) {
    if (!obj || !field || !g_il2cpp.field_get_value) return 0;
    int value = 0;
    g_il2cpp.field_get_value(obj, field, &value);
    return value;
}

static std::string il2cpp_read_static_string(void* field) {
    if (!field || !g_il2cpp.field_static_get_value) return {};
    void* str = nullptr;
    g_il2cpp.field_static_get_value(field, &str);
    return il2cpp_string_to_utf8(str);
}

static void* alloc_executable_near(void* target, size_t size) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const std::uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(target);
    const std::uintptr_t limit = 0x7fff0000ull;

    for (std::uintptr_t delta = 0; delta <= limit; delta += gran) {
        if (base >= delta) {
            std::uintptr_t down = (base - delta) & ~(gran - 1);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(down), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
                return p;
            }
        }

        if (delta != 0 && base <= (std::numeric_limits<std::uintptr_t>::max)() - delta) {
            std::uintptr_t up = (base + delta) & ~(gran - 1);
            if (void* p = VirtualAlloc(reinterpret_cast<void*>(up), size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
                return p;
            }
        }
    }

    return nullptr;
}

static void* build_capture_relay(void* caller, void* callee, InstalledCallsitePatch* patch) {
    static constexpr unsigned char kTemplate[] = {
        0x50,
        0x51,
        0x52,
        0x41, 0x50,
        0x41, 0x51,
        0x48, 0x83, 0xEC, 0x20,
        0x4C, 0x8B, 0x44, 0x24, 0x30,
        0x48, 0x8B, 0x54, 0x24, 0x38,
        0x48, 0xB9, 0, 0, 0, 0, 0, 0, 0, 0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x20,
        0x41, 0x59,
        0x41, 0x58,
        0x5A,
        0x59,
        0x58,
        0x49, 0xBA, 0, 0, 0, 0, 0, 0, 0, 0,
        0x41, 0xFF, 0xE2,
    };

    unsigned char* stub = reinterpret_cast<unsigned char*>(alloc_executable_near(caller, sizeof(kTemplate)));
    if (!stub) return nullptr;

    std::memcpy(stub, kTemplate, sizeof(kTemplate));
    *reinterpret_cast<void**>(stub + 23) = patch;
    *reinterpret_cast<void**>(stub + 33) = reinterpret_cast<void*>(&callsite_patch_dispatch);
    if (should_suppress_original_call(patch)) {
        stub[54] = 0xC3; /* ret */
        for (size_t i = 55; i < sizeof(kTemplate); ++i) stub[i] = 0x90;
    } else {
        *reinterpret_cast<void**>(stub + 56) = callee;
    }
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(kTemplate));
    return stub;
}

static bool patch_rel32_branch_site(void* caller, void* relay, unsigned char opcode) {
    if (!caller || !relay || !is_rel32_branch_opcode(opcode)) return false;

    unsigned char* branch = reinterpret_cast<unsigned char*>(caller);
    if (branch[0] != opcode) return false;

    std::intptr_t rel = reinterpret_cast<std::intptr_t>(relay) -
                        (reinterpret_cast<std::intptr_t>(caller) + 5);
    if (rel < static_cast<std::intptr_t>((std::numeric_limits<std::int32_t>::min)()) ||
        rel > static_cast<std::intptr_t>((std::numeric_limits<std::int32_t>::max)())) {
        return false;
    }

    DWORD old = 0;
    if (!VirtualProtect(caller, 5, PAGE_EXECUTE_READWRITE, &old)) return false;

    int32_t disp = static_cast<int32_t>(rel);
    branch[0] = opcode;
    std::memcpy(branch + 1, &disp, sizeof(disp));
    FlushInstructionCache(GetCurrentProcess(), caller, 5);

    DWORD tmp = 0;
    VirtualProtect(caller, 5, old, &tmp);
    return true;
}

static void install_target_map_patches() {
    if (!load_target_map_once()) return;

    std::lock_guard<std::mutex> lock(g_target_map.mu);
    if (g_target_map.patches_installed) return;

    const auto base = reinterpret_cast<std::uintptr_t>(g_il2cpp.ga);
    if (!base) return;

    for (const auto& patch : g_target_map.patches) {
        if (patch.target_kind != CaptureTargetKind::Callsite) continue;
        unsigned char* caller = reinterpret_cast<unsigned char*>(base + patch.caller_rva);
        unsigned char* callee = reinterpret_cast<unsigned char*>(base + patch.callee_rva);

        if (!pointer_readable(caller)) {
            continue;
        }

        unsigned char site_opcode = caller[0];
        if (!is_rel32_branch_opcode(site_opcode)) {
            continue;
        }

        if (!patch.expected_call.empty() &&
            std::memcmp(caller, patch.expected_call.data(), patch.expected_call.size()) != 0) {
            std::string actual = bytes_to_hex(caller, patch.expected_call.size());
            continue;
        }

        int32_t disp = 0;
        std::memcpy(&disp, caller + 1, sizeof(disp));
        unsigned char* actual_callee = caller + 5 + disp;
        if (actual_callee != callee) {
            continue;
        }

        auto installed = std::make_unique<InstalledCallsitePatch>();
        installed->name = patch.name;
        installed->caller = caller;
        installed->callee = callee;
        installed->site_opcode = site_opcode;
        installed->hook_kind = patch.hook_kind;
        installed->action = patch.action;
        installed->suppress_original = patch.suppress_original;

        const bool requires_suppression = patch_requires_suppression(patch);
        if (requires_suppression && !patch.suppress_original) {
            return;
        }
        if (requires_suppression && site_opcode != 0xE8) {
            return;
        }

        void* relay = build_capture_relay(caller, callee, installed.get());
        if (!relay) {
            continue;
        }

        const bool suppress = should_suppress_original_call(installed.get());
        if (requires_suppression && !suppress) {
            return;
        }

        if (!patch_rel32_branch_site(caller, relay, site_opcode)) {
            continue;
        }

        installed->relay = relay;
        g_target_map.installed.push_back(std::move(installed));

    }

    install_method_entry_hooks();
    g_target_map.patches_installed = true;
}

static bool patch_code_byte(void* addr, unsigned char value) {
    if (!addr) return false;
    DWORD old = 0;
    if (!VirtualProtect(addr, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<unsigned char*>(addr) = value;
    FlushInstructionCache(GetCurrentProcess(), addr, 1);
    DWORD tmp = 0;
    VirtualProtect(addr, 1, old, &tmp);
    return true;
}

static void refresh_internal_presence_from_snapshot_family(const MetaPresenceSnapshot& snapshot) {
    if (!snapshot.found_fields) return;

    std::lock_guard<std::mutex> lock(g_internal_presence.mu);
    bool changed = !g_internal_presence.valid ||
                   g_internal_presence.mode_details != snapshot.mode_details ||
                   g_internal_presence.small_image != snapshot.small_image ||
                   g_internal_presence.small_image_desc != snapshot.small_image_desc ||
                   g_internal_presence.large_image != snapshot.large_image ||
                   g_internal_presence.large_image_desc != snapshot.large_image_desc ||
                   g_internal_presence.party_id != snapshot.party_id ||
                   g_internal_presence.party_size != snapshot.party_size ||
                   g_internal_presence.party_max != snapshot.party_max;
    if (!changed) return;

    g_internal_presence.valid = true;
    g_internal_presence.mode_details = snapshot.mode_details;
    g_internal_presence.small_image = snapshot.small_image;
    g_internal_presence.small_image_desc = snapshot.small_image_desc;
    g_internal_presence.large_image = snapshot.large_image;
    g_internal_presence.large_image_desc = snapshot.large_image_desc;
    g_internal_presence.party_id = snapshot.party_id;
    g_internal_presence.party_size = snapshot.party_size;
    g_internal_presence.party_max = snapshot.party_max;
}

static bool try_capture_method_presence_snapshot(void* self,
                                                 void* arg1,
                                                 void* arg2,
                                                 void* arg3,
                                                 void* ret,
                                                 MetaPresenceSnapshot& out) {
    const PresenceObjectCandidate candidates[] = {
        {ret, "ret"},
        {arg1, "arg1"},
        {arg2, "arg2"},
        {arg3, "arg3"},
        {self, "self"},
    };
    return try_capture_presence_snapshot_from_candidates(candidates, sizeof(candidates) / sizeof(candidates[0]), out);
}

static bool register_method_return_breakpoint(DWORD thread_id,
                                              InstalledMethodEntryHook* hook,
                                              void* return_addr,
                                              void* self,
                                              void* arg1,
                                              void* arg2,
                                              void* arg3) {
    if (!hook || !return_addr || !pointer_executable(return_addr)) return false;

    std::lock_guard<std::mutex> lock(g_method_hooks.mu);
    auto [it, inserted] = g_method_hooks.return_sites.emplace(return_addr, ReturnBreakpointSite{});
    if (inserted) {
        it->second.addr = return_addr;
        it->second.original_byte = *reinterpret_cast<unsigned char*>(return_addr);
        if (it->second.original_byte == 0xCC) {
            g_method_hooks.return_sites.erase(it);
            return false;
        }
        if (!patch_code_byte(return_addr, 0xCC)) {
            g_method_hooks.return_sites.erase(return_addr);
            return false;
        }
    }
    ++it->second.refcount;
    g_method_hooks.pending_by_thread[thread_id].push_back({hook, return_addr, self, arg1, arg2, arg3});
    return true;
}

static LONG CALLBACK method_hook_veh(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD tid = GetCurrentThreadId();

    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        PendingSingleStepState step;
        bool have_step = false;
        {
            std::lock_guard<std::mutex> lock(g_method_hooks.mu);
            auto it = g_method_hooks.single_step_by_thread.find(tid);
            if (it != g_method_hooks.single_step_by_thread.end()) {
                step = it->second;
                g_method_hooks.single_step_by_thread.erase(it);
                have_step = true;
            }
        }
        if (!have_step) return EXCEPTION_CONTINUE_SEARCH;
        if (step.rearm && step.addr) {
            patch_code_byte(step.addr, 0xCC);
        }
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void* exc_addr = ep->ExceptionRecord->ExceptionAddress;
    InstalledMethodEntryHook* entry_hook = nullptr;
    ReturnBreakpointSite return_site;
    bool is_return_site = false;
    {
        std::lock_guard<std::mutex> lock(g_method_hooks.mu);
        auto entry_it = g_method_hooks.by_target.find(exc_addr);
        if (entry_it != g_method_hooks.by_target.end()) {
            entry_hook = entry_it->second;
        } else {
            auto ret_it = g_method_hooks.return_sites.find(exc_addr);
            if (ret_it != g_method_hooks.return_sites.end()) {
                return_site = ret_it->second;
                is_return_site = true;
            }
        }
    }

    if (entry_hook) {
        patch_code_byte(entry_hook->target, entry_hook->original_byte);
        {
            std::lock_guard<std::mutex> lock(g_method_hooks.mu);
            g_method_hooks.single_step_by_thread[tid] = {PendingSingleStepKind::RearmMethodEntry, entry_hook->target, entry_hook->original_byte, true};
        }

        void* self = reinterpret_cast<void*>(ep->ContextRecord->Rcx);
        void* arg1 = reinterpret_cast<void*>(ep->ContextRecord->Rdx);
        void* arg2 = reinterpret_cast<void*>(ep->ContextRecord->R8);
        void* arg3 = reinterpret_cast<void*>(ep->ContextRecord->R9);

        MetaPresenceSnapshot before_snapshot;
        const bool found_before = try_capture_method_presence_snapshot(self, arg1, arg2, arg3, nullptr, before_snapshot);
        (void)found_before;

        void* return_addr = nullptr;
        if (pointer_readable(reinterpret_cast<void*>(ep->ContextRecord->Rsp))) {
            return_addr = *reinterpret_cast<void**>(ep->ContextRecord->Rsp);
        }
        register_method_return_breakpoint(tid, entry_hook, return_addr, self, arg1, arg2, arg3);

        ep->ContextRecord->Rip = reinterpret_cast<DWORD64>(entry_hook->target);
        ep->ContextRecord->EFlags |= 0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (is_return_site) {
        PendingMethodInvocation pending;
        bool found_pending = false;
        bool rearm_return = false;
        {
            std::lock_guard<std::mutex> lock(g_method_hooks.mu);
            auto pit = g_method_hooks.pending_by_thread.find(tid);
            if (pit != g_method_hooks.pending_by_thread.end()) {
                auto& pending_vec = pit->second;
                for (auto it = pending_vec.rbegin(); it != pending_vec.rend(); ++it) {
                    if (it->return_addr == exc_addr) {
                        pending = *it;
                        pending_vec.erase(std::next(it).base());
                        found_pending = true;
                        break;
                    }
                }
                if (pending_vec.empty()) g_method_hooks.pending_by_thread.erase(pit);
            }

            auto rs_it = g_method_hooks.return_sites.find(exc_addr);
            if (rs_it != g_method_hooks.return_sites.end()) {
                if (rs_it->second.refcount > 0) --rs_it->second.refcount;
                rearm_return = rs_it->second.refcount > 0;
                if (!rearm_return) {
                    g_method_hooks.return_sites.erase(rs_it);
                }
            }
            g_method_hooks.single_step_by_thread[tid] = {PendingSingleStepKind::RearmReturnSite, exc_addr, return_site.original_byte, rearm_return};
        }

        patch_code_byte(exc_addr, return_site.original_byte);
        ep->ContextRecord->Rip = reinterpret_cast<DWORD64>(exc_addr);
        ep->ContextRecord->EFlags |= 0x100u;

        if (!found_pending || !pending.hook) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }

        void* ret = reinterpret_cast<void*>(ep->ContextRecord->Rax);
        MetaPresenceSnapshot after_snapshot;
        const bool found_after = try_capture_method_presence_snapshot(pending.self, pending.arg1, pending.arg2, pending.arg3, ret, after_snapshot);
        if (pending.hook->action != CapturePatchAction::Probe && found_after) {
            refresh_internal_presence_from_snapshot_family(after_snapshot);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static bool ensure_method_hook_veh_installed() {
    std::lock_guard<std::mutex> lock(g_method_hooks.mu);
    if (g_method_hooks.veh_installed) return true;
    g_method_hooks.veh_handle = AddVectoredExceptionHandler(1, &method_hook_veh);
    g_method_hooks.veh_installed = g_method_hooks.veh_handle != nullptr;
    if (g_method_hooks.veh_installed) {
    } else {
    }
    return g_method_hooks.veh_installed;
}

static bool install_method_entry_hook(const DiscoveredMethodInfo& info,
                                      const std::string& hook_name,
                                      CaptureHookKind hook_kind,
                                      CapturePatchAction action,
                                      bool auto_selected) {
    if (!info.slot0 || !pointer_executable(info.slot0)) return false;
    if (!ensure_method_hook_veh_installed()) return false;

    std::lock_guard<std::mutex> lock(g_method_hooks.mu);
    if (g_method_hooks.by_target.find(info.slot0) != g_method_hooks.by_target.end()) return true;

    auto installed = std::make_unique<InstalledMethodEntryHook>();
    installed->name = hook_name;
    installed->class_name = info.class_name;
    installed->method_name = info.method_name;
    installed->return_type = info.return_type;
    installed->param_types = info.param_types;
    installed->argc = info.argc;
    installed->flags = info.flags;
    installed->method = info.method;
    installed->target = info.slot0;
    installed->hook_kind = hook_kind;
    installed->action = action;
    installed->auto_selected = auto_selected;
    installed->original_byte = *reinterpret_cast<unsigned char*>(info.slot0);
    if (installed->original_byte == 0xCC) {
        return false;
    }
    if (!patch_code_byte(info.slot0, 0xCC)) {
        return false;
    }

    InstalledMethodEntryHook* raw = installed.get();
    g_method_hooks.by_target[info.slot0] = raw;
    g_method_hooks.installed.push_back(std::move(installed));
    return true;
}

static void install_method_entry_hooks() {
    if (!load_target_map_once()) return;
    if (g_target_map.discovered_methods.empty()) return;

    for (const auto& patch : g_target_map.patches) {
        if (patch.target_kind != CaptureTargetKind::MethodEntry) continue;
        bool matched = false;
        for (const auto& info : g_target_map.discovered_methods) {
            if (!il2cpp_method_matches_signature(info, patch)) continue;
            matched = true;
            install_method_entry_hook(info, patch.name, patch.hook_kind, patch.action, false);
        }
        if (!matched) {
        }
    }

    if (g_method_hooks.auto_probes_installed) return;
    if (kEnableAutoMethodProbes) {
        for (const auto& info : g_target_map.discovered_methods) {
            if (!method_should_auto_probe(info)) continue;
            std::string hook_name = "auto." + info.class_name + "." + info.method_name + "." + std::to_string(info.argc);
            install_method_entry_hook(info, hook_name, CaptureHookKind::JsbUpdatePresence, CapturePatchAction::Probe, true);
        }
    } else {
    }
    g_method_hooks.auto_probes_installed = true;
}

static void il2cpp_dump_object_fields(void* cls, void* obj, const char* tag) {
    (void)cls;
    (void)obj;
    (void)tag;
}

static void il2cpp_dump_static_candidates_once() {
}

static void il2cpp_refresh_snapshot(const char* reason) {
    if (!il2cpp_resolve()) return;
    if (g_il2cpp.is_vm_thread && !g_il2cpp.is_vm_thread()) return;
    il2cpp_scan_metadata();
    install_target_map_patches();
    il2cpp_dump_static_candidates_once();

    void* discord_obj = il2cpp_first_static_object(g_il2cpp.static_discord_candidates);
    void* jsb_obj = il2cpp_first_static_object(g_il2cpp.static_jsb_candidates);
    void* meta_obj = il2cpp_first_static_object(g_il2cpp.static_meta_candidates);

    if (discord_obj && g_il2cpp.field_discord_presence) {
        il2cpp_dump_object_fields(g_il2cpp.class_discord_rpc, discord_obj, "DiscordRpc(active)");
        void* tmp = nullptr;
        g_il2cpp.field_get_value(discord_obj, g_il2cpp.field_discord_presence, &tmp);
        if (tmp) {
            meta_obj = tmp;
        }
    }
    if (jsb_obj) il2cpp_dump_object_fields(g_il2cpp.class_jsb_rich, jsb_obj, "JSBRichPresence(active)");
    if (meta_obj) il2cpp_dump_object_fields(g_il2cpp.class_meta_rich, meta_obj, "MetaRichPresence(active)");

    std::vector<PresenceObjectCandidate> primary_hero_roots;
    std::vector<PresenceObjectCandidate> secondary_hero_roots;
    if (g_il2cpp.field_static_get_value) {
        for (void* field : g_il2cpp.static_hero_candidates) {
            void* obj = nullptr;
            g_il2cpp.field_static_get_value(field, &obj);
            if (!obj) continue;
            const char* fname = g_il2cpp.field_get_name ? g_il2cpp.field_get_name(field) : "static";
            std::string field_name = s(fname);
            std::string field_type = class_name_of_type(g_il2cpp.field_get_type ? g_il2cpp.field_get_type(field) : nullptr);
            PresenceObjectCandidate candidate{obj, fname};
            if (field_name == "saveData" || field_name == "profile" || field_name == "profileRef" ||
                class_name_is_strong_hero_root(field_type)) {
                primary_hero_roots.push_back(candidate);
            } else {
                secondary_hero_roots.push_back(candidate);
            }
        }
    }
    std::vector<PresenceObjectCandidate> hero_roots;
    hero_roots.reserve(primary_hero_roots.size() + secondary_hero_roots.size() + 3);
    hero_roots.insert(hero_roots.end(), primary_hero_roots.begin(), primary_hero_roots.end());
    hero_roots.push_back({discord_obj, "discord_static"});
    hero_roots.push_back({jsb_obj, "jsb_static"});
    hero_roots.push_back({meta_obj, "meta_static"});
    hero_roots.insert(hero_roots.end(), secondary_hero_roots.begin(), secondary_hero_roots.end());
    HeroSelectionSnapshot hero_snapshot;
    if (!hero_roots.empty() &&
        try_capture_hero_selection_from_candidates(hero_roots.data(), hero_roots.size(), hero_snapshot)) {
        refresh_hero_selection_from_snapshot_family(hero_snapshot, reason);
    }

    bool next_valid = false;
    std::string next_mode_details;
    std::string next_small_image;
    std::string next_small_image_desc;
    std::string next_large_image;
    std::string next_large_image_desc;
    std::string next_party_id;
    int next_party_size = 0;
    int next_party_max = 0;
    std::string next_song_playing;
    std::unordered_map<std::string, std::string> next_icon_ids;

    if (meta_obj) {
        next_valid = true;
        next_mode_details = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_mode_details);
        next_small_image = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_small_image);
        next_small_image_desc = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_small_image_desc);
        next_large_image = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_large_image);
        next_large_image_desc = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_large_image_desc);
        next_party_id = il2cpp_read_string_field(meta_obj, g_il2cpp.field_meta_party_id);
        next_party_size = il2cpp_read_int_field(meta_obj, g_il2cpp.field_meta_party_size);
        next_party_max = il2cpp_read_int_field(meta_obj, g_il2cpp.field_meta_party_max);
    }

    if (jsb_obj && g_il2cpp.field_jsb_song_playing) {
        next_song_playing = il2cpp_read_string_field(jsb_obj, g_il2cpp.field_jsb_song_playing);
        if (!next_song_playing.empty()) next_valid = true;
    }

    for (const auto& kv : g_il2cpp.jsb_icon_static_fields) {
        std::string v = il2cpp_read_static_string(kv.second);
        if (!v.empty()) next_icon_ids[kv.first] = v;
    }

    std::lock_guard<std::mutex> lock(g_internal_presence.mu);
    bool changed = g_internal_presence.valid != next_valid ||
                   g_internal_presence.mode_details != next_mode_details ||
                   g_internal_presence.small_image != next_small_image ||
                   g_internal_presence.small_image_desc != next_small_image_desc ||
                   g_internal_presence.large_image != next_large_image ||
                   g_internal_presence.large_image_desc != next_large_image_desc ||
                   g_internal_presence.party_id != next_party_id ||
                   g_internal_presence.party_size != next_party_size ||
                   g_internal_presence.party_max != next_party_max ||
                   g_internal_presence.song_playing != next_song_playing ||
                   g_internal_presence.icon_ids != next_icon_ids;
    if (changed) {
        g_internal_presence.valid = next_valid;
        g_internal_presence.mode_details = std::move(next_mode_details);
        g_internal_presence.small_image = std::move(next_small_image);
        g_internal_presence.small_image_desc = std::move(next_small_image_desc);
        g_internal_presence.large_image = std::move(next_large_image);
        g_internal_presence.large_image_desc = std::move(next_large_image_desc);
        g_internal_presence.party_id = std::move(next_party_id);
        g_internal_presence.party_size = next_party_size;
        g_internal_presence.party_max = next_party_max;
        g_internal_presence.song_playing = std::move(next_song_playing);
        g_internal_presence.icon_ids = std::move(next_icon_ids);
    }
}

static std::string derive_icon_from_text(const std::unordered_map<std::string, std::string>& icons,
                                         const std::string& text,
                                         std::initializer_list<const char*> needles,
                                         const char* key) {
    auto it = icons.find(key);
    if (it == icons.end() || it->second.empty()) return {};
    for (const char* n : needles) {
        if (contains_icase(text.c_str(), n)) return it->second;
    }
    return {};
}

static void strip_playing_segment_in_place(std::string& text) {
    if (text.empty()) return;
    std::string lowered = lower_copy(text);
    static constexpr char kNeedle[] = " - playing ";
    size_t pos = lowered.find(kNeedle);
    while (pos != std::string::npos) {
        text.replace(pos, sizeof(kNeedle) - 1, " - ");
        lowered.replace(pos, sizeof(kNeedle) - 1, " - ");
        pos = lowered.find(kNeedle, pos + 3);
    }
}

static std::string best_large_icon_for_text(const std::unordered_map<std::string, std::string>& icons,
                                            const std::string& text) {
    std::string d;
    d = derive_icon_from_text(icons, text, {"party", "room", "lobby"}, "PARTY_IMG_ID");
    if (d.empty()) d = derive_icon_from_text(icons, text, {"online", "public", "private"}, "ONLINE_IMG_ID");
    if (d.empty()) d = derive_icon_from_text(icons, text, {"challenge"}, "CHALLENGE_IMG_ID");
    if (d.empty()) d = derive_icon_from_text(icons, text, {"story"}, "STORY_IMG_ID");
    if (d.empty()) d = derive_icon_from_text(icons, text, {"playlist"}, "PLAYLIST_IMG_ID");
    return d;
}

static bool icon_matches_key_locked(const std::unordered_map<std::string, std::string>& icons,
                                    const std::string& image,
                                    const char* key) {
    if (image.empty() || !key || !*key) return false;
    auto it = icons.find(key);
    if (it != icons.end() && !it->second.empty() && image == it->second) return true;
    return image == key;
}

static bool image_is_challenge_mode_locked(const std::unordered_map<std::string, std::string>& icons,
                                           const std::string& image) {
    return icon_matches_key_locked(icons, image, "CHALLENGE_IMG_ID") ||
           icon_matches_key_locked(icons, image, "ONLINE_IMG_ID");
}

static bool internal_small_icon_allowed_locked(const DiscordActivity* out, bool have_small_image) {
    if (!out) return false;
    if (!have_small_image) return false;

    const std::string outgoing_large = out->assets.large_image;
    if (image_is_challenge_mode_locked(g_internal_presence.icon_ids, outgoing_large)) return true;
    return false;
}

static void overlay_internal_presence(DiscordActivity* out) {
    if (!out) return;
    std::lock_guard<std::mutex> lock(g_internal_presence.mu);
    if (!g_internal_presence.valid && g_internal_presence.icon_ids.empty()) return;
    const bool menu_only = std::strcmp(out->details, "Main Menu") == 0 &&
                           (out->state[0] == '\0' || std::strcmp(out->state, "Main Menu") == 0);
    if (menu_only) return;

    if (out->details[0] == '\0' && !g_internal_presence.song_playing.empty()) {
        copy_trunc(out->details, sizeof(out->details), g_internal_presence.song_playing);
    }
    if (out->state[0] == '\0' && !g_internal_presence.mode_details.empty()) {
        copy_trunc(out->state, sizeof(out->state), g_internal_presence.mode_details);
    }

    if (out->assets.large_image[0] == '\0' && !g_internal_presence.large_image.empty()) {
        copy_trunc(out->assets.large_image, sizeof(out->assets.large_image), g_internal_presence.large_image);
    }
    if (out->assets.large_text[0] == '\0' && !g_internal_presence.large_image_desc.empty()) {
        copy_trunc(out->assets.large_text, sizeof(out->assets.large_text), g_internal_presence.large_image_desc);
    }

    std::string effective_small_image = g_internal_presence.small_image;
    std::string effective_small_text = g_internal_presence.small_image_desc;
    if (effective_small_image.empty() || effective_small_text.empty()) {
        std::lock_guard<std::mutex> hero_lock(g_hero_selection.mu);
        if (g_hero_selection.valid) {
            if (effective_small_image.empty()) {
                effective_small_image = hero_icon_id_for_shape_index_locked(g_internal_presence.icon_ids,
                                                                            g_hero_selection.player_shape_id);
            }
            if (effective_small_text.empty()) {
                const char* hero_name = hero_display_name_for_shape_index(g_hero_selection.player_shape_id);
                if (hero_name && *hero_name) effective_small_text = hero_name;
            }
        }
    }

    if (internal_small_icon_allowed_locked(out, !effective_small_image.empty())) {
        if (out->assets.small_image[0] == '\0' && !effective_small_image.empty()) {
            copy_trunc(out->assets.small_image, sizeof(out->assets.small_image), effective_small_image);
        }
        if (out->assets.small_text[0] == '\0' && !effective_small_text.empty()) {
            copy_trunc(out->assets.small_text, sizeof(out->assets.small_text), effective_small_text);
        }
    } else if (!effective_small_image.empty()) {
        out->assets.small_image[0] = '\0';
        out->assets.small_text[0] = '\0';
    }

    std::string joined = lower_copy(std::string(out->details) + " | " + out->state);
    if (out->assets.large_image[0] == '\0') {
        std::string d;
        d = derive_icon_from_text(g_internal_presence.icon_ids, joined, {"story"}, "STORY_IMG_ID");
        if (d.empty()) d = derive_icon_from_text(g_internal_presence.icon_ids, joined, {"playlist"}, "PLAYLIST_IMG_ID");
        if (d.empty()) d = derive_icon_from_text(g_internal_presence.icon_ids, joined, {"party"}, "PARTY_IMG_ID");
        if (d.empty()) d = derive_icon_from_text(g_internal_presence.icon_ids, joined, {"challenge"}, "CHALLENGE_IMG_ID");
        if (d.empty()) d = derive_icon_from_text(g_internal_presence.icon_ids, joined, {"online"}, "ONLINE_IMG_ID");
        if (!d.empty()) copy_trunc(out->assets.large_image, sizeof(out->assets.large_image), d);
    }

    if (out->party.id[0] == '\0' && !g_internal_presence.party_id.empty()) {
        copy_trunc(out->party.id, sizeof(out->party.id), g_internal_presence.party_id);
        out->party.size.current_size = g_internal_presence.party_size;
        if (g_internal_presence.party_max > 0) {
            out->party.size.max_size = g_internal_presence.party_max;
        } else if (out->party.id[0] != '\0' && g_internal_presence.party_size > 0) {
            out->party.size.max_size = 4;
        } else {
            out->party.size.max_size = g_internal_presence.party_size;
        }
        out->instance = true;
    }
}

static bool build_activity_from_steam_locked(const SteamPresenceState& st, DiscordActivity* out) {
    if (!out) return false;
    std::memset(out, 0, sizeof(*out));

    out->type = DiscordActivityType_Playing;
    out->application_id = APP_ID;

    const auto& kv = st.kv;

    std::string details = find_exact_locked(kv, {"details", "detail", "status", "gamestatus"});
    std::string state = find_exact_locked(kv, {"state", "steam_display"});

    std::string menu = find_exact_locked(kv, {"menu", "scene", "screen", "phase", "mode"});
    std::string room = find_exact_locked(kv, {"room", "lobby", "match", "song", "track", "level", "map"});
    strip_playing_segment_in_place(details);
    strip_playing_segment_in_place(state);
    strip_playing_segment_in_place(menu);
    strip_playing_segment_in_place(room);

    const bool details_is_menu_marker = details == "#MainStatus" || details == "In Menus";
    const bool state_is_menu_marker = state == "#MainStatus" || state == "In Menus";
    if (details_is_menu_marker || (details.empty() && state_is_menu_marker)) details = "Main Menu";
    if (state_is_menu_marker) state = "Main Menu";

    if (details.empty()) details = menu;
    if (state.empty()) state = room;
    if (details.empty()) details = find_fuzzy_locked(kv, {"detail", "status", "gamestatus", "menu", "scene", "phase", "mode"});
    if (state.empty()) state = find_fuzzy_locked(kv, {"state", "steam_display", "room", "lobby", "match", "song", "track", "level", "map"});

    if (details == state) {
        state.clear();
    }
    if (details == "Main Menu") {
        state.clear();
    }
    if (state == "Main Menu" && !details.empty() && details != "Main Menu") {
        state.clear();
    }
    const bool menu_only = details == "Main Menu" && (state.empty() || state == "Main Menu");

    if (details.empty() && state.empty()) {
        details = steam_dump_locked(st);
        if (details.size() > 120) details.resize(120);
    }

    copy_trunc(out->name, sizeof(out->name), "Just Shapes & Beats");
    copy_trunc(out->details, sizeof(out->details), details);
    copy_trunc(out->state, sizeof(out->state), state);

    std::string large_image = find_exact_locked(kv, {"large_image", "image_large", "largeimg"});
    if (large_image.empty()) large_image = find_fuzzy_locked(kv, {"large_image", "image", "art"});

    std::string large_text = find_exact_locked(kv, {"large_text", "map", "level", "song", "track", "status"});
    strip_playing_segment_in_place(large_text);
    if (large_text.empty()) large_text = join_nonempty({room, details}, " • ");

    std::string small_image = find_exact_locked(kv, {"small_image", "image_small", "smallicon", "status_icon"});
    if (small_image.empty()) small_image = find_fuzzy_locked(kv, {"small_image", "icon", "round"});

    std::string small_text = find_exact_locked(kv, {"small_text", "mode", "phase", "scene"});
    if (small_text.empty()) small_text = menu;

    std::string joined_presence = lower_copy(details + " | " + state + " | " + menu + " | " + room);

    auto is_empty_image_marker = [](const std::string& v) {
        if (v.empty()) return false;
        std::string x = lower_copy(v);
        return x == "none" || x == "null" || x == "empty" || x == "no_image" || x == "no image" || x == "default" || x == "0" || x == "false" || x == "nil" || x == "-";
    };

    const bool explicit_no_large = is_empty_image_marker(large_image);
    const bool explicit_no_small = is_empty_image_marker(small_image);
    if (explicit_no_large) large_image.clear();
    if (explicit_no_small) small_image.clear();
    std::string large_image_source = large_image.empty() ? "none" : "explicit";

    if (large_image.empty() && !explicit_no_large) {
        // Keep Main Menu on Discord's default app icon unless the game provided an explicit large image.
        if (menu_only) {
            large_image_source = "menu_default";
        } else if (contains_icase(joined_presence.c_str(), "playlist") ||
                   contains_icase(joined_presence.c_str(), "story") ||
                   contains_icase(joined_presence.c_str(), "party") ||
                   contains_icase(joined_presence.c_str(), "challenge") ||
                   contains_icase(joined_presence.c_str(), "online")) {
            large_image = best_large_icon_for_text(g_internal_presence.icon_ids, joined_presence);
            if (!large_image.empty()) large_image_source = "inferred";
        }
    }

    // Do not synthesize a fake current-hero mini icon from text. Keep small_image empty unless the game gave us a real one.
    if (small_image.empty()) {
        small_text.clear();
    }

    if (large_text.empty() && contains_icase(joined_presence.c_str(), "main menu")) large_text = "Main Menu";
    if (details == "Main Menu") large_text.clear();

    copy_trunc(out->assets.large_image, sizeof(out->assets.large_image), large_image);
    copy_trunc(out->assets.large_text, sizeof(out->assets.large_text), large_text);
    copy_trunc(out->assets.small_image, sizeof(out->assets.small_image), small_image);
    copy_trunc(out->assets.small_text, sizeof(out->assets.small_text), small_text);

    std::string party_id = find_exact_locked(kv, {"steam_player_group", "party_id", "room_id", "lobby_id"});
    int party_cur = parse_int_safe(find_exact_locked(kv, {"steam_player_group_size", "party_size", "players"}));
    int party_max = parse_int_safe(find_exact_locked(kv, {"party_max", "max_players"}));
    bool jsb_online_challenge_room = false;
    {
        std::lock_guard<std::mutex> lock(g_steam_lobby.mu);
        auto try_key = [&](std::initializer_list<const char*> keys) {
            for (auto* k : keys) {
                auto it = g_steam_lobby.data.find(k);
                if (it != g_steam_lobby.data.end()) {
                    int v = parse_int_safe(it->second);
                    if (v > 0) return v;
                }
            }
            return 0;
        };

        if (party_id.empty() && g_steam_lobby.lobby_id) party_id = std::to_string((unsigned long long)g_steam_lobby.lobby_id);
        if (party_cur <= 0 && g_steam_lobby.member_count > 0) party_cur = g_steam_lobby.member_count;
        if (party_max <= 0) {
            if (g_steam_lobby.member_limit > 0) {
                party_max = g_steam_lobby.member_limit;
            } else {
                party_max = try_key({"max_players","maxplayers","slots","slot_count","player_limit","party_max"});
            }
        }

        int jsb_mode = try_key({"JSB_Mode", "jsb_mode"});
        if (jsb_mode == 1) jsb_online_challenge_room = true;
    }
    if (jsb_online_challenge_room && party_cur > 0) {
        // JS&B online challenge rooms are 4-player rooms; prefer the game rule over noisy Steam fallbacks.
        party_max = 4;
        if (party_cur > party_max) party_cur = party_max;
    }
    if (party_cur > 0 && party_max <= 0) {
        if (!party_id.empty()) {
            // JS&B rooms are 4-player rooms; when Steam omits the member limit, prefer the game rule.
            party_max = 4;
        } else {
            party_max = party_cur;
        }
    }
    if (!party_id.empty() || party_cur > 0) {
        copy_trunc(out->party.id, sizeof(out->party.id), party_id);
        out->party.size.current_size = party_cur > 0 ? party_cur : 0;
        out->party.size.max_size = party_max > 0 ? party_max : out->party.size.current_size;
    }

    std::string join = find_exact_locked(kv, {"connect", "join", "join_secret"});
    std::string spectate = find_exact_locked(kv, {"spectate", "spectate_secret"});
    std::string match = find_exact_locked(kv, {"match", "match_secret"});
    copy_trunc(out->secrets.join, sizeof(out->secrets.join), join);
    copy_trunc(out->secrets.spectate, sizeof(out->secrets.spectate), spectate);
    copy_trunc(out->secrets.match, sizeof(out->secrets.match), match);

    std::string start = find_exact_locked(kv, {"start", "start_time", "timestamp_start"});
    std::string end = find_exact_locked(kv, {"end", "end_time", "timestamp_end"});
    if (!start.empty()) out->timestamps.start = (std::int64_t)std::strtoll(start.c_str(), nullptr, 10);
    if (!end.empty()) out->timestamps.end = (std::int64_t)std::strtoll(end.c_str(), nullptr, 10);

    out->instance = !join.empty() || !party_id.empty();
    overlay_internal_presence(out);
    return true;
}

/* ---------- Activity helpers ---------- */

static ProxyCore* to_proxy(IDiscordCore* core) {
    return reinterpret_cast<ProxyCore*>(core);
}

static ProxyActivityManager* to_activity_proxy(IDiscordActivityManager* mgr) {
    return reinterpret_cast<ProxyActivityManager*>(mgr);
}

static bool is_menu_only_activity(const DiscordActivity& a) {
    return std::strcmp(a.details, "Main Menu") == 0 &&
           a.state[0] == '\0' &&
           a.assets.large_image[0] == '\0' &&
           a.assets.small_image[0] == '\0';
}

static bool is_playlist_overview_activity(const DiscordActivity& a) {
    const std::string details = lower_copy(a.details);
    if (details.rfind("playlist - ", 0) != 0) return false;
    size_t dash_count = 0;
    for (size_t pos = 0; (pos = details.find(" - ", pos)) != std::string::npos; pos += 3) {
        ++dash_count;
    }
    return dash_count == 1;
}

static bool is_story_overview_activity(const DiscordActivity& a) {
    if (std::strcmp(a.details, "Story Mode") != 0) return false;
    if (a.state[0] != '\0') return false;
    return true;
}

static bool is_party_overview_activity(const DiscordActivity& a) {
    if (std::strcmp(a.details, "Party Mode") != 0) return false;
    if (a.state[0] != '\0') return false;
    return true;
}

static bool activity_has_explicit_rich_payload(const DiscordActivity* a) {
    if (!a) return false;
    if (a->assets.large_image[0] != '\0') return true;
    if (a->party.id[0] != '\0') return true;
    if (a->party.size.current_size > 0 || a->party.size.max_size > 0) return true;
    if (a->secrets.join[0] != '\0' || a->secrets.match[0] != '\0' || a->secrets.spectate[0] != '\0') return true;
    if (a->instance) return true;
    return false;
}

static bool activity_is_game_menu_signal(const DiscordActivity* a) {
    if (!a) return false;
    const bool details_menu = is_steam_menu_marker_value(a->details);
    const bool state_menu = is_steam_menu_marker_value(a->state);
    if (!details_menu && !state_menu) return false;
    return !activity_has_explicit_rich_payload(a);
}

static void stop_worker_thread() {
    g_shutdown.store(true);
    if (!g_worker_thread) return;

    if (GetCurrentThreadId() == g_worker_thread_id) {
        return;
    }

    WaitForSingleObject(g_worker_thread, 1000);

    CloseHandle(g_worker_thread);
    g_worker_thread = nullptr;
    g_worker_thread_id = 0;
}

static void shutdown_real_core(ProxyCore* proxy, const char* reason, bool destroy_real) {
    if (!proxy) return;


    stop_worker_thread();
    clear_synthetic_callbacks();
    send_sidecar_goodbye(proxy);

    proxy->activity_pending.store(false);
    proxy->activity_sent.store(false);

    if (destroy_real && proxy->real) {
        if (proxy->real && proxy->real->destroy) {
            proxy->real->destroy(proxy->real);
        }

        proxy->real = nullptr;
        invalidate_real_steam_registration(proxy);
    }
}

static void try_send_activity(ProxyCore* proxy) {
    if (!proxy) return;

    bool expected_pending = false;
    if (!proxy->activity_pending.compare_exchange_strong(expected_pending, true)) {
        return;
    }

    bool steam_seen = false;
    bool steam_dirty = false;
    bool clear_requested = false;
    std::uint64_t steam_revision = 0;
    ULONGLONG steam_last_change_ms = 0;
    DiscordActivity activity{};
    std::string dump;
    const ULONGLONG now = GetTickCount64();

    {
        std::lock_guard<std::mutex> lock(g_steam_presence.mu);
        steam_seen = g_steam_presence.seen;
        steam_dirty = g_steam_presence.dirty;
        clear_requested = g_steam_presence.clear_requested;
        steam_revision = g_steam_presence.revision;
        steam_last_change_ms = g_steam_presence.last_change_ms;
        dump = steam_dump_locked(g_steam_presence);
    }

    if (steam_seen && steam_dirty) {
        if (!clear_requested &&
            steam_last_change_ms != 0 &&
            now - steam_last_change_ms < kSteamPresenceSettleMs) {
            proxy->activity_pending.store(false);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(g_steam_presence.mu);
            clear_requested = g_steam_presence.clear_requested;
            steam_revision = g_steam_presence.revision;
            steam_last_change_ms = g_steam_presence.last_change_ms;
            dump = steam_dump_locked(g_steam_presence);

            if (!clear_requested &&
                steam_last_change_ms != 0 &&
                GetTickCount64() - steam_last_change_ms < kSteamPresenceSettleMs) {
                proxy->activity_pending.store(false);
                return;
            }

            if (!clear_requested) {
                build_activity_from_steam_locked(g_steam_presence, &activity);
            }
        }

	        const auto previous_mode =
	            static_cast<TraceModeKind>(proxy->last_sent_mode_kind.load());
	        const bool target_playlist_overview =
	            !clear_requested && is_playlist_overview_activity(activity);
	        const bool target_story_overview =
	            !clear_requested && is_story_overview_activity(activity);
	        const bool target_party_overview =
	            !clear_requested && is_party_overview_activity(activity);
	        if (target_story_overview && previous_mode == TraceModeKind::Story) {
	            copy_trunc(activity.details, sizeof(activity.details), "Main Menu");
	            activity.state[0] = '\0';
	            activity.assets.large_image[0] = '\0';
	            activity.assets.large_text[0] = '\0';
	            activity.assets.small_image[0] = '\0';
	            activity.assets.small_text[0] = '\0';
	            activity.party.id[0] = '\0';
	            activity.party.size.current_size = 0;
	            activity.party.size.max_size = 0;
	            activity.secrets.join[0] = '\0';
	            activity.secrets.match[0] = '\0';
	            activity.secrets.spectate[0] = '\0';
	            activity.instance = 0;
	        } else if (target_party_overview && previous_mode == TraceModeKind::Party) {
	            copy_trunc(activity.details, sizeof(activity.details), "Main Menu");
	            activity.state[0] = '\0';
	            activity.assets.large_image[0] = '\0';
	            activity.assets.large_text[0] = '\0';
	            activity.assets.small_image[0] = '\0';
	            activity.assets.small_text[0] = '\0';
	            activity.party.id[0] = '\0';
	            activity.party.size.current_size = 0;
	            activity.party.size.max_size = 0;
	            activity.secrets.join[0] = '\0';
	            activity.secrets.match[0] = '\0';
	            activity.secrets.spectate[0] = '\0';
	            activity.instance = 0;
	        }
	        const bool effective_target_menu_only =
	            !clear_requested && is_menu_only_activity(activity);
	        const bool effective_target_story_overview =
	            !clear_requested && is_story_overview_activity(activity);
	        const bool effective_target_party_overview =
	            !clear_requested && is_party_overview_activity(activity);
	        const auto target_mode =
	            clear_requested ? TraceModeKind::Unknown : classify_activity_mode(&activity);
	        const auto last_register_steam_ms = proxy->last_register_steam_ms.load();
	        const auto last_menu_sent_ms = proxy->last_menu_sent_ms.load();
	        const auto last_menu_exit_source_mode =
	            static_cast<TraceModeKind>(proxy->last_menu_exit_source_mode_kind.load());
        if (target_playlist_overview &&
            steam_last_change_ms != 0 &&
            now > steam_last_change_ms &&
            now - steam_last_change_ms < kPlaylistOverviewSettleMs) {
            proxy->activity_pending.store(false);
            return;
        }
        if (target_party_overview &&
            steam_last_change_ms != 0 &&
            now > steam_last_change_ms &&
            now - steam_last_change_ms < kPartyOverviewSettleMs) {
            proxy->activity_pending.store(false);
            return;
        }
        if ((effective_target_story_overview || effective_target_party_overview) &&
            proxy->last_sent_menu_only.load() &&
            last_menu_sent_ms != 0 &&
	            now > last_menu_sent_ms &&
	            now - last_menu_sent_ms < kMenuModeOverviewGuardMs) {
            const bool same_mode_reentry =
                (effective_target_story_overview && last_menu_exit_source_mode == TraceModeKind::Story) ||
                (effective_target_party_overview && last_menu_exit_source_mode == TraceModeKind::Party);
            if (same_mode_reentry) {
                proxy->activity_pending.store(false);
                return;
            }
        }
	        if (effective_target_menu_only &&
	            last_register_steam_ms != 0 &&
	            now > last_register_steam_ms &&
	            now - last_register_steam_ms < kRegisterSteamSettleMs) {
            proxy->activity_pending.store(false);
            return;
        }

	        bool exported = false;
	        if (clear_requested) {
	            exported = send_sidecar_clear(proxy);
	        } else {
	            exported = send_sidecar_state(proxy, activity, effective_target_menu_only);
        }

        if (exported) {
            std::lock_guard<std::mutex> lock(g_steam_presence.mu);
            if (g_steam_presence.revision == steam_revision) {
                g_steam_presence.dirty = false;
                if (clear_requested) {
                    g_steam_presence.clear_requested = false;
                }
            } else if (g_steam_presence.revision > steam_revision) {
            }

            if (clear_requested) {
                proxy->activity_sent.store(false);
                proxy->last_sent_menu_only.store(false);
                proxy->last_sent_mode_kind.store(static_cast<int>(TraceModeKind::Unknown));
            } else {
                const auto previous_mode =
                    static_cast<TraceModeKind>(proxy->last_sent_mode_kind.load());
                proxy->activity_sent.store(true);
	                proxy->last_sent_menu_only.store(effective_target_menu_only);
	                proxy->last_sent_mode_kind.store(static_cast<int>(target_mode));
	                if (effective_target_menu_only) {
	                    proxy->last_menu_sent_ms.store(GetTickCount64());
	                    proxy->last_menu_exit_source_mode_kind.store(static_cast<int>(previous_mode));
	                }
            }
        }

        proxy->activity_pending.store(false);
        return;
    }

    if (proxy->activity_sent.load()) {
        proxy->activity_pending.store(false);
        return;
    }
    proxy->activity_pending.store(false);
}

/* ---------- ActivityManager wrappers ---------- */

static EDiscordResult DISCORD_API proxy_am_register_command(
    IDiscordActivityManager* mgr, const char* command) {
    (void)mgr;
    (void)command;
    return DiscordResult_Ok;
}

static EDiscordResult DISCORD_API proxy_am_register_steam(
    IDiscordActivityManager* mgr, uint32_t steam_id) {
    auto* proxy = to_activity_proxy(mgr);
    if (!proxy) {
        return DiscordResult_InternalError;
    }
    auto* owner = proxy ? proxy->owner : nullptr;
    const auto cached_steam_id = owner ? owner->registered_steam_id.load() : 0;
    const bool already_registered =
        owner &&
        owner->steam_registered_on_real.load() &&
        cached_steam_id == steam_id;

    if (owner) {
        owner->registered_steam_id.store(steam_id);
    }

    if (already_registered) {
        return DiscordResult_Ok;
    }

    if (owner) {
        owner->steam_registered_on_real.store(true);
        const auto now = GetTickCount64();
        owner->last_register_steam_ms.store(now);
    }
    return DiscordResult_Ok;
}

static void DISCORD_API proxy_am_update_activity(
    IDiscordActivityManager* mgr,
    DiscordActivity* activity,
    void* callback_data,
    void(DISCORD_API* callback)(void*, EDiscordResult)) {
    auto* proxy = to_activity_proxy(mgr);
    const auto owner = proxy ? proxy->owner : nullptr;
    (void)activity;

    if (owner) {
        queue_synthetic_callback(owner, callback_data, callback, DiscordResult_Ok,
                                 "proxy_am_update_activity");
    }
}

static void DISCORD_API proxy_am_clear_activity(
    IDiscordActivityManager* mgr,
    void* callback_data,
    void(DISCORD_API* callback)(void*, EDiscordResult)) {
    auto* proxy = to_activity_proxy(mgr);

    if (proxy && proxy->owner) {
        queue_synthetic_callback(proxy->owner, callback_data, callback, DiscordResult_Ok,
                                 "proxy_am_clear_activity");
    }
}

static void DISCORD_API proxy_am_send_request_reply(
    IDiscordActivityManager* mgr,
    DiscordUserId user_id,
    EDiscordActivityJoinRequestReply reply,
    void* callback_data,
    void(DISCORD_API* callback)(void*, EDiscordResult)) {
    (void)user_id;
    (void)reply;
    (void)mgr;
    (void)callback_data;
    (void)callback;
}

static void DISCORD_API proxy_am_send_invite(
    IDiscordActivityManager* mgr,
    DiscordUserId user_id,
    EDiscordActivityActionType type,
    const char* content,
    void* callback_data,
    void(DISCORD_API* callback)(void*, EDiscordResult)) {
    (void)user_id;
    (void)type;
    (void)content;
    (void)mgr;
    (void)callback_data;
    (void)callback;
}

static void DISCORD_API proxy_am_accept_invite(
    IDiscordActivityManager* mgr,
    DiscordUserId user_id,
    void* callback_data,
    void(DISCORD_API* callback)(void*, EDiscordResult)) {
    (void)user_id;
    (void)mgr;
    (void)callback_data;
    (void)callback;
}

static IDiscordActivityManager* make_proxy_activity_manager(
    ProxyCore* owner) {
    if (!owner) return nullptr;

    if (owner->activity_proxy) {
        owner->activity_proxy->owner = owner;
        return &owner->activity_proxy->api;
    }

    auto* proxy = static_cast<ProxyActivityManager*>(
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ProxyActivityManager)));
    if (!proxy) {
        return nullptr;
    }

    proxy->owner = owner;

    proxy->api.register_command = proxy_am_register_command;
    proxy->api.register_steam = proxy_am_register_steam;
    proxy->api.update_activity = proxy_am_update_activity;
    proxy->api.clear_activity = proxy_am_clear_activity;
    proxy->api.send_request_reply = proxy_am_send_request_reply;
    proxy->api.send_invite = proxy_am_send_invite;
    proxy->api.accept_invite = proxy_am_accept_invite;

    owner->activity_proxy = proxy;


    return &proxy->api;
}

/* ---------- Core wrappers ---------- */

static DWORD WINAPI callback_worker(LPVOID) {

    while (!g_shutdown.load()) {
        if (!g_proxy) {
            Sleep(50);
            continue;
        }

        if (g_proxy->real) {
            g_proxy->real->run_callbacks(g_proxy->real);
        }
        pump_synthetic_callbacks(g_proxy, "callback_worker");
        const int tick = g_proxy->ticks.fetch_add(1) + 1;


        if (tick >= kInjectAfterTicks &&
            !g_proxy->activity_pending.load()) {
            try_send_activity(g_proxy);
        }

        Sleep(50);
    }

    return 0;
}

static void ensure_worker() {
    if (g_worker_thread) return;

    g_shutdown.store(false);
    inproc_sidecar_ensure_started();
    DWORD thread_id = 0;
    g_worker_thread = CreateThread(nullptr, 0, callback_worker, nullptr, 0, &thread_id);
    g_worker_thread_id = thread_id;
}

static void DISCORD_API proxy_destroy(IDiscordCore* core) {
    auto* proxy = to_proxy(core);

    if (!proxy) return;

    proxy->destroy_requested.store(false);
    proxy->lifecycle_generation.fetch_add(1);
    clear_transition_retry_state(proxy);
    clear_synthetic_callbacks();
}

static EDiscordResult DISCORD_API proxy_run_callbacks(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy) {
        return DiscordResult_InternalError;
    }
    ensure_worker();
    return DiscordResult_Ok;
}

static void DISCORD_API proxy_set_log_hook(
    IDiscordCore* core,
    EDiscordLogLevel min_level,
    void* hook_data,
    void(DISCORD_API* hook)(void*, EDiscordLogLevel, const char*)) {
    (void)core;
    (void)min_level;
    (void)hook_data;
    (void)hook;
}

static IDiscordApplicationManager* DISCORD_API proxy_get_application_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_application_manager(proxy->real);
}

static IDiscordUserManager* DISCORD_API proxy_get_user_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_user_manager(proxy->real);
}

static IDiscordImageManager* DISCORD_API proxy_get_image_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_image_manager(proxy->real);
}

static IDiscordActivityManager* DISCORD_API proxy_get_activity_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy) {
        return nullptr;
    }

    if (proxy->activity_proxy) {
        ensure_worker();
        return &proxy->activity_proxy->api;
    }

    auto* mgr = make_proxy_activity_manager(proxy);
    ensure_worker();
    return mgr;
}

static IDiscordRelationshipManager* DISCORD_API proxy_get_relationship_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_relationship_manager(proxy->real);
}

static IDiscordLobbyManager* DISCORD_API proxy_get_lobby_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_lobby_manager(proxy->real);
}

static IDiscordNetworkManager* DISCORD_API proxy_get_network_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_network_manager(proxy->real);
}

static IDiscordOverlayManager* DISCORD_API proxy_get_overlay_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_overlay_manager(proxy->real);
}

static IDiscordStorageManager* DISCORD_API proxy_get_storage_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_storage_manager(proxy->real);
}

static IDiscordStoreManager* DISCORD_API proxy_get_store_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_store_manager(proxy->real);
}

static IDiscordVoiceManager* DISCORD_API proxy_get_voice_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_voice_manager(proxy->real);
}

static IDiscordAchievementManager* DISCORD_API proxy_get_achievement_manager(IDiscordCore* core) {
    auto* proxy = to_proxy(core);
    if (!proxy || !proxy->real) return nullptr;
    return proxy->real->get_achievement_manager(proxy->real);
}

static IDiscordCore* make_proxy_core(IDiscordCore* real) {
    auto* proxy = static_cast<ProxyCore*>(
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ProxyCore)));
    if (!proxy) return nullptr;

    proxy->real = real;
    proxy->activity_proxy = nullptr;
    reset_proxy_core_state(proxy);

    proxy->api.destroy = proxy_destroy;
    proxy->api.run_callbacks = proxy_run_callbacks;
    proxy->api.set_log_hook = proxy_set_log_hook;
    proxy->api.get_application_manager = proxy_get_application_manager;
    proxy->api.get_user_manager = proxy_get_user_manager;
    proxy->api.get_image_manager = proxy_get_image_manager;
    proxy->api.get_activity_manager = proxy_get_activity_manager;
    proxy->api.get_relationship_manager = proxy_get_relationship_manager;
    proxy->api.get_lobby_manager = proxy_get_lobby_manager;
    proxy->api.get_network_manager = proxy_get_network_manager;
    proxy->api.get_overlay_manager = proxy_get_overlay_manager;
    proxy->api.get_storage_manager = proxy_get_storage_manager;
    proxy->api.get_store_manager = proxy_get_store_manager;
    proxy->api.get_voice_manager = proxy_get_voice_manager;
    proxy->api.get_achievement_manager = proxy_get_achievement_manager;

    g_proxy = proxy;
    inproc_sidecar_ensure_started();

    return &proxy->api;
}

/* ---------- Exported functions ---------- */

static bool is_steam_menu_marker_value(const char* value) {
    if (!value || !*value) return true;
    return std::strcmp(value, "#MainStatus") == 0 ||
           std::strcmp(value, "In Menus") == 0;
}

static bool __cdecl hook_SteamAPI_ISteamFriends_SetRichPresence(void* self, const char* key, const char* value) {
    il2cpp_refresh_snapshot("SteamSetRichPresence");
    steam_presence_set(key, value);
    ensure_worker();

    if (!g_orig_SteamSetRichPresence) {
        return false;
    }
    bool rc = g_orig_SteamSetRichPresence(self, key, value);
    return rc;
}

static void __cdecl hook_SteamAPI_ISteamFriends_ClearRichPresence(void* self) {
    il2cpp_refresh_snapshot("SteamClearRichPresence");
    steam_presence_clear_all();
    ensure_worker();

    if (!g_orig_SteamClearRichPresence) {
        return;
    }
    g_orig_SteamClearRichPresence(self);
}

static std::uint64_t __cdecl hook_SteamAPI_ISteamMatchmaking_JoinLobby(void* self, std::uint64_t lobby) {
    steam_lobby_join(lobby);
    ensure_worker();
    if (!g_orig_SteamJoinLobby) return 0;
    auto rc = g_orig_SteamJoinLobby(self, lobby);
    return rc;
}

static void __cdecl hook_SteamAPI_ISteamMatchmaking_LeaveLobby(void* self, std::uint64_t lobby) {
    steam_lobby_leave(lobby);
    ensure_worker();
    if (g_orig_SteamLeaveLobby) g_orig_SteamLeaveLobby(self, lobby);
}

static bool __cdecl hook_SteamAPI_ISteamMatchmaking_SetLobbyData(void* self, std::uint64_t lobby, const char* key, const char* value) {
    steam_lobby_set_data(lobby, key, value);
    ensure_worker();
    bool rc = g_orig_SteamSetLobbyData ? g_orig_SteamSetLobbyData(self, lobby, key, value) : false;
    return rc;
}

static const char* __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyData(void* self, std::uint64_t lobby, const char* key) {
    const char* rc = g_orig_SteamGetLobbyData ? g_orig_SteamGetLobbyData(self, lobby, key) : nullptr;
    steam_lobby_set_data(lobby, key, rc);
    ensure_worker();
    return rc;
}

static int __cdecl hook_SteamAPI_ISteamMatchmaking_GetNumLobbyMembers(void* self, std::uint64_t lobby) {
    int rc = g_orig_SteamGetNumLobbyMembers ? g_orig_SteamGetNumLobbyMembers(self, lobby) : 0;
    steam_lobby_set_member_count(lobby, rc);
    ensure_worker();
    return rc;
}

static int __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit(void* self, std::uint64_t lobby) {
    int rc = g_orig_SteamGetLobbyMemberLimit ? g_orig_SteamGetLobbyMemberLimit(self, lobby) : 0;
    steam_lobby_set_member_limit(lobby, rc);
    ensure_worker();
    return rc;
}

static std::uint64_t __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex(void* self, std::uint64_t lobby, int index) {
    std::uint64_t rc = g_orig_SteamGetLobbyMemberByIndex ? g_orig_SteamGetLobbyMemberByIndex(self, lobby, index) : 0;
    ensure_worker();
    return rc;
}

static std::uint64_t __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyOwner(void* self, std::uint64_t lobby) {
    std::uint64_t rc = g_orig_SteamGetLobbyOwner ? g_orig_SteamGetLobbyOwner(self, lobby) : 0;
    steam_lobby_set_owner(lobby, rc);
    ensure_worker();
    return rc;
}

static void __cdecl hook_SteamAPI_ISteamMatchmaking_SetLobbyMemberData(void* self, std::uint64_t lobby, const char* key, const char* value) {
    steam_lobby_set_data(lobby, key, value);
    ensure_worker();
    if (g_orig_SteamSetLobbyMemberData) g_orig_SteamSetLobbyMemberData(self, lobby, key, value);
}

static const char* __cdecl hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberData(void* self, std::uint64_t lobby, std::uint64_t member, const char* key) {
    const char* rc = g_orig_SteamGetLobbyMemberData ? g_orig_SteamGetLobbyMemberData(self, lobby, member, key) : nullptr;
    ensure_worker();
    return rc;
}

extern "C"
EDiscordResult __cdecl DiscordCreate(
    DiscordVersionType version,
    DiscordCreateParams* params,
    IDiscordCore** result) {
    if (!load_real()) return DiscordResult_InternalError;

    install_probe_hooks();


    if (g_proxy) {
        g_proxy->destroy_requested.store(false);
        if (result) *result = &g_proxy->api;
        return DiscordResult_Ok;
    }

    if (!result) return DiscordResult_Ok;

    IDiscordCore* proxy_core = make_proxy_core(nullptr);
    if (!proxy_core) {
        *result = nullptr;
        return DiscordResult_InternalError;
    }

    *result = proxy_core;
    return DiscordResult_Ok;
}

extern "C"
std::uint32_t __cdecl DiscordVersion() {
    if (!load_real()) return 0;
    auto v = g_real_DiscordVersion();
    return v;
}

extern "C"
void rust_eh_personality() {
    if (!load_real() || !g_real_rust_eh_personality) {
        return;
    }
    g_real_rust_eh_personality();
}

static bool patch_iat_one(HMODULE module,
                          const char* imported_mod,
                          const char* func_name,
                          void* hook,
                          void** original_out) {
    if (!module) return false;

    auto* base = reinterpret_cast<std::uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);

    for (; desc->Name; ++desc) {
        const char* mod_name = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(mod_name, imported_mod) != 0) continue;

        auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
        auto* orig_thunk = desc->OriginalFirstThunk
            ? reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk)
            : thunk;

        for (; orig_thunk->u1.AddressOfData; ++orig_thunk, ++thunk) {
            if (IMAGE_SNAP_BY_ORDINAL(orig_thunk->u1.Ordinal)) continue;

            auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + orig_thunk->u1.AddressOfData);
            const char* name = reinterpret_cast<const char*>(import->Name);
            if (std::strcmp(name, func_name) != 0) continue;

            DWORD old_protect = 0;
            if (!VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &old_protect)) {
                return false;
            }

            if (original_out && !*original_out) {
                *original_out = reinterpret_cast<void*>(thunk->u1.Function);
            }

#ifdef _WIN64
            thunk->u1.Function = reinterpret_cast<ULONGLONG>(hook);
#else
            thunk->u1.Function = reinterpret_cast<DWORD>(hook);
#endif

            DWORD tmp = 0;
            VirtualProtect(&thunk->u1.Function, sizeof(void*), old_protect, &tmp);
            FlushInstructionCache(GetCurrentProcess(), &thunk->u1.Function, sizeof(void*));
            return true;
        }
    }

    return false;
}

static bool should_patch_module(const char* path) {
    if (!path || !*path) return false;

    return
        contains_icase(path, "\\JSB.exe") ||
        contains_icase(path, "\\GameAssembly.dll") ||
        contains_icase(path, "\\UnityPlayer.dll") ||
        contains_icase(path, "\\baselib.dll");
}

static void patch_module(HMODULE mod) {
    char mod_name[MAX_PATH];
    module_name_from_handle(mod, mod_name, MAX_PATH);

    if (!should_patch_module(mod_name)) {
        return;
    }

    bool any = false;

    any |= patch_iat_one(mod, "KERNEL32.dll", "GetProcAddress",
                         (void*)&hook_GetProcAddress, (void**)&g_orig_GetProcAddress);
    any |= patch_iat_one(mod, "KERNEL32.dll", "LoadLibraryA",
                         (void*)&hook_LoadLibraryA, (void**)&g_orig_LoadLibraryA);
    any |= patch_iat_one(mod, "KERNEL32.dll", "LoadLibraryW",
                         (void*)&hook_LoadLibraryW, (void**)&g_orig_LoadLibraryW);
    any |= patch_iat_one(mod, "KERNEL32.dll", "LoadLibraryExA",
                         (void*)&hook_LoadLibraryExA, (void**)&g_orig_LoadLibraryExA);
    any |= patch_iat_one(mod, "KERNEL32.dll", "LoadLibraryExW",
                         (void*)&hook_LoadLibraryExW, (void**)&g_orig_LoadLibraryExW);

    any |= patch_iat_one(mod, "KernelBase.dll", "GetProcAddress",
                         (void*)&hook_GetProcAddress, (void**)&g_orig_GetProcAddress);
    any |= patch_iat_one(mod, "KernelBase.dll", "LoadLibraryA",
                         (void*)&hook_LoadLibraryA, (void**)&g_orig_LoadLibraryA);
    any |= patch_iat_one(mod, "KernelBase.dll", "LoadLibraryW",
                         (void*)&hook_LoadLibraryW, (void**)&g_orig_LoadLibraryW);
    any |= patch_iat_one(mod, "KernelBase.dll", "LoadLibraryExA",
                         (void*)&hook_LoadLibraryExA, (void**)&g_orig_LoadLibraryExA);
    any |= patch_iat_one(mod, "KernelBase.dll", "LoadLibraryExW",
                         (void*)&hook_LoadLibraryExW, (void**)&g_orig_LoadLibraryExW);

    if (any) {
    }
}

static bool should_refresh_il2cpp_on_getproc(const char* caller_name, const char* proc) {
    if (!caller_name || !proc) return false;
    if (!contains_icase(caller_name, "\\GameAssembly.dll")) return false;
    return std::strcmp(proc, "SteamAPI_Init") == 0 ||
           std::strncmp(proc, "SteamAPI_", 9) == 0 ||
           std::strncmp(proc, "SteamInternal_", 14) == 0;
}

static FARPROC WINAPI hook_GetProcAddress(HMODULE module, LPCSTR proc) {
    FARPROC fp = g_orig_GetProcAddress(module, proc);

    if (proc && !IS_INTRESOURCE(proc)) {
        char module_name[MAX_PATH] = {};
        char caller_name[MAX_PATH] = {};
        module_name_from_handle(module, module_name, MAX_PATH);
        caller_module_name(caller_pc(), caller_name, MAX_PATH);

        if (should_refresh_il2cpp_on_getproc(caller_name, proc)) {
            il2cpp_refresh_snapshot("GetProcAddress");
        }

        if (std::strcmp(proc, "SteamAPI_ISteamFriends_SetRichPresence") == 0) {
            if (!g_orig_SteamSetRichPresence) {
                g_orig_SteamSetRichPresence = proc_cast<SteamSetRichPresenceFn>(fp);
            }
            return farproc_from_fn(&hook_SteamAPI_ISteamFriends_SetRichPresence);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamFriends_ClearRichPresence") == 0) {
            if (!g_orig_SteamClearRichPresence) {
                g_orig_SteamClearRichPresence = proc_cast<SteamClearRichPresenceFn>(fp);
            }
            return farproc_from_fn(&hook_SteamAPI_ISteamFriends_ClearRichPresence);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_JoinLobby") == 0) {
            if (!g_orig_SteamJoinLobby) g_orig_SteamJoinLobby = proc_cast<SteamJoinLobbyFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_JoinLobby);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_LeaveLobby") == 0) {
            if (!g_orig_SteamLeaveLobby) g_orig_SteamLeaveLobby = proc_cast<SteamLeaveLobbyFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_LeaveLobby);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_SetLobbyData") == 0) {
            if (!g_orig_SteamSetLobbyData) g_orig_SteamSetLobbyData = proc_cast<SteamSetLobbyDataFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_SetLobbyData);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_GetLobbyData") == 0) {
            if (!g_orig_SteamGetLobbyData) g_orig_SteamGetLobbyData = proc_cast<SteamGetLobbyDataFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_GetLobbyData);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers") == 0) {
            if (!g_orig_SteamGetNumLobbyMembers) g_orig_SteamGetNumLobbyMembers = proc_cast<SteamGetNumLobbyMembersFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_GetNumLobbyMembers);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit") == 0) {
            if (!g_orig_SteamGetLobbyMemberLimit) g_orig_SteamGetLobbyMemberLimit = proc_cast<SteamGetLobbyMemberLimitFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex") == 0) {
            if (!g_orig_SteamGetLobbyMemberByIndex) g_orig_SteamGetLobbyMemberByIndex = proc_cast<SteamGetLobbyMemberByIndexFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_GetLobbyOwner") == 0) {
            if (!g_orig_SteamGetLobbyOwner) g_orig_SteamGetLobbyOwner = proc_cast<SteamGetLobbyOwnerFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_GetLobbyOwner);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_SetLobbyMemberData") == 0) {
            if (!g_orig_SteamSetLobbyMemberData) g_orig_SteamSetLobbyMemberData = proc_cast<SteamSetLobbyMemberDataFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_SetLobbyMemberData);
        }

        if (std::strcmp(proc, "SteamAPI_ISteamMatchmaking_GetLobbyMemberData") == 0) {
            if (!g_orig_SteamGetLobbyMemberData) g_orig_SteamGetLobbyMemberData = proc_cast<SteamGetLobbyMemberDataFn>(fp);
            return farproc_from_fn(&hook_SteamAPI_ISteamMatchmaking_GetLobbyMemberData);
        }

    }

    return fp;
}

static HMODULE WINAPI hook_LoadLibraryA(LPCSTR name) {
    HMODULE mod = g_orig_LoadLibraryA(name);
    if (interesting_module_name(name)) {
        char caller_name[MAX_PATH];
        caller_module_name(caller_pc(), caller_name, MAX_PATH);
    }
    return mod;
}

static HMODULE WINAPI hook_LoadLibraryW(LPCWSTR name) {
    HMODULE mod = g_orig_LoadLibraryW(name);

    char utf8[1024];
    utf8[0] = '\0';
    if (name) {
        WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), nullptr, nullptr);
    }

    if (interesting_module_name(utf8)) {
        char caller_name[MAX_PATH];
        caller_module_name(caller_pc(), caller_name, MAX_PATH);
    }
    return mod;
}

static HMODULE WINAPI hook_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) {
    HMODULE mod = g_orig_LoadLibraryExA(name, file, flags);
    if (interesting_module_name(name)) {
        char caller_name[MAX_PATH];
        caller_module_name(caller_pc(), caller_name, MAX_PATH);
    }
    return mod;
}

static HMODULE WINAPI hook_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE mod = g_orig_LoadLibraryExW(name, file, flags);

    char utf8[1024];
    utf8[0] = '\0';
    if (name) {
        WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), nullptr, nullptr);
    }

    if (interesting_module_name(utf8)) {
        char caller_name[MAX_PATH];
        caller_module_name(caller_pc(), caller_name, MAX_PATH);
    }
    return mod;
}

static void install_probe_hooks() {
    if (g_probe_hooks_installed.load()) return;

    HMODULE mods[256];
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
        return;
    }

    unsigned count = needed / sizeof(HMODULE);
    for (unsigned i = 0; i < count; ++i) {
        if (mods[i] == g_self) continue;
        patch_module(mods[i]);
    }

    g_probe_hooks_installed.store(true);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = hinst;
        DisableThreadLibraryCalls(hinst);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_shutdown.store(true);

        stop_worker_thread();

        if (g_proxy) {
            if (g_proxy->real) {
                shutdown_real_core(g_proxy, "dll_detach", true);
            } else {
                send_sidecar_goodbye(g_proxy);
            }

            if (g_proxy->activity_proxy) {
                HeapFree(GetProcessHeap(), 0, g_proxy->activity_proxy);
                g_proxy->activity_proxy = nullptr;
            }

            HeapFree(GetProcessHeap(), 0, g_proxy);
            g_proxy = nullptr;
        }

        inproc_sidecar_stop();
    }
    return TRUE;
}
