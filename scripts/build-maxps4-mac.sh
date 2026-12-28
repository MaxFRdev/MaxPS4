#!/usr/bin/env bash
# Build the playable macOS app (Apple silicon): the optimized engine runtime
# for macOS, then MaxPS4.app with the runtime embedded, signed ad hoc.
# Output: build/mac/MaxPS4.app and build/MaxPS4-macOS.zip.
set -euo pipefail
SOURCE=${1:?Usage: scripts/build-maxps4-mac.sh AETHER_CHECKOUT}
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
mkdir -p build/diagnostics
RUNTIME=build/mac-runtime
# The FEX patches apply to the pinned checkout in place and check its
# pristine text first: start again from it when an earlier build left it patched.
git -C "$SOURCE" checkout -q -- runtime/sources/fexcore-darwin
bash scripts/build-fexcore-darwin-ios.sh "$SOURCE" "$RUNTIME" --mac-app
LIB="$RUNTIME/libMaxPS4FEXRuntime.dylib"
test -s "$LIB"
xcrun install_name_tool -id '@rpath/libMaxPS4FEXRuntime.dylib' "$LIB"
# The app icon: the iPhone app's artwork as the Mac icon set of an asset
# catalog, compiled by actool (iconutil refused the icon set: "Failed to
# generate ICNS", the app kept the default icon). MaxPS4MacIcon.png is
# MaxPS4ExactIcon.png's rounded tile cut out of its black square and fitted
# to macOS's icon grid (824 px of 1024, transparent margin, soft shadow):
# the full square showed with black corners in the Dock.
ICONS=build/mac-assets/Assets.xcassets/AppIcon.appiconset
rm -rf build/mac-assets; mkdir -p "$ICONS"
for size in 16 32 128 256 512; do
  for scale in 1 2; do
    pixels=$((size * scale))
    sips -s format png -z "$pixels" "$pixels" MaxPS4-macOS/Resources/MaxPS4MacIcon.png \
      --out "$ICONS/icon_${size}_${scale}x.png" >/dev/null
  done
done
python3 - build/mac-assets/Assets.xcassets <<'PYICON'
import json, struct, sys
from pathlib import Path
root = Path(sys.argv[1])
images = []
for size in (16, 32, 128, 256, 512):
    for scale in (1, 2):
        name = f'icon_{size}_{scale}x.png'
        data = (root / 'AppIcon.appiconset' / name).read_bytes()
        if data[:8] != b'\x89PNG\r\n\x1a\n' or struct.unpack_from('>II', data, 16) != (size * scale, size * scale):
            raise SystemExit(f'Mac app icon {name} is not a {size * scale}px PNG')
        images.append({'filename': name, 'idiom': 'mac', 'scale': f'{scale}x', 'size': f'{size}x{size}'})
info = {'author': 'xcode', 'version': 1}
(root / 'Contents.json').write_text(json.dumps({'info': info}))
(root / 'AppIcon.appiconset/Contents.json').write_text(json.dumps({'images': images, 'info': info}, indent=1))
PYICON
xcodegen generate --spec MaxPS4-macOS/project.yml
xcodebuild -project MaxPS4-macOS/MaxPS4-macOS.xcodeproj -scheme MaxPS4 \
  -configuration Release -sdk macosx -destination 'generic/platform=macOS' \
  -derivedDataPath build/xcode-mac CODE_SIGNING_ALLOWED=NO \
  build 2>&1 | tee build/diagnostics/mac-app-build.log
mkdir -p build/mac
APP=build/mac/MaxPS4.app
rm -rf "$APP"
cp -R build/xcode-mac/Build/Products/Release/MaxPS4.app "$APP"
mkdir -p "$APP/Contents/Frameworks"
cp "$LIB" "$APP/Contents/Frameworks/"
# The icon must be in: actool's Assets.car and AppIcon.icns, named in Info.plist.
test -s "$APP/Contents/Resources/Assets.car"
test -s "$APP/Contents/Resources/AppIcon.icns"
/usr/libexec/PlistBuddy -c "Print :CFBundleIconName" "$APP/Contents/Info.plist" | grep -qx AppIcon
# The source revision, for the reports (as in the IPA).
/usr/libexec/PlistBuddy -c "Add :MaxPS4SourceRevision string $(git rev-parse HEAD)" "$APP/Contents/Info.plist" 2>/dev/null \
  || /usr/libexec/PlistBuddy -c "Set :MaxPS4SourceRevision $(git rev-parse HEAD)" "$APP/Contents/Info.plist"
# Ad hoc signatures: the runtime first, then the app with its JIT entitlement.
codesign --force --sign - "$APP/Contents/Frameworks/libMaxPS4FEXRuntime.dylib"
codesign --force --sign - --entitlements MaxPS4-macOS/MaxPS4.entitlements "$APP"
codesign --verify --strict --verbose=2 "$APP"
codesign -d --entitlements - "$APP" > build/diagnostics/mac-app-entitlements.plist
# The app must find the runtime it embeds, and export nothing missing.
xcrun otool -L "$APP/Contents/MacOS/MaxPS4" | tee build/diagnostics/mac-app-libraries.txt
grep -q '@rpath/libMaxPS4FEXRuntime.dylib' build/diagnostics/mac-app-libraries.txt
xcrun nm -u "$APP/Contents/MacOS/MaxPS4" > build/diagnostics/mac-app-imports.txt
xcrun nm -gU "$APP/Contents/Frameworks/libMaxPS4FEXRuntime.dylib" > build/diagnostics/mac-app-runtime-exports.txt
missing=0
for symbol in $(grep -oE '_maxps4_[a-z0-9_]+' build/diagnostics/mac-app-imports.txt | sort -u); do
  if ! grep -q " ${symbol}$" build/diagnostics/mac-app-runtime-exports.txt; then
    echo "Runtime export missing: ${symbol}" >&2; missing=1
  fi
done
test "$missing" = 0
# Zipped with ditto, which keeps the signature and the bundle's symlinks.
rm -f build/MaxPS4-macOS.zip
ditto -c -k --keepParent "$APP" build/MaxPS4-macOS.zip
echo "MaxPS4.app ready: build/mac/MaxPS4.app ($(du -sh "$APP" | cut -f1)), archive build/MaxPS4-macOS.zip"
