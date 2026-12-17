#!/usr/bin/env bash
# Build the idevice C library (MIT, https://github.com/jkcoxson/idevice) for
# iPhone: the lockdown/CoreDeviceProxy/RSD/debugserver client used by
# pairing-file JIT activation. Output: OUT/libidevice_ffi.a and OUT/idevice.h.
# scripts/build-fexcore-app.sh links it when present; without it the app keeps
# StikDebug activation only.
set -euo pipefail
OUT=${1:-build/idevice}
REV=49e95846aede47a819177fcd51fcfbf92f1087a1
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
mkdir -p "$OUT"
SRC="$OUT/src"
if [ ! -d "$SRC/.git" ]; then
  git clone --filter=blob:none --no-checkout https://github.com/jkcoxson/idevice.git "$SRC"
fi
git -C "$SRC" fetch --quiet origin "$REV" 2>/dev/null || true
git -C "$SRC" checkout --quiet --detach "$REV"
rustup target add aarch64-apple-ios
# Default features (full, aws-lc) are what upstream CI and StikDebug build.
TARGET_DIR="$(cd "$OUT" && pwd)/target"
(cd "$SRC/ffi" && IPHONEOS_DEPLOYMENT_TARGET=18.0 CARGO_TARGET_DIR="$TARGET_DIR" \
  cargo build --release --locked --target aarch64-apple-ios --lib)
cp "$TARGET_DIR/aarch64-apple-ios/release/libidevice_ffi.a" "$OUT/"
cp "$SRC/ffi/idevice.h" "$OUT/"
cp "$SRC/LICENSE.txt" "$OUT/LICENSE-idevice.txt"
grep -q 'debug_proxy_send_raw' "$OUT/idevice.h"
grep -q 'core_device_proxy_create_tcp_adapter' "$OUT/idevice.h"
grep -q 'tunnel_create_rppairing' "$OUT/idevice.h"
grep -q 'rp_pairing_file_from_bytes' "$OUT/idevice.h"
lipo -info "$OUT/libidevice_ffi.a"
echo "idevice $REV built: $OUT/libidevice_ffi.a"
