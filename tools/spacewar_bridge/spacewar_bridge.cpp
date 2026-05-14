// gbe_fork — Spacewar bridge daemon
//
// Loads the real Steam runtime (steam_api64.dll / libsteam_api.so) under the
// Spacewar appid (480 by default) and exposes a small localhost IPC surface
// that the emulated steam_api inside GBE talks to.
//
// Phase 1: bring up the runtime, advertise our Steam identity, accept a single
// IPC client, answer Hello / GetSteamID. Packet tunneling and friend mirror
// come later phases.

#include "steam_loader.h"
#include "ipc_server.h"
#include "spacewar_ipc.pb.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#if defined(_WIN32)
  #include <process.h>
  static long long getpid_compat() { return (long long)_getpid(); }
  #define getpid getpid_compat
#else
  #include <unistd.h>
#endif

namespace {

constexpr uint32_t kProtocolVersion = 1;
constexpr uint16_t kDefaultIpcPort  = 47600;
constexpr uint32_t kSpacewarAppId   = 480;

std::atomic<bool> g_shutdown{false};

void handle_signal(int) { g_shutdown.store(true); }

struct Args {
    uint16_t ipc_port = kDefaultIpcPort;
    uint32_t appid    = kSpacewarAppId;
};

bool parse_args(int argc, char** argv, Args* out)
{
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) {
            out->ipc_port = (uint16_t)std::atoi(argv[++i]);
        } else if (a == "--appid" && i + 1 < argc) {
            out->appid = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        } else if (a == "--help" || a == "-h") {
            std::printf("Usage: %s [--port N] [--appid N]\n", argv[0]);
            std::printf("  --port   localhost IPC port (default %u)\n", kDefaultIpcPort);
            std::printf("  --appid  Steam appid to init under (default %u = Spacewar)\n", kSpacewarAppId);
            return false;
        } else {
            std::fprintf(stderr, "[bridge] unknown argument: %s\n", argv[i]);
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    // Force unbuffered stderr so diagnostic prints can't be lost if the loaded
    // libsteam_api.so happens to call _exit() from a constructor or signal.
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::fprintf(stderr, "[bridge] starting (pid=%lld)\n", (long long)getpid());

    Args args;
    if (!parse_args(argc, argv, &args)) return 1;

    GOOGLE_PROTOBUF_VERIFY_VERSION;

    std::signal(SIGINT,  handle_signal);
    std::signal(SIGTERM, handle_signal);

    spacewar_bridge::SteamRuntime steam;
    std::string err;

    if (!steam.write_appid_file(args.appid, &err)) {
        std::fprintf(stderr, "[bridge] %s\n", err.c_str());
        return 2;
    }
    if (!steam.load(&err)) {
        std::fprintf(stderr, "[bridge] %s\n", err.c_str());
        return 3;
    }
    if (!steam.init(&err)) {
        std::fprintf(stderr, "[bridge] %s\n", err.c_str());
        return 4;
    }

    uint64_t my_steam_id = 0;
    std::string my_persona;
    if (auto* u = steam.api().SteamUser()) {
        my_steam_id = steam.api().User_GetSteamID(u);
    }
    if (auto* f = steam.api().SteamFriends()) {
        if (const char* n = steam.api().Friends_GetPersonaName(f)) my_persona = n;
    }
    std::fprintf(stderr, "[bridge] steam ok: id=%llu persona=\"%s\" appid=%u\n",
                 (unsigned long long)my_steam_id, my_persona.c_str(), args.appid);

    spacewar_bridge::IpcServer ipc;
    if (!ipc.start(args.ipc_port, &err)) {
        std::fprintf(stderr, "[bridge] ipc start failed: %s\n", err.c_str());
        return 5;
    }
    std::fprintf(stderr, "[bridge] ipc listening on 127.0.0.1:%u\n", ipc.port());

    const bool have_manual_dispatch =
        steam.api().ManualDispatch_Init && steam.api().ManualDispatch_RunFrame &&
        steam.api().ManualDispatch_GetNextCallback && steam.api().ManualDispatch_FreeLastCallback;
    if (have_manual_dispatch) {
        steam.api().ManualDispatch_Init();
    }
    const spacewar_bridge::HSteamPipe pipe = steam.api().GetHSteamPipe();

    auto handler = [&](const SpacewarIPC::Envelope& req,
                       SpacewarIPC::Envelope* resp) {
        if (req.has_hello()) {
            auto* ack = resp->mutable_hello_ack();
            if (req.hello().protocol_version() != kProtocolVersion) {
                ack->set_ok(false);
                ack->set_error("protocol version mismatch");
            } else {
                ack->set_ok(true);
                ack->set_bridge_steam_id(my_steam_id);
                ack->set_bridge_persona(my_persona);
            }
            return;
        }
        if (req.has_get_steam_id_req()) {
            auto* r = resp->mutable_get_steam_id_resp();
            r->set_steam_id(my_steam_id);
            r->set_persona_name(my_persona);
            return;
        }
        if (req.has_invite_user_req()) {
            auto* r = resp->mutable_invite_user_resp();
            auto* friends_iface = steam.api().SteamFriends();
            if (!friends_iface) {
                r->set_ok(false);
                r->set_error("SteamFriends interface unavailable");
                return;
            }
            bool ok = steam.api().Friends_InviteUserToGame(
                friends_iface,
                req.invite_user_req().friend_steam_id(),
                req.invite_user_req().connect_str().c_str());
            r->set_ok(ok);
            if (!ok) r->set_error("InviteUserToGame returned false");
            return;
        }
        if (req.has_get_friends_req()) {
            auto* r = resp->mutable_get_friends_resp();
            auto* friends_iface = steam.api().SteamFriends();
            if (!friends_iface) return;

            const int count = steam.api().Friends_GetFriendCount(
                friends_iface, spacewar_bridge::kFriendFlagImmediate);
            for (int i = 0; i < count; ++i) {
                uint64_t id = steam.api().Friends_GetFriendByIndex(
                    friends_iface, i, spacewar_bridge::kFriendFlagImmediate);
                auto* f = r->add_friends();
                f->set_steam_id(id);
                if (const char* name =
                        steam.api().Friends_GetFriendPersonaName(friends_iface, id)) {
                    f->set_persona_name(name);
                }
                f->set_persona_state((uint32_t)
                    steam.api().Friends_GetFriendPersonaState(friends_iface, id));

                spacewar_bridge::FriendGameInfo gi{};
                if (steam.api().Friends_GetFriendGamePlayed(friends_iface, id, &gi)) {
                    // CGameID layout: lower 24 bits = appid.
                    f->set_in_game_appid((uint32_t)(gi.game_id & 0xffffff));
                }
            }
            return;
        }
        // Unknown request: leave the response empty (seq is already set).
    };

    while (!g_shutdown.load()) {
        if (have_manual_dispatch) {
            steam.api().ManualDispatch_RunFrame(pipe);
        } else if (steam.api().RunCallbacks) {
            steam.api().RunCallbacks();
        }

        spacewar_bridge::CallbackMsg cb{};
        while (have_manual_dispatch &&
               steam.api().ManualDispatch_GetNextCallback(pipe, &cb)) {
            if (cb.callback_id == spacewar_bridge::kCallback_GameRichPresenceJoinRequested &&
                cb.param_size >= (int32_t)sizeof(spacewar_bridge::GameRichPresenceJoinRequested))
            {
                const auto* j = reinterpret_cast<
                    const spacewar_bridge::GameRichPresenceJoinRequested*>(cb.param);

                SpacewarIPC::Envelope push;
                auto* p = push.mutable_join_requested();
                p->set_from_steam_id(j->friend_steam_id);
                // m_rgchConnect is a fixed-size null-terminated buffer.
                size_t connect_len = strnlen(j->connect,
                    spacewar_bridge::kMaxRichPresenceValueLength);
                p->set_connect_str(std::string(j->connect, connect_len));

                if (ipc.has_client()) ipc.push(push);
                std::fprintf(stderr,
                    "[bridge] join requested from %llu, connect=\"%.*s\"\n",
                    (unsigned long long)j->friend_steam_id,
                    (int)connect_len, j->connect);
            }
            steam.api().ManualDispatch_FreeLastCallback(pipe);
        }

        ipc.poll(handler);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    std::fprintf(stderr, "[bridge] shutting down\n");
    ipc.stop();
    steam.shutdown();
    google::protobuf::ShutdownProtobufLibrary();
    return 0;
}
