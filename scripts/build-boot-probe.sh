#!/usr/bin/env bash
# Build the Linux boot probe (MaxPS4-iOS/Tools/ps4-boot-probe.cpp) in one
# command: fetch the pinned FEX sources CI uses, apply MaxPS4's FEX patches,
# configure and build the maxps4-boot-probe target.
#   bash scripts/build-boot-probe.sh [build directory, default build/boot-probe]
# Then run a game from its extracted directory (eboot.bin, sce_module/...):
#   build/boot-probe/fex/Bin/maxps4-boot-probe /path/to/CUSA01004 frames press saves
# Needs: Linux (ARM64 runs natively; x86-64 runs FEX's ARM64 code through its
# VIXL simulator, much slower), git, cmake, ninja, clang, python3.
# See docs/boot-probe.md. Game files are only read and never leave the machine.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT=${1:-$ROOT/build/boot-probe}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
AETHER=3347fc13f19860855ce91b66356940989ea6b6a6 VIXL=5f418449c48f6ca3ad37c47ec632f17a561c0580
SOURCE="$OUT/aether"
FEX="$SOURCE/runtime/sources/fexcore-darwin"
if [ ! -d "$SOURCE/.git" ]; then
  git clone --filter=blob:none --no-checkout https://github.com/Leviidev/AetherPS4.git "$SOURCE"
  git -C "$SOURCE" sparse-checkout set runtime/sources/fexcore-darwin
fi
git -C "$SOURCE" checkout -q "$AETHER"
if [ ! -d "$FEX/External/vixl/.git" ]; then
  git clone --filter=blob:none --no-checkout https://github.com/FEX-Emu/vixl.git "$FEX/External/vixl"
fi
git -C "$FEX/External/vixl" checkout -q "$VIXL"
options=()
case "$(uname -m)" in
  x86_64) options+=(-DENABLE_X86_HOST_DEBUG=ON -DENABLE_VIXL_SIMULATOR=ON -DCMAKE_CXX_FLAGS=-mavx)
          echo "x86-64 host: FEX's ARM64 code runs in the VIXL simulator (slow); an ARM64 Linux runs natively." >&2 ;;
  aarch64|arm64) ;;
  *) echo "Unsupported host $(uname -m)" >&2; exit 1 ;;
esac
# The patches are idempotent: a second run leaves the sources as they are.
for patch in dispatcher-init simulator-threads memcpy-mops-overlap; do
  python3 -B "$ROOT/scripts/patch-fexcore-$patch.py" "$FEX"
done
cmake -S "$FEX" -B "$OUT/fex" -G Ninja \
  -DCMAKE_C_COMPILER="${CC:-clang}" -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
  -DCMAKE_BUILD_TYPE="${MAXPS4_BUILD_TYPE:-Release}" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DCMAKE_PROJECT_TOP_LEVEL_INCLUDES="$ROOT/cmake/FEXCoreLinkedTests.cmake" \
  -DMAXPS4_ROOT="$ROOT" -DTUNE_CPU=none -DTUNE_ARCH=generic \
  -DBUILD_FEXCORE_ONLY=ON -DBUILD_FEXCORE_SMOKE=OFF -DBUILD_TESTING=OFF \
  -DBUILD_FEXCONFIG=OFF -DBUILD_THUNKS=OFF -DENABLE_GDB_SYMBOLS=OFF \
  -DENABLE_LTO=OFF -DENABLE_CCACHE=OFF -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF \
  -DENABLE_FEX_ALLOCATOR=OFF -DENABLE_VIXL_DISASSEMBLER=OFF -DENABLE_ZYDIS=OFF \
  -DOVERRIDE_VERSION=MaxPS4-Linked -DOVERRIDE_HASH=f2b679f6028ce1c38875233aecfcf5d3f8ebecec \
  "${options[@]}" > "$OUT/configure.log" 2>&1 || { tail -30 "$OUT/configure.log" >&2; exit 1; }
cmake --build "$OUT/fex" --target maxps4-boot-probe --parallel "${MAXPS4_BUILD_JOBS:-$(nproc)}" > "$OUT/build.log" 2>&1 \
  || { tail -40 "$OUT/build.log" >&2; exit 1; }
echo "$OUT/fex/Bin/maxps4-boot-probe"
