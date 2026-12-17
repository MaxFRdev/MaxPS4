#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Pairing-file JIT activation: MaxPS4 is its own debugserver client, over the
// loopback VPN (LocalDevVPN/StosVPN, device address 10.7.0.1). Two paths:
// - RPPairing file: RemotePairing service (_remotepairing._tcp port) ->
//   tunnel_create_rppairing (userspace TCP tunnel + RSD), as recent StikDebug;
// - lockdown file: lockdownd (62078) -> CoreDeviceProxy -> tunnel -> RSD.
// Then debugserver (com.apple.internal.dt.remote.debugproxy).
enum {
    MAXPS4_PAIRING_KIND_LOCKDOWN = 0,
    MAXPS4_PAIRING_KIND_REMOTE_PAIRING = 1,
};

// Stages reported through `stage` when maxps4_pairing_jit_run fails.
enum {
    MAXPS4_PAIRING_STAGE_NONE = 0,
    MAXPS4_PAIRING_STAGE_PAIRING_FILE = 1,
    MAXPS4_PAIRING_STAGE_PROVIDER = 2,
    MAXPS4_PAIRING_STAGE_LOCKDOWN = 3,   // lockdownd / CoreDeviceProxy start
    MAXPS4_PAIRING_STAGE_TUNNEL = 4,     // userspace TCP adapter, RSD port
    MAXPS4_PAIRING_STAGE_RSD = 5,        // RemoteServiceDiscovery handshake
    MAXPS4_PAIRING_STAGE_DEBUGSERVER = 6,// debug proxy service connection
    MAXPS4_PAIRING_STAGE_NOACK = 7,      // QStartNoAckMode
    MAXPS4_PAIRING_STAGE_SEND = 8,       // pipelined attach/prepare/detach stream
    MAXPS4_PAIRING_STAGE_REPLY = 9,      // reading the replies
    MAXPS4_PAIRING_STAGE_REMOTE_PAIRING = 10, // RemotePairing handshake/tunnel
};

// 1 when this build links the idevice library, 0 otherwise.
int32_t maxps4_pairing_jit_available(void);

// Plain TCP connect to host:port within timeout_ms: 0 reachable, -errno
// otherwise. Used to tell "VPN off" apart from pairing/debugserver errors.
int32_t maxps4_pairing_probe(const char *host, uint16_t port, int32_t timeout_ms);

// Connect with the pairing file, switch debugserver to no-ack mode, write the
// whole pre-encoded packet `stream` in one go (it attaches to, prepares and
// detaches from THIS process, which is stopped in between), then read
// `replies` packets. Replies are copied to `out`, one per line, NUL-terminated.
// The error message of a failing stage goes to `out` instead.
// Returns 0, -ENOTSUP without idevice, or a negative error with `stage` set.
// `port`: 62078 for a lockdown file, the RemotePairing service port otherwise.
int32_t maxps4_pairing_jit_run(int32_t kind, const uint8_t *pairing, size_t pairing_length,
                               const char *host, uint16_t port,
                               const uint8_t *stream, size_t stream_length,
                               uint32_t replies, char *out, size_t out_length,
                               int32_t *stage);

#ifdef __cplusplus
}
#endif
