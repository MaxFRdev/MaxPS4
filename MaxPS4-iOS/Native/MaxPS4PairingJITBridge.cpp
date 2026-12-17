#include "MaxPS4PairingJITBridge.h"
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#if defined(MAXPS4_WITH_IDEVICE)
// idevice.h is a plain C header (cbindgen) without __cplusplus guards: give its
// declarations C linkage, or the linker looks for mangled C++ names.
// System headers it uses are included first, outside the extern "C" block.
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
extern "C" {
#include "idevice.h"
}
#endif

namespace {
void copy_out(char *out, size_t length, const std::string &text) {
    if (!out || !length) return;
    const size_t count = text.size() < length - 1 ? text.size() : length - 1;
    std::memcpy(out, text.data(), count);
    out[count] = 0;
}
bool parse_ipv4(const char *host, uint16_t port, sockaddr_in &address) {
    std::memset(&address, 0, sizeof(address));
#if defined(__APPLE__)
    address.sin_len = sizeof(address);
#endif
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    return host && inet_pton(AF_INET, host, &address.sin_addr) == 1;
}
}

extern "C" int32_t maxps4_pairing_probe(const char *host, uint16_t port, int32_t timeout_ms) {
    sockaddr_in address;
    if (!parse_ipv4(host, port, address) || port == 0 || timeout_ms <= 0) return -EINVAL;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        const int error = errno; close(fd); return -error;
    }
    int result = 0;
    if (connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
        if (errno != EINPROGRESS) {
            result = -errno;
        } else {
            pollfd entry {fd, POLLOUT, 0};
            const int ready = poll(&entry, 1, timeout_ms);
            if (ready == 0) result = -ETIMEDOUT;
            else if (ready < 0) result = -errno;
            else {
                int error = 0;
                socklen_t size = sizeof(error);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) result = -errno;
                else if (error) result = -error;
            }
        }
    }
    close(fd);
    return result;
}

#if defined(MAXPS4_WITH_IDEVICE)
namespace {
// Owns every idevice handle of one activation; frees in reverse order.
struct Session {
    IdevicePairingFile *pairing = nullptr;      // Consumed by the provider.
    RpPairingFileHandle *remote = nullptr;      // Borrowed by the RPPairing tunnel.
    IdeviceProviderHandle *provider = nullptr;
    CoreDeviceProxyHandle *proxy = nullptr;     // Consumed by the adapter.
    AdapterHandle *adapter = nullptr;
    ReadWriteOpaque *stream = nullptr;          // Consumed by the handshake.
    RsdHandshakeHandle *handshake = nullptr;
    DebugProxyHandle *debug = nullptr;
    ~Session() {
        if (debug) debug_proxy_free(debug);
        if (handshake) rsd_handshake_free(handshake);
        if (adapter) adapter_free(adapter);
        if (proxy) core_device_proxy_free(proxy);
        if (provider) idevice_provider_free(provider);
        if (pairing) idevice_pairing_file_free(pairing);
        if (remote) rp_pairing_file_free(remote);
    }
};
// Turn an idevice error into a negative status and a readable message.
int32_t fail(IdeviceFfiError *error, int32_t stage_value, int32_t *stage,
             char *out, size_t out_length, const char *what) {
    std::string message = what;
    int32_t code = -EIO;
    if (error) {
        message += " (idevice " + std::to_string(error->code);
        if (error->message) message += std::string(": ") + error->message;
        message += ")";
        idevice_error_free(error);
    }
    if (stage) *stage = stage_value;
    copy_out(out, out_length, message);
    return code;
}
}

extern "C" int32_t maxps4_pairing_jit_available(void) { return 1; }

extern "C" int32_t maxps4_pairing_jit_run(int32_t kind, const uint8_t *pairing, size_t pairing_length,
                                          const char *host, uint16_t port,
                                          const uint8_t *stream, size_t stream_length,
                                          uint32_t replies, char *out, size_t out_length,
                                          int32_t *stage) {
    if (stage) *stage = MAXPS4_PAIRING_STAGE_NONE;
    copy_out(out, out_length, "");
    sockaddr_in address;
    if (!pairing || !pairing_length || !stream || !stream_length || !replies || port == 0 ||
        (kind != MAXPS4_PAIRING_KIND_LOCKDOWN && kind != MAXPS4_PAIRING_KIND_REMOTE_PAIRING) ||
        !parse_ipv4(host, port, address)) return -EINVAL;
    Session session;
    if (kind == MAXPS4_PAIRING_KIND_REMOTE_PAIRING) {
        if (auto *error = rp_pairing_file_from_bytes(pairing, pairing_length, &session.remote))
            return fail(error, MAXPS4_PAIRING_STAGE_PAIRING_FILE, stage, out, out_length, "RPPairing file");
        // Pair-verify with the stored host key, then the userspace TCP tunnel
        // and RSD handshake, in one call. No PIN: an existing pairing only.
        if (auto *error = tunnel_create_rppairing(reinterpret_cast<const idevice_sockaddr *>(&address),
                                                  sizeof(address), "MaxPS4", session.remote, nullptr, nullptr,
                                                  &session.adapter, &session.handshake))
            return fail(error, MAXPS4_PAIRING_STAGE_REMOTE_PAIRING, stage, out, out_length, "RemotePairing");
        if (!session.adapter || !session.handshake)
            return fail(nullptr, MAXPS4_PAIRING_STAGE_REMOTE_PAIRING, stage, out, out_length, "RemotePairing: incomplete tunnel");
    } else {
    if (auto *error = idevice_pairing_file_from_bytes(pairing, pairing_length, &session.pairing))
        return fail(error, MAXPS4_PAIRING_STAGE_PAIRING_FILE, stage, out, out_length, "pairing file");
    if (auto *error = idevice_tcp_provider_new(reinterpret_cast<const idevice_sockaddr *>(&address),
                                               session.pairing, "MaxPS4", &session.provider))
        return fail(error, MAXPS4_PAIRING_STAGE_PROVIDER, stage, out, out_length, "provider");
    session.pairing = nullptr; // Consumed on success.
    if (auto *error = core_device_proxy_connect(session.provider, &session.proxy))
        return fail(error, MAXPS4_PAIRING_STAGE_LOCKDOWN, stage, out, out_length, "lockdownd/CoreDeviceProxy");
    uint16_t rsd_port = 0;
    if (auto *error = core_device_proxy_get_server_rsd_port(session.proxy, &rsd_port))
        return fail(error, MAXPS4_PAIRING_STAGE_TUNNEL, stage, out, out_length, "RSD port");
    if (auto *error = core_device_proxy_create_tcp_adapter(session.proxy, &session.adapter))
        return fail(error, MAXPS4_PAIRING_STAGE_TUNNEL, stage, out, out_length, "tunnel");
    session.proxy = nullptr; // Consumed by the adapter.
    if (auto *error = adapter_connect(session.adapter, rsd_port, &session.stream))
        return fail(error, MAXPS4_PAIRING_STAGE_RSD, stage, out, out_length, "RSD connection");
    {
        auto *socket = session.stream;
        session.stream = nullptr; // Consumed by the handshake, even on failure.
        if (auto *error = rsd_handshake_new(socket, &session.handshake))
            return fail(error, MAXPS4_PAIRING_STAGE_RSD, stage, out, out_length, "RSD handshake");
    }
    }
    if (auto *error = debug_proxy_connect_rsd(session.adapter, session.handshake, &session.debug))
        return fail(error, MAXPS4_PAIRING_STAGE_DEBUGSERVER, stage, out, out_length, "debugserver");

    // Same opening as StikDebug: two acks, then no-ack mode so the pipelined
    // packets need no '+' from a client that will be stopped.
    if (auto *error = debug_proxy_send_ack(session.debug)) idevice_error_free(error);
    if (auto *error = debug_proxy_send_ack(session.debug)) idevice_error_free(error);
    {
        auto *command = debugserver_command_new("QStartNoAckMode", nullptr, 0);
        if (!command) return fail(nullptr, MAXPS4_PAIRING_STAGE_NOACK, stage, out, out_length, "QStartNoAckMode");
        char *response = nullptr;
        auto *error = debug_proxy_send_command(session.debug, command, &response);
        debugserver_command_free(command);
        const bool ok = !error && response && std::strcmp(response, "OK") == 0;
        if (response) idevice_string_free(response);
        if (!ok) return fail(error, MAXPS4_PAIRING_STAGE_NOACK, stage, out, out_length, "QStartNoAckMode");
        debug_proxy_set_ack_mode(session.debug, 0);
    }
    // One write: vAttach stops this whole process (this thread and the
    // userspace TCP stack included), so every later packet must already be
    // on its way. debugserver runs them in order and the final D resumes us.
    if (auto *error = debug_proxy_send_raw(session.debug, stream, stream_length))
        return fail(error, MAXPS4_PAIRING_STAGE_SEND, stage, out, out_length, "send");
    std::string collected;
    for (uint32_t i = 0; i < replies; ++i) {
        char *response = nullptr;
        if (auto *error = debug_proxy_read_response(session.debug, &response)) {
            if (response) idevice_string_free(response);
            collected = "reply " + std::to_string(i) + "/" + std::to_string(replies) + "\n" + collected;
            return fail(error, MAXPS4_PAIRING_STAGE_REPLY, stage, out, out_length, collected.c_str());
        }
        collected += response ? response : "";
        collected += '\n';
        if (response) idevice_string_free(response);
    }
    copy_out(out, out_length, collected);
    return 0;
}
#else
extern "C" int32_t maxps4_pairing_jit_available(void) { return 0; }
extern "C" int32_t maxps4_pairing_jit_run(int32_t, const uint8_t *, size_t, const char *, uint16_t,
                                          const uint8_t *, size_t, uint32_t, char *out,
                                          size_t out_length, int32_t *stage) {
    if (stage) *stage = MAXPS4_PAIRING_STAGE_NONE;
    copy_out(out, out_length, "idevice absent de cette version");
    return -ENOTSUP;
}
#endif
