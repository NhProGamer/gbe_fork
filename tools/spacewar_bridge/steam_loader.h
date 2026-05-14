#ifndef SPACEWAR_BRIDGE_STEAM_LOADER_H
#define SPACEWAR_BRIDGE_STEAM_LOADER_H

#include <cstdint>
#include <string>

// Dynamically loads the real Steam runtime (steam_api64.dll / libsteam_api.so)
// and resolves the flat-API entry points used by the bridge. We deliberately
// avoid a link-time dependency on Valve's libraries so the project still builds
// in environments without the Steamworks SDK installed.

namespace spacewar_bridge {

using HSteamUser = int32_t;
using HSteamPipe = int32_t;

// Opaque interface pointers — we never dereference them directly, we always
// pass them back to the flat API.
struct ISteamUser_t;
struct ISteamFriends_t;

// Manual callback dispatch payload (mirrors CallbackMsg_t from steam_api_internal.h).
struct CallbackMsg {
    int32_t  steam_user;
    int32_t  callback_id;
    uint8_t* param;
    int32_t  param_size;
};

struct SteamApi {
    bool        (*Init)()              = nullptr;
    void        (*Shutdown)()          = nullptr;
    void        (*RunCallbacks)()      = nullptr;
    HSteamPipe  (*GetHSteamPipe)()     = nullptr;
    HSteamUser  (*GetHSteamUser)()     = nullptr;

    ISteamUser_t*    (*SteamUser)()    = nullptr;
    ISteamFriends_t* (*SteamFriends)() = nullptr;

    uint64_t (*User_GetSteamID)(ISteamUser_t* self)                = nullptr;
    const char* (*Friends_GetPersonaName)(ISteamFriends_t* self)   = nullptr;

    // Friends enumeration (used by the friends mirror).
    int      (*Friends_GetFriendCount)(ISteamFriends_t* self, int flags)                  = nullptr;
    uint64_t (*Friends_GetFriendByIndex)(ISteamFriends_t* self, int index, int flags)     = nullptr;
    const char* (*Friends_GetFriendPersonaName)(ISteamFriends_t* self, uint64_t id)       = nullptr;
    int      (*Friends_GetFriendPersonaState)(ISteamFriends_t* self, uint64_t id)         = nullptr;
    bool     (*Friends_GetFriendGamePlayed)(ISteamFriends_t* self, uint64_t id, void* info) = nullptr;

    // Invite relay.
    bool (*Friends_InviteUserToGame)(ISteamFriends_t* self, uint64_t id, const char* connect) = nullptr;

    // Manual dispatch (used to receive GameRichPresenceJoinRequested_t).
    void (*ManualDispatch_Init)()                                                      = nullptr;
    void (*ManualDispatch_RunFrame)(HSteamPipe pipe)                                   = nullptr;
    bool (*ManualDispatch_GetNextCallback)(HSteamPipe pipe, CallbackMsg* out)          = nullptr;
    void (*ManualDispatch_FreeLastCallback)(HSteamPipe pipe)                           = nullptr;
};

// Steam callback identifiers we care about. Mirrored from the SDK headers so
// the bridge does not pull in Valve's includes.
constexpr int kCallback_GameRichPresenceJoinRequested = 300 + 37; // = 337
constexpr int kMaxRichPresenceValueLength             = 256;

#pragma pack(push, 8)
struct GameRichPresenceJoinRequested {
    uint64_t friend_steam_id;
    char     connect[kMaxRichPresenceValueLength];
};
#pragma pack(pop)

// Layout-compatible mirror of FriendGameInfo_t from isteamfriends.h. We keep
// this here so the bridge never needs to include Valve's SDK headers.
#pragma pack(push, 8)
struct FriendGameInfo {
    uint64_t game_id;          // CGameID — lower 24 bits hold the appid
    uint32_t game_ip;
    uint16_t game_port;
    uint16_t query_port;
    uint64_t lobby_steam_id;
};
#pragma pack(pop)
static_assert(sizeof(FriendGameInfo) == 24,
              "FriendGameInfo layout must match FriendGameInfo_t");

constexpr int kFriendFlagImmediate = 0x04;


class SteamRuntime {
public:
    SteamRuntime() = default;
    ~SteamRuntime();
    SteamRuntime(const SteamRuntime&)            = delete;
    SteamRuntime& operator=(const SteamRuntime&) = delete;

    // Locate and dlopen/LoadLibrary the real steam_api shared library. Searches
    // explicit paths first (env var SPACEWAR_BRIDGE_STEAM_API), then the
    // standard install locations.
    bool load(std::string* err);

    // Write steam_appid.txt containing `appid` next to the bridge executable so
    // SteamAPI_Init picks up the right app.
    bool write_appid_file(uint32_t appid, std::string* err) const;

    bool init(std::string* err);
    void shutdown();

    const SteamApi& api() const { return api_; }
    bool initialized() const    { return initialized_; }

private:
    void* handle_       = nullptr;
    SteamApi api_       = {};
    bool initialized_   = false;
};

} // namespace spacewar_bridge

#endif // SPACEWAR_BRIDGE_STEAM_LOADER_H
