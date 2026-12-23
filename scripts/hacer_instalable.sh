#!/bin/bash
# Arma el instalable de DSP Server (.dmg) para Macs con Apple Silicon e Intel.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=build-instalable
APP="DSP Server"

cmake -S . -B "$OUT" -DCMAKE_BUILD_TYPE=Release "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
cmake --build "$OUT" --target dsp-server --parallel

codesign --verify --deep --strict "$OUT/$APP.app"
lipo "$OUT/$APP.app/Contents/MacOS/$APP" -verify_arch arm64 x86_64

VERSION=$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" "$OUT/$APP.app/Contents/Info.plist")
DMG="$OUT/DSP-Server-$VERSION.dmg"
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
ditto "$OUT/$APP.app" "$STAGE/$APP.app"
ln -s /Applications "$STAGE/Aplicaciones"
hdiutil create -volname "$APP" -srcfolder "$STAGE" -format UDZO -ov "$DMG"
echo "Listo: $DMG"
