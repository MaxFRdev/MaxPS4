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
# The source revision, for the reports (as in the IPA).
/usr/libexec/PlistBuddy -c "Add :MaxPS4SourceRevision string $(git rev-parse HEAD)" "$APP/Contents/Info.plist" 2>/dev/null \
  || /usr/libexec/PlistBuddy -c "Set :MaxPS4SourceRevision $(git rev-parse HEAD)" "$APP/Contents/Info.plist"
# The app icon: the same artwork as the iPhone app.
ICONSET=build/mac/MaxPS4.iconset
rm -rf "$ICONSET"; mkdir -p "$ICONSET"
# Real PNGs at 72 dpi (iconutil refuses others); an icon that still fails
# leaves the app with the default icon rather than failing the build.
for size in 16 32 128 256 512; do
  for scale in 1 2; do
    suffix=""; if [ "$scale" = 2 ]; then suffix="@2x"; fi
    name="icon_${size}x${size}${suffix}.png"
    sips -s format png -s dpiWidth 72 -s dpiHeight 72 -z $((size * scale)) $((size * scale)) \
      MaxPS4-iOS/Resources/MaxPS4ExactIcon.png --out "$ICONSET/$name" >/dev/null
  done
done
if iconutil -c icns "$ICONSET" -o "$APP/Contents/Resources/MaxPS4.icns"; then
  /usr/libexec/PlistBuddy -c "Add :CFBundleIconFile string MaxPS4" "$APP/Contents/Info.plist" 2>/dev/null || true
else
  echo "::warning::App icon not generated (iconutil)"
fi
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
