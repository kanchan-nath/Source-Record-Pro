#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
PLUGIN_NAME="source-record-pro.plugin"
SRC_BUNDLE="$ROOT_DIR/dist/$PLUGIN_NAME"
DEST_DIR="$HOME/Library/Application Support/obs-studio/plugins"

if [ ! -d "$SRC_BUNDLE" ]; then
  echo "Bundle not found at $SRC_BUNDLE — running ./build.sh first..."
  "$ROOT_DIR/build.sh"
fi

mkdir -p "$DEST_DIR"
rm -rf "$DEST_DIR/$PLUGIN_NAME"
cp -R "$SRC_BUNDLE" "$DEST_DIR/$PLUGIN_NAME"

# Remove any quarantine attributes just in case
xattr -cr "$DEST_DIR/$PLUGIN_NAME" 2>/dev/null || true

echo "==> Installed cleanly to: $DEST_DIR/$PLUGIN_NAME"
echo "==> Next step: Restart OBS Studio 33.0.3, right-click any Source -> Filters -> + -> Source Record Pro"
