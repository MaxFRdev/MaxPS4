# Enabling the JIT with a pairing file (no StikDebug)

MaxPS4 can enable its own JIT with the same pairing file SideStore uses. It
connects to its own iPhone's `debugserver`, attaches to itself, prepares the
memory FEXCore needs and detaches. StikDebug stays available as a fallback
(see [fexcore-stikdebug-jit.md](fexcore-stikdebug-jit.md)).

> **Status:** builds in CI and passes host tests. **Not yet validated on an
> iPhone.** See [What still needs an iPhone](#what-still-needs-an-iphone).

## How StikDebug does it, and what MaxPS4 reuses

StikDebug (iOS 17+) uses the [idevice](https://github.com/jkcoxson/idevice)
library (MIT):

1. Connect to `lockdownd` at `10.7.0.1:62078`. That address is the iPhone
   itself, reached through a loopback VPN (LocalDevVPN, StosVPN).
2. Start `CoreDeviceProxy` with the pairing file. Open a userspace TCP tunnel
   over it, then the RemoteServiceDiscovery (RSD) handshake.
3. Connect to `debugserver` (`com.apple.internal.dt.remote.debugproxy`). It
   needs the developer disk image to be mounted.
4. Attach with `vAttach;<pid>` and run a script. On TXM devices (A15 and
   later, iOS 26+), attaching and detaching is not enough: each executable page
   must be "prepared" by a debugger write. StikDebug's `prepare_memory_region`
   writes one byte (`M<addr>,1:69`) per 16 KiB page.
5. Detach with `D`.

MaxPS4's StikDebug script (`Resources/JIT/maxps4-stik.js`) allocates three RX
regions with `_M`, prepares them and publishes their addresses in a
process-local mailbox. `maxps4_jit_prepare()` then validates them, makes RW
aliases and runs a native canary.

## Two pairing file formats

- **RPPairing** (recent StikDebug, `pairingFile.plist`): `public_key` and
  `private_key` (32-byte Ed25519 keys) and `identifier`. MaxPS4 finds the
  iPhone's RemotePairing service port with Bonjour (`_remotepairing._tcp`,
  preferring the loopback interface). If Bonjour finds nothing within 4
  seconds, it uses 49152. MaxPS4 then calls `tunnel_create_rppairing` on
  `10.7.0.1:<port>`: pair-verify with the stored key, userspace TCP tunnel and
  RSD in one step. This is the path recent StikDebug uses, and the one to use on
  recent iOS.
- **Lockdown** (SideStore, `.mobiledevicepairing`): `lockdownd` at
  `10.7.0.1:62078`, then `CoreDeviceProxy` and RSD, as described above.

Both end at the same debugserver connection. MaxPS4 detects the format when the
file is imported. The app's Info.plist declares `_remotepairing._tcp` in
`NSBonjourServices`, with a local-network usage text. Under LiveContainer,
LiveContainer's Info.plist applies, so Bonjour may fail and the fallback port is
used.

## The difference: MaxPS4 is the debugged process

`vAttach` stops **every thread** of the target, and here the target is MaxPS4.
So the thread that talks to debugserver stops, and so does idevice's userspace
TCP stack. Nothing can be read or decided while the process is stopped.

So MaxPS4 decides everything **before** attaching:

1. `maxps4_jit_begin()` creates the mailbox and nonce (unchanged).
2. `maxps4_jit_reserve_self()` reserves the three RX regions **in MaxPS4**
   (`vm_allocate` + `vm_protect(RX)`, never writable). StikDebug's
   `universal.js` already supports app-supplied regions this way (`x0 != 0`).
   Their sizes come from `maxps4_jit_region_sizes()`: 16 KiB (dispatcher),
   512 MiB (FEX code cache, FEX's `INITIAL_CODE_SIZE`) and one host page
   (canary). `maxps4_jit_prepare` checks and releases exactly these sizes. Before
   that single definition, a 16 MiB reservation checked as 512 MiB failed the
   RX check, and the rollback freed 512 MiB from the region's start, including
   unrelated MaxPS4 memory: the app crashed on the JIT screen.
3. `MaxPS4PairingJITPlan` builds the packets: a debugger write in every 16 KiB
   page, 32,770 pages. Two neighbouring pages share one 2-byte write across
   their boundary (`M<page+16383>,2:6969`): debugserver splits it per page and
   does the same protection change and write on each, so 16,386 writes. That is
   far too much to send before the stop, so the writes are split into
   **rounds** of at most 2,048 (9 rounds). Each round is its own debugserver
   session: `vAttach`, its writes, then `D`, about 43 KB, the size that worked
   on iPhone. Only the last round writes the mailbox metadata and the nonce
   last, so a partial preparation is never published.

   Measured on iPhone (17 rounds of 2,048 one-page writes): 19.3 s in all,
   1.13 s per round, of which about 0.9 s is the session itself (debugserver
   connection, attach, detach) and only about 0.25 s the 2,048 writes. Fewer
   rounds is what saves time, hence two pages per write.
4. The native bridge (`MaxPS4PairingJITBridge.cpp`) opens the tunnel once
   (`maxps4_pairing_session_open`). For each round
   (`maxps4_pairing_session_round`), it opens a new debugserver connection over
   that tunnel, sets no-ack mode, then sends the round's stream in **one
   write**. idevice's TCP stack (jktcp) sends up to the peer window without
   waiting for ACKs (1 MiB cap), so the stream is on its way before debugserver
   even reads `vAttach`. debugserver runs the packets in order, and `D` resumes
   MaxPS4.
5. MaxPS4 reads each round's replies: a stop packet, then `OK` for every write
   and for `D`. Any other reply stops the activation and releases the regions
   (`maxps4_jit_self_abort`), except a failed `D` in the last round, after the
   mailbox was written. Then the usual check runs (`maxps4_jit_prepare` + FEX
   probe), exactly as after StikDebug.

The app freezes briefly during each round, and the JIT screen shows the round
in progress between them. After the check, the detail text gives the timings:
tunnel, all rounds (average and slowest), each round's average split
(debugserver connection, attached, close) and the JIT check.

### Experimental: one debugserver connection for every round

Each round costs about 0.9 s of debugserver connection, attach and detach, and
only about 0.25 s of writes. With **Une seule connexion debugserver** on (JIT
screen, off by default, key `maxps4.jit.pairingSingleConnection`), the rounds
share one connection and one attach:

- the first round is `vAttach`, its writes, then `c` instead of `D`: MaxPS4
  runs on, still attached, and reads the replies (the stop and one `OK` per
  write; `c` has no reply of its own);
- the later rounds are sent **while MaxPS4 runs**, still attached: their
  writes need no stop, so MaxPS4 reads each `OK` as it comes and is never
  stopped with packets left to send;
- only the last round writes the mailbox and the nonce and ends with `D`,
  which debugserver handles synchronously (it stops MaxPS4, then detaches).

The bridge keeps the connection in the session between rounds
(`keep_connection`) and closes it after any failure, which makes debugserver
detach. Expected: about 0.9 s once plus 9 rounds of writes, instead of
9 × 1.1 s.

**Why not interrupt between rounds:** the first version of this mode started
each later round with the interrupt byte `0x03` and ended it with `c`. The
interrupt is asynchronous: debugserver could handle the round's `c` before the
stop had happened, then MaxPS4 stopped with no client left to resume it. On
iPhone (Dec 19) the activation froze with this option and worked without it.

To check on iPhone: that debugserver accepts memory writes while MaxPS4 runs
(a refusal fails the activation with the write's reply, it does not freeze),
the timings in the detail text, and that nothing else in MaxPS4 raises an
exception while it runs attached between rounds (that would stop MaxPS4 with
no client left to resume it).

**If it freezes anyway:** the activation step saved for the next launch is
tagged ` · connexion unique` while this mode runs. When the next launch finds
such an unfinished step, MaxPS4 turns the option off and activates at once in
the normal mode (if automatic activation is on), with a note saying so. An
unfinished activation in the normal mode still waits for the button, as before.

## Using it

1. In SideStore, make sure the pairing file works (SideStore refreshes apps).
   Copy it to Files: usually `ALTPairingFile.mobiledevicepairing`.
2. Mount the developer disk image once, with StikDebug or SideStore. It stays
   mounted until the iPhone restarts.
3. Turn on LocalDevVPN or StosVPN.
4. In MaxPS4: **JIT** → **Import the pairing file…** → pick the file. MaxPS4
   checks it and keeps a private copy in Application Support. That copy is not
   visible in Files and is excluded from backups. A second copy goes to the keychain (this device
   only): if the app is deleted and reinstalled with a new IPA, MaxPS4 restores
   the file from it, so it is imported only once.
5. Tap **Enable with the pairing file**. When it succeeds, the screen shows
   **JIT ready**.

Under LiveContainer, `getpid()` is LiveContainer's process: debugserver needs
`get-task-allow` in **LiveContainer's** signature (same as with StikDebug).

## Activation at launch

The JIT belongs to one process, so it must be enabled at every launch. When a
pairing file is stored, MaxPS4 runs the same activation once at launch
(`MaxPS4PairingAutoActivation`), in the background. It runs only if the JIT
memory is idle (`maxps4_jit_state() == 0`) and the **Activer automatiquement au
lancement** switch is on (default on, key `maxps4.jit.autoPairing`). The launch
activation and the button share one runner, so two activations never overlap.
The JIT screen shows the result, and verifies the JIT when the memory was
published. With the VPN off, the launch attempt fails quietly after the 3-second
connection check.

An activation or a JIT check that never returns (MaxPS4 crashed, froze or was
killed) leaves a mark in UserDefaults (`maxps4.jit.pairingInProgress` with the
round, `maxps4.jit.checkInProgress`). At the next launch MaxPS4 does not retry
that step by itself, so it cannot crash at every launch: the JIT screen explains
what was interrupted, and the buttons retry it.

## Error messages

| Situation | What MaxPS4 says |
| --- | --- |
| VPN off | The local VPN does not answer on 10.7.0.1 |
| File is not a plist, is incomplete, or is a broken RPPairing file | Which keys are missing or invalid |
| RemotePairing refused | The RPPairing file does not match this iPhone or was forgotten (passcode change, update, reset): pair again in StikDebug |
| lockdownd refuses | The pairing file does not match this iPhone or was invalidated (passcode change, update, reset) |
| Tunnel fails | Check the VPN and Developer Mode |
| debugserver missing | The developer disk image is probably not mounted |
| `vAttach` refused | `get-task-allow` missing (LiveContainer's signature under LiveContainer) |
| A page write refused | The JIT memory was not prepared; the regions are released |

## Build

`scripts/build-idevice-ios.sh` builds `libidevice_ffi.a` for `aarch64-apple-ios`
from a pinned idevice commit, with its default features, like StikDebug and
upstream CI. `scripts/build-fexcore-app.sh` links it when present
(`MAXPS4_WITH_IDEVICE=1`) and ships the MIT notice in
`MaxPS4.app/ThirdPartyLicenses/`. Without the library, the bridge returns
`-ENOTSUP` and the app shows only the StikDebug activation.

## Tests

- `Tests/PairingFileTest.swift`: XML and binary lockdown and RPPairing files,
  junk and invalid RPPairing refused, missing keys listed, private store.
- `Tests/PairingJITPlanTest.swift`: GDB framing and checksums, the exact
  rounds (attach, page writes, detach; mailbox and nonce only in the last),
  two pages per write across their boundary, every page of the 512 MiB cache
  touched once and in order, each round under 48 KiB, invalid requests, per-round reply evaluation, messages.
- `Tests/FEXJITMemoryTest.cpp` (macOS, real Mach VM): `maxps4_jit_region_sizes`,
  self-reserved regions mapped at those sizes and never refused by the size
  checks, released after an abort, a debugger refusal or a publication
  followed by cancel.
- `Tests/FEXJITUnsupportedHostTest.cpp`: the new ABI returns `-ENOTSUP` off iOS.

## What still needs an iPhone

- That debugserver accepts `vAttach` from the process it attaches to, and that
  the pipelined stream gets through before the stop on a real device (VPN
  extension, tunnel, window size).
- That TXM accepts regions reserved by MaxPS4 (rather than `_M` from the
  debugger) after the per-page writes: `maxps4_jit_prepare` must pass
  `vm-remap`, the RW protections and the canary.
- That linking idevice (Rust, aws-lc) into the app works at run time: no
  missing symbol and no crash at launch.
- Every error message in the table above, especially VPN off and DDI not
  mounted.
- The same under LiveContainer.
- What happens if the connection drops while MaxPS4 is stopped. debugserver
  should detach when its client goes away, but if it does not, MaxPS4 stays
  frozen and has to be killed.
