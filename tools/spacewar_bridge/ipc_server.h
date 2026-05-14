#ifndef SPACEWAR_BRIDGE_IPC_SERVER_H
#define SPACEWAR_BRIDGE_IPC_SERVER_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#if defined(_WIN32)
  using ipc_sock_t = uintptr_t;  // SOCKET
#else
  using ipc_sock_t = int;
#endif

namespace SpacewarIPC { class Envelope; }

namespace spacewar_bridge {

// Minimal localhost-only IPC server. Single client at a time for Phase 1.
// Wire format: uint32 little-endian length followed by serialized Envelope.
class IpcServer {
public:
    using Handler = std::function<void(const SpacewarIPC::Envelope& req,
                                       SpacewarIPC::Envelope* resp)>;

    IpcServer();
    ~IpcServer();
    IpcServer(const IpcServer&)            = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    bool start(uint16_t port, std::string* err);
    void stop();

    // Pump one iteration of the event loop. Non-blocking — returns immediately
    // if there is no work. Call from the main loop.
    void poll(const Handler& handler);

    // Send an unsolicited frame to the connected client (no-op if no client).
    // Returns false on send error; in that case the client connection is
    // dropped so the next poll() will accept a fresh one.
    bool push(const SpacewarIPC::Envelope& env);

    uint16_t port() const { return port_; }
    bool has_client() const;

private:
    void close_client(const char* reason);
    bool dispatch_frames(const Handler& handler);
    bool send_envelope(const SpacewarIPC::Envelope& env);

    ipc_sock_t listen_sock_;
    ipc_sock_t client_sock_;
    uint16_t   port_ = 0;
    std::vector<uint8_t> recv_buf_;
};

} // namespace spacewar_bridge

#endif // SPACEWAR_BRIDGE_IPC_SERVER_H
