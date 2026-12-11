#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
APP_NAME="The Binding of Isaac Repentance+.app"
SRC_APP="$REPO_ROOT/output/recomp/lift/boot-native/$APP_NAME"
DEST_DIR="${1:-/Applications}"
DEST_APP="$DEST_DIR/$APP_NAME"

if [[ ! -d "$SRC_APP" ]]; then
    echo "error: built app not found at: $SRC_APP" >&2
    echo "run: .venv/bin/python scripts/recomp/lift/build_native.py --jobs 8" >&2
    exit 1
fi

if [[ ! -d "$DEST_DIR" ]]; then
    echo "error: destination directory does not exist: $DEST_DIR" >&2
    exit 1
fi

if [[ -e "$DEST_APP" ]]; then
    echo "removing existing: $DEST_APP"
    rm -rf "$DEST_APP"
fi

echo "moving: $SRC_APP -> $DEST_APP"
mv "$SRC_APP" "$DEST_APP"

# Keep Application Support symlinks pointing at the moved .app bundle
APP_SUPPORT="$HOME/Library/Application Support/The Binding of Isaac Repentance+"
if [[ -d "$APP_SUPPORT" ]]; then
    ln -sfn "$DEST_APP/Contents/Resources/resources" "$APP_SUPPORT/resources"
    if [[ -f "$DEST_APP/Contents/Resources/savedatapath.txt" ]]; then
        ln -sfn "$DEST_APP/Contents/Resources/savedatapath.txt" "$APP_SUPPORT/savedatapath.txt"
    fi
fi

codesign --verify --deep --strict "$DEST_APP"
echo "installed: $DEST_APP"
