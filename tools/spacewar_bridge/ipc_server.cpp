#include "ipc_server.h"

#include "spacewar_ipc.pb.h"

#include <cstring>
#include <cstdio>

#if defined(_WIN32)
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>
  using socklen_t = int;
  static int  sock_close(uintptr_t s)        { return closesocket((SOCKET)s); }
  static int  sock_last_error()              { return WSAGetLastError(); }
  static bool sock_is_invalid(uintptr_t s)   { return s == (uintptr_t)INVALID_SOCKET; }
  static bool sock_would_block(int e)        { return e == WSAEWOULDBLOCK; }
  static int  sock_set_nonblock(uintptr_t s) { u_long m = 1; return ioctlsocket((SOCKET)s, FIONBIO, &m); }
  static constexpr uintptr_t INVALID_IPC_SOCK = (uintptr_t)INVALID_SOCKET;
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <fcntl.h>
  #include <errno.h>
  static int  sock_close(int s)              { return ::close(s); }
  static int  sock_last_error()              { return errno; }
  static bool sock_is_invalid(int s)         { return s < 0; }
  static bool sock_would_block(int e)        { return e == EAGAIN || e == EWOULDBLOCK; }
  static int  sock_set_nonblock(int s)       { int f = fcntl(s, F_GETFL, 0); return fcntl(s, F_SETFL, f | O_NONBLOCK); }
  static constexpr int INVALID_IPC_SOCK = -1;
#endif

namespace spacewar_bridge {

namespace {

#if defined(_WIN32)
bool ensure_winsock()
{
    static bool initialized = false;
    if (initialized) return true;
    WSADATA d{};
    if (WSAStartup(MAKEWORD(2, 2), &d) != 0) return false;
    initialized = true;
    return true;
}
#endif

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

} // namespace

IpcServer::IpcServer()
    : listen_sock_(INVALID_IPC_SOCK)
    , client_sock_(INVALID_IPC_SOCK)
{}

IpcServer::~IpcServer()
{
    stop();
}

bool IpcServer::start(uint16_t port, std::string* err)
{
#if defined(_WIN32)
    if (!ensure_winsock()) {
        if (err) *err = "WSAStartup failed";
        return false;
    }
#endif
    listen_sock_ = (ipc_sock_t)socket(AF_INET, SOCK_STREAM, 0);
    if (sock_is_invalid(listen_sock_)) {
        if (err) *err = "socket() failed";
        return false;
    }

    int reuse = 1;
    setsockopt((int)listen_sock_, SOL_SOCKET, SO_REUSEADDR,
               (const char*)&reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);

    if (bind((int)listen_sock_, (sockaddr*)&addr, sizeof(addr)) < 0) {
        if (err) *err = "bind() failed on 127.0.0.1:" + std::to_string(port);
        sock_close(listen_sock_);
        listen_sock_ = INVALID_IPC_SOCK;
        return false;
    }
    if (listen((int)listen_sock_, 1) < 0) {
        if (err) *err = "listen() failed";
        sock_close(listen_sock_);
        listen_sock_ = INVALID_IPC_SOCK;
        return false;
    }
    sock_set_nonblock(listen_sock_);
    port_ = port;
    return true;
}

void IpcServer::stop()
{
    if (!sock_is_invalid(client_sock_)) {
        sock_close(client_sock_);
        client_sock_ = INVALID_IPC_SOCK;
    }
    if (!sock_is_invalid(listen_sock_)) {
        sock_close(listen_sock_);
        listen_sock_ = INVALID_IPC_SOCK;
    }
    recv_buf_.clear();
}

bool IpcServer::has_client() const
{
    return !sock_is_invalid(client_sock_);
}

void IpcServer::close_client(const char* reason)
{
    if (!sock_is_invalid(client_sock_)) {
        std::fprintf(stderr, "[bridge] IPC client closed (%s)\n", reason);
        sock_close(client_sock_);
        client_sock_ = INVALID_IPC_SOCK;
    }
    recv_buf_.clear();
}

void IpcServer::poll(const Handler& handler)
{
    if (sock_is_invalid(listen_sock_)) return;

    if (!has_client()) {
        sockaddr_in peer{};
        socklen_t   peer_len = sizeof(peer);
        ipc_sock_t  s = (ipc_sock_t)accept((int)listen_sock_,
                                           (sockaddr*)&peer, &peer_len);
        if (!sock_is_invalid(s)) {
            sock_set_nonblock(s);
            client_sock_ = s;
            std::fprintf(stderr, "[bridge] IPC client connected\n");
        }
        return;
    }

    uint8_t chunk[4096];
#if defined(_WIN32)
    int n = recv((SOCKET)client_sock_, (char*)chunk, sizeof(chunk), 0);
#else
    int n = (int)recv((int)client_sock_, chunk, sizeof(chunk), 0);
#endif
    if (n == 0) {
        close_client("peer EOF");
        return;
    }
    if (n < 0) {
        if (!sock_would_block(sock_last_error())) {
            close_client("recv error");
        }
        return;
    }
    recv_buf_.insert(recv_buf_.end(), chunk, chunk + n);
    if (!dispatch_frames(handler)) {
        close_client("dispatch error");
    }
}

bool IpcServer::dispatch_frames(const Handler& handler)
{
    while (recv_buf_.size() >= 4) {
        uint32_t len = get_u32_le(recv_buf_.data());
        if (len > 64 * 1024 * 1024) return false; // hard sanity cap
        if (recv_buf_.size() < 4 + len) return true;

        SpacewarIPC::Envelope req;
        if (!req.ParseFromArray(recv_buf_.data() + 4, (int)len)) return false;

        SpacewarIPC::Envelope resp;
        resp.set_seq(req.seq());
        handler(req, &resp);
        if (!send_envelope(resp)) return false;

        recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + 4 + len);
    }
    return true;
}

bool IpcServer::push(const SpacewarIPC::Envelope& env)
{
    if (!has_client()) return false;
    if (!send_envelope(env)) {
        close_client("push send error");
        return false;
    }
    return true;
}

bool IpcServer::send_envelope(const SpacewarIPC::Envelope& env)
{
    std::string body;
    if (!env.SerializeToString(&body)) return false;

    uint8_t hdr[4];
    put_u32_le(hdr, (uint32_t)body.size());

    auto send_all = [this](const uint8_t* data, size_t sz) -> bool {
        size_t off = 0;
        while (off < sz) {
#if defined(_WIN32)
            int n = send((SOCKET)client_sock_, (const char*)(data + off),
                         (int)(sz - off), 0);
#else
            int n = (int)::send((int)client_sock_, data + off, sz - off,
                                MSG_NOSIGNAL);
#endif
            if (n <= 0) {
                if (n < 0 && sock_would_block(sock_last_error())) continue;
                return false;
            }
            off += (size_t)n;
        }
        return true;
    };

    return send_all(hdr, 4)
        && send_all(reinterpret_cast<const uint8_t*>(body.data()), body.size());
}

} // namespace spacewar_bridge
