#include "dll/spacewar_client.h"
#include "dll/network.h"
#include "dll/dll.h"

#include "spacewar_ipc.pb.h"
#include "net.pb.h"

#include <algorithm>
#include <cstring>

#if defined(STEAM_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>
  using socklen_sw_t = int;
  static int  sw_close(uintptr_t s)            { return closesocket((SOCKET)s); }
  static int  sw_last_error()                  { return WSAGetLastError(); }
  static bool sw_invalid(uintptr_t s)          { return s == (uintptr_t)INVALID_SOCKET; }
  static bool sw_would_block(int e)            { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
  static int  sw_set_nonblock(uintptr_t s)     { u_long m = 1; return ioctlsocket((SOCKET)s, FIONBIO, &m); }
  static constexpr uintptr_t SW_INVALID_SOCK = (uintptr_t)INVALID_SOCKET;
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <errno.h>
  using socklen_sw_t = socklen_t;
  static int  sw_close(int s)                  { return ::close(s); }
  static int  sw_last_error()                  { return errno; }
  static bool sw_invalid(int s)                { return s < 0; }
  static bool sw_would_block(int e)            { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS; }
  static int  sw_set_nonblock(int s)           { int f = fcntl(s, F_GETFL, 0); return fcntl(s, F_SETFL, f | O_NONBLOCK); }
  static constexpr int SW_INVALID_SOCK = -1;
#endif

namespace {

constexpr uint32_t kProtocolVersion       = 1;
constexpr auto     kReconnectInterval     = std::chrono::seconds(5);
constexpr auto     kFriendsPollInterval   = std::chrono::seconds(5);
constexpr uint32_t kMaxFrameSize          = 64u * 1024u * 1024u;

void put_u32_le(uint8_t* dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xff);
    dst[1] = (uint8_t)((v >>  8) & 0xff);
    dst[2] = (uint8_t)((v >> 16) & 0xff);
    dst[3] = (uint8_t)((v >> 24) & 0xff);
}

uint32_t get_u32_le(const uint8_t* src)
{
    return (uint32_t)src[0]
         | ((uint32_t)src[1] <<  8)
         | ((uint32_t)src[2] << 16)
         | ((uint32_t)src[3] << 24);
}

bool send_envelope(spacewar_sock_t sock, const SpacewarIPC::Envelope& env)
{
    std::string body;
    if (!env.SerializeToString(&body)) return false;
    if (body.size() > kMaxFrameSize) return false;

    uint8_t hdr[4];
    put_u32_le(hdr, (uint32_t)body.size());

    auto send_all = [sock](const uint8_t* data, size_t sz) -> bool {
        size_t off = 0;
        while (off < sz) {
#if defined(STEAM_WIN32)
            int n = send((SOCKET)sock, (const char*)(data + off),
                         (int)(sz - off), 0);
#else
            int n = (int)::send((int)sock, data + off, sz - off, MSG_NOSIGNAL);
#endif
            if (n <= 0) {
                if (n < 0 && sw_would_block(sw_last_error())) continue;
                return false;
            }
            off += (size_t)n;
        }
        return true;
    };

    return send_all(hdr, 4)
        && send_all(reinterpret_cast<const uint8_t*>(body.data()), body.size());
}

} // namespace

SpacewarClient::SpacewarClient(Networking* network, uint16_t bridge_port)
    : network_(network)
    , bridge_port_(bridge_port)
    , sock_(SW_INVALID_SOCK)
{
}

SpacewarClient::~SpacewarClient()
{
    if (!sw_invalid(sock_)) sw_close(sock_);
}

void SpacewarClient::close_connection(const char* reason)
{
    if (!sw_invalid(sock_)) {
        PRINT_DEBUG("Spacewar IPC: closing (%s)", reason ? reason : "");
        sw_close(sock_);
        sock_ = SW_INVALID_SOCK;
    }
    connected_   = false;
    hello_sent_  = false;
    hello_acked_ = false;
    recv_buf_.clear();
    if (!friends_.empty()) {
        std::vector<SpacewarMirroredFriend> empty;
        emit_friend_diff(empty);
        friends_.clear();
    }
}

bool SpacewarClient::try_connect()
{
    last_connect_attempt_ = std::chrono::steady_clock::now();

    sock_ = (spacewar_sock_t)socket(AF_INET, SOCK_STREAM, 0);
    if (sw_invalid(sock_)) return false;

    sw_set_nonblock(sock_);

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(bridge_port_);

    int rc = ::connect((int)sock_, (sockaddr*)&addr, sizeof(addr));
    if (rc < 0 && !sw_would_block(sw_last_error())) {
        sw_close(sock_);
        sock_ = SW_INVALID_SOCK;
        return false;
    }
    connected_ = true;
    PRINT_DEBUG("Spacewar IPC: connected to 127.0.0.1:%u", bridge_port_);
    return true;
}

bool SpacewarClient::send_hello()
{
    SpacewarIPC::Envelope env;
    env.set_seq(next_seq_++);
    auto* h = env.mutable_hello();
    h->set_protocol_version(kProtocolVersion);
    return send_envelope(sock_, env);
}

bool SpacewarClient::send_get_friends()
{
    SpacewarIPC::Envelope env;
    env.set_seq(next_seq_++);
    env.mutable_get_friends_req();
    return send_envelope(sock_, env);
}

bool SpacewarClient::pump_socket()
{
    uint8_t chunk[4096];
#if defined(STEAM_WIN32)
    int n = recv((SOCKET)sock_, (char*)chunk, sizeof(chunk), 0);
#else
    int n = (int)recv((int)sock_, chunk, sizeof(chunk), 0);
#endif
    if (n == 0) return false;
    if (n < 0) return sw_would_block(sw_last_error());

    recv_buf_.insert(recv_buf_.end(), chunk, chunk + n);

    while (recv_buf_.size() >= 4) {
        uint32_t len = get_u32_le(recv_buf_.data());
        if (len > kMaxFrameSize) return false;
        if (recv_buf_.size() < 4 + len) break;

        SpacewarIPC::Envelope env;
        if (!env.ParseFromArray(recv_buf_.data() + 4, (int)len)) return false;
        if (!dispatch_envelope(env)) return false;

        recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + 4 + len);
    }
    return true;
}

bool SpacewarClient::is_mirror_friend(uint64_t steam_id) const
{
    for (const auto& f : friends_) {
        if (f.steam_id == steam_id) return true;
    }
    return false;
}

bool SpacewarClient::invite_user(uint64_t friend_steam_id,
                                 const std::string& connect_str)
{
    if (!hello_acked_) return false;
    SpacewarIPC::Envelope env;
    env.set_seq(next_seq_++);
    auto* r = env.mutable_invite_user_req();
    r->set_friend_steam_id(friend_steam_id);
    r->set_connect_str(connect_str);
    return send_envelope(sock_, env);
}

bool SpacewarClient::dispatch_envelope(const SpacewarIPC::Envelope& env)
{
    if (env.has_hello_ack()) {
        if (!env.hello_ack().ok()) {
            PRINT_DEBUG("Spacewar IPC: bridge refused hello: %s",
                        env.hello_ack().error().c_str());
            return false;
        }
        hello_acked_     = true;
        bridge_steam_id_ = env.hello_ack().bridge_steam_id();
        bridge_persona_  = env.hello_ack().bridge_persona();
        PRINT_DEBUG("Spacewar IPC: hello ack, bridge steam_id=%llu persona=%s",
                    (unsigned long long)bridge_steam_id_, bridge_persona_.c_str());
        return true;
    }
    if (env.has_join_requested()) {
        const auto& p = env.join_requested();
        const std::string& cs = p.connect_str();

        Common_Message msg{};
        msg.set_source_id(p.from_steam_id());
        Friend_Messages* fm = new Friend_Messages();

        // Lobby invites encode the lobby SteamID as "gbe_lobby:<id>". Anything
        // else is treated as an opaque rich-presence connect string.
        constexpr const char* kPrefix = SpacewarClient::kLobbyConnectPrefix;
        size_t prefix_len = std::char_traits<char>::length(kPrefix);
        if (cs.size() > prefix_len && cs.compare(0, prefix_len, kPrefix) == 0) {
            uint64_t lobby_id = std::strtoull(cs.c_str() + prefix_len, nullptr, 10);
            fm->set_type(Friend_Messages::LOBBY_INVITE);
            fm->set_lobby_id(lobby_id);
        } else {
            fm->set_type(Friend_Messages::GAME_INVITE);
            fm->set_connect_str(cs);
        }
        msg.set_allocated_friend_messages(fm);
        if (network_) network_->pushLocalMessage(std::move(msg));
        return true;
    }
    if (env.has_invite_user_resp()) {
        // We sent the invite fire-and-forget; nothing to act on here. Just log.
        if (!env.invite_user_resp().ok()) {
            PRINT_DEBUG("Spacewar IPC: bridge invite failed: %s",
                        env.invite_user_resp().error().c_str());
        }
        return true;
    }
    if (env.has_get_friends_resp()) {
        const auto& r = env.get_friends_resp();
        std::vector<SpacewarMirroredFriend> next;
        next.reserve(r.friends_size());
        for (int i = 0; i < r.friends_size(); ++i) {
            const auto& src = r.friends(i);
            SpacewarMirroredFriend f;
            f.steam_id      = src.steam_id();
            f.persona_name  = src.persona_name();
            f.persona_state = src.persona_state();
            f.in_game_appid = src.in_game_appid();
            next.push_back(std::move(f));
        }
        emit_friend_diff(next);
        friends_ = std::move(next);
        return true;
    }
    return true;
}

void SpacewarClient::emit_friend_diff(const std::vector<SpacewarMirroredFriend>& next)
{
    if (!network_) return;

    // Disconnects: present in previous snapshot, absent from new one.
    for (const auto& prev : friends_) {
        bool still_here = std::any_of(next.begin(), next.end(),
            [&](const SpacewarMirroredFriend& f) { return f.steam_id == prev.steam_id; });
        if (still_here) continue;

        Common_Message msg{};
        msg.set_source_id(prev.steam_id);
        auto* low = new Low_Level();
        low->set_type(Low_Level::DISCONNECT);
        msg.set_allocated_low_level(low);
        network_->pushLocalMessage(std::move(msg));
    }

    // Connects/updates: each entry of `next` is announced as a Friend message.
    // Steam_Friends already dedupes by id, so this is safe to send every poll.
    for (const auto& f : next) {
        Common_Message msg{};
        msg.set_source_id(f.steam_id);
        Friend* friend_msg = new Friend();
        friend_msg->set_id(f.steam_id);
        friend_msg->set_name(f.persona_name);
        friend_msg->set_appid(f.in_game_appid);
        friend_msg->set_lobby_id(0);
        msg.set_allocated_friend_(friend_msg);
        network_->pushLocalMessage(std::move(msg));
    }
}

void SpacewarClient::Run()
{
    auto now = std::chrono::steady_clock::now();

    if (!connected_) {
        if (now - last_connect_attempt_ < kReconnectInterval) return;
        if (!try_connect()) return;
    }

    if (!pump_socket()) {
        close_connection("recv/parse error");
        return;
    }

    if (!hello_sent_) {
        if (!send_hello()) {
            close_connection("send hello failed");
            return;
        }
        hello_sent_ = true;
    }

    if (!hello_acked_) return;

    if (now - last_friends_poll_ >= kFriendsPollInterval) {
        if (!send_get_friends()) {
            close_connection("send GetFriends failed");
            return;
        }
        last_friends_poll_ = now;
    }
}
