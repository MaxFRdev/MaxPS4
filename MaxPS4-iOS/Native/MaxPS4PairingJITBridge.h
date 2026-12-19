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

// Stages reported through `stage` when opening the session or a round fails.
enum {
    MAXPS4_PAIRING_STAGE_NONE = 0,
    MAXPS4_PAIRING_STAGE_PAIRING_FILE = 1,
    MAXPS4_PAIRING_STAGE_PROVIDER = 2,
    MAXPS4_PAIRING_STAGE_LOCKDOWN = 3,   // lockdownd / CoreDeviceProxy start
    MAXPS4_PAIRING_STAGE_TUNNEL = 4,     // userspace TCP adapter, RSD port
    MAXPS4_PAIRING_STAGE_RSD = 5,        // RemoteServiceDiscovery handshake
    MAXPS4_PAIRING_STAGE_DEBUGSERVER = 6,// debug proxy service connection
    MAXPS4_PAIRING_STAGE_NOACK = 7,      // QStartNoAckMode
    MAXPS4_PAIRING_STAGE_SEND = 8,       // pipelined attach/prepare/detach stream of a round
    MAXPS4_PAIRING_STAGE_REPLY = 9,      // reading the replies
    MAXPS4_PAIRING_STAGE_REMOTE_PAIRING = 10, // RemotePairing handshake/tunnel
};

// 1 when this build links the idevice library, 0 otherwise.
int32_t maxps4_pairing_jit_available(void);

// Plain TCP connect to host:port within timeout_ms: 0 reachable, -errno
// otherwise. Used to tell "VPN off" apart from pairing/debugserver errors.
int32_t maxps4_pairing_probe(const char *host, uint16_t port, int32_t timeout_ms);

// One activation: the tunnel opened with the pairing file, reused by every
// debugserver session of the activation. Opaque; Swift sees an OpaquePointer.
typedef struct MaxPS4PairingSession MaxPS4PairingSession;

// Open the tunnel with the pairing file (RemotePairing or lockdownd, then RSD).
// No debugserver connection yet. On success *session must be closed with
// maxps4_pairing_session_close. The error message of a failing stage goes to
// `out`. Returns 0, -ENOTSUP without idevice, or a negative error with `stage`.
// `port`: 62078 for a lockdown file, the RemotePairing service port otherwise.
int32_t maxps4_pairing_session_open(int32_t kind, const uint8_t *pairing, size_t pairing_length,
                                    const char *host, uint16_t port, MaxPS4PairingSession **session,
                                    char *out, size_t out_length, int32_t *stage);

// One round over that tunnel: connect to debugserver and switch to no-ack mode
// (unless the previous round kept its connection open), write the whole
// pre-encoded packet `stream` in one go (it attaches to, prepares and detaches
// from or resumes THIS process, which is stopped in between; a round on a kept
// connection is sent while this process runs, attached), then read `replies`
// packets. With keep_connection != 0 the connection stays open for the next
// round; otherwise, and on any error, it is closed. Replies are copied to `out`,
// one per line, NUL-terminated; the error message of a failing stage instead.
// `timings_ns` (may be null) gets, in nanoseconds: [0] debugserver connection
// and no-ack mode (0 when the connection was kept), [1] send to last reply (attach, writes, detach: MaxPS4 is
// stopped for most of it), [2] closing the connection.
int32_t maxps4_pairing_session_round(MaxPS4PairingSession *session,
                                     const uint8_t *stream, size_t stream_length, uint32_t replies,
                                     char *out, size_t out_length, int32_t *stage, uint64_t timings_ns[3],
                                     int32_t keep_connection);

void maxps4_pairing_session_close(MaxPS4PairingSession *session);

#ifdef __cplusplus
}
#endif
