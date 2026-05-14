/* Spacewar bridge client (opt-in)
 *
 * Connects to a locally running `spacewar_bridge` daemon that mirrors the
 * real Steam runtime (Spacewar appid 480). Phase 2 scope: pull the real
 * Steam friend list periodically and feed it into the emulator's Friends
 * layer. Packet tunneling lives elsewhere (Phase 4).
 */
#ifndef SPACEWAR_CLIENT_INCLUDE
#define SPACEWAR_CLIENT_INCLUDE

#include "base.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#if defined(STEAM_WIN32)
  using spacewar_sock_t = uintptr_t;
#else
  using spacewar_sock_t = int;
#endif

class Networking;
namespace SpacewarIPC { class Envelope; }

struct SpacewarMirroredFriend {
    uint64_t steam_id      = 0;
    std::string persona_name;
    uint32_t persona_state = 0;
    uint32_t in_game_appid = 0;
};

class SpacewarClient {
public:
    SpacewarClient(Networking* network, uint16_t bridge_port);
    ~SpacewarClient();
    SpacewarClient(const SpacewarClient&)            = delete;
    SpacewarClient& operator=(const SpacewarClient&) = delete;

    // Drive the IPC connection forward. Cheap to call every game tick.
    void Run();

    bool connected() const { return connected_; }
    uint64_t bridge_steam_id() const { return bridge_steam_id_; }
    const std::string& bridge_persona() const { return bridge_persona_; }

    // Latest known mirror friends. Updated on each successful poll.
    const std::vector<SpacewarMirroredFriend>& friends() const { return friends_; }

    // True iff the given Steam id matches a friend currently mirrored from the
    // bridge. Used by Steam_Matchmaking / Steam_Friends to decide whether an
    // invite should travel over real Steam rather than the local network.
    bool is_mirror_friend(uint64_t steam_id) const;

    // Fire-and-forget invite. Wraps the connect string into an InviteUserReq.
    // For lobby invites, callers pass "gbe_lobby:<lobby_steam_id>"; for game
    // invites the original rich-presence connect string is passed verbatim.
    bool invite_user(uint64_t friend_steam_id, const std::string& connect_str);

    // Prefix used to encode a GBE lobby SteamID into the connect string that
    // real Steam relays. Receiver strips this to recover the lobby id.
    static constexpr const char* kLobbyConnectPrefix = "gbe_lobby:";

private:
    bool try_connect();
    void close_connection(const char* reason);
    bool send_hello();
    bool send_get_friends();
    bool pump_socket();
    bool dispatch_envelope(const SpacewarIPC::Envelope& env);
    void emit_friend_diff(const std::vector<SpacewarMirroredFriend>& next);

    Networking* network_         = nullptr;
    uint16_t    bridge_port_     = 0;
    spacewar_sock_t sock_;
    bool        connected_       = false;
    bool        hello_sent_      = false;
    bool        hello_acked_     = false;
    uint64_t    bridge_steam_id_ = 0;
    std::string bridge_persona_;

    std::vector<uint8_t> recv_buf_;
    std::vector<SpacewarMirroredFriend> friends_;

    std::chrono::steady_clock::time_point last_connect_attempt_{};
    std::chrono::steady_clock::time_point last_friends_poll_{};
    uint32_t next_seq_ = 1;
};

#endif // SPACEWAR_CLIENT_INCLUDE
