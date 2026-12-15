#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
PLUGIN_NAME="source-record-pro"
BUNDLE_DIR="$ROOT_DIR/dist/${PLUGIN_NAME}.plugin"
HEADERS_DIR="$ROOT_DIR/third_party/obs-33.0.3-headers"
SDK_PATH="$(xcrun --show-sdk-path)"

echo "==> Building ${PLUGIN_NAME}.plugin for macOS arm64 (OBS Studio 33.0.3 ABI)..."
rm -rf "$BUNDLE_DIR"
mkdir -p "$BUNDLE_DIR/Contents/MacOS"
mkdir -p "$BUNDLE_DIR/Contents/Resources/locale"

clang \
  -std=c11 \
  -O2 \
  -arch arm64 \
  -mmacosx-version-min=13.0 \
  -isysroot "$SDK_PATH" \
  -bundle \
  -fPIC \
  -fvisibility=hidden \
  -Wall -Wextra -Wno-unused-parameter -Werror=implicit-function-declaration \
  -I"$HEADERS_DIR/libobs" \
  -I"$HEADERS_DIR/frontend" \
  -I"$ROOT_DIR/third_party/simde" \
  -Wl,-undefined,dynamic_lookup \
  -o "$BUNDLE_DIR/Contents/MacOS/$PLUGIN_NAME" \
  "$ROOT_DIR/src/source-record-pro.c"

cp "$ROOT_DIR/Info.plist" "$BUNDLE_DIR/Contents/Info.plist"
cp "$ROOT_DIR/data/locale/en-US.ini" "$BUNDLE_DIR/Contents/Resources/locale/en-US.ini"

echo "==> Ad-hoc codesigning bundle locally..."
codesign --force --deep --sign - "$BUNDLE_DIR"

echo "==> Verifying Mach-O architecture, signature, and exported OBS symbols..."
file "$BUNDLE_DIR/Contents/MacOS/$PLUGIN_NAME"
codesign --verify --deep --strict "$BUNDLE_DIR"
nm -gU "$BUNDLE_DIR/Contents/MacOS/$PLUGIN_NAME" | grep -E "obs_module_(load|unload|ver|set_pointer|name|description)"

echo "==> Build succeeded: $BUNDLE_DIR"
