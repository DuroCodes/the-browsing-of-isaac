#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
APP_NAME="The Binding of Isaac Repentance+.app"
SRC_APP="$REPO_ROOT/output/recomp/lift/boot-native/$APP_NAME"
REBUILD=0
DEST_DIR="/Applications"

for arg in "$@"; do
    case "$arg" in
        --rebuild) REBUILD=1 ;;
        -h|--help)
            echo "usage: $0 [--rebuild] [dest_dir]"
            exit 0
            ;;
        *) DEST_DIR="$arg" ;;
    esac
done
DEST_APP="$DEST_DIR/$APP_NAME"

if [[ ! -d "$DEST_DIR" ]]; then
    echo "error: destination directory does not exist: $DEST_DIR" >&2
    exit 1
fi

if [[ "$REBUILD" -eq 1 ]] || [[ ! -d "$SRC_APP" && ! -d "$DEST_APP" ]]; then
    PY="$REPO_ROOT/.venv/bin/python"
    [[ -x "$PY" ]] || PY="$(command -v python3)"
    "$PY" "$REPO_ROOT/scripts/recomp/lift/build_native.py" --jobs 8 --skip-copy --skip-patches
fi

if [[ -d "$SRC_APP" ]]; then
    if [[ -e "$DEST_APP" ]]; then
        echo "removing existing: $DEST_APP"
        rm -rf "$DEST_APP"
    fi
    echo "moving: $SRC_APP -> $DEST_APP"
    mv "$SRC_APP" "$DEST_APP"
elif [[ -d "$DEST_APP" ]]; then
    echo "already installed at: $DEST_APP (pass --rebuild to recompile and reinstall)"
else
    echo "error: built app not found at: $SRC_APP" >&2
    echo "run: \"$REPO_ROOT/.venv/bin/python\" \"$REPO_ROOT/scripts/recomp/lift/build_native.py\" --jobs 8" >&2
    exit 1
fi

# Keep Application Support resources symlink pointing at the installed .app bundle
# (never symlink writable files like savedatapath.txt into Contents/Resources).
APP_SUPPORT="$HOME/Library/Application Support/The Binding of Isaac Repentance+"
if [[ -d "$APP_SUPPORT" ]]; then
    ln -sfn "$DEST_APP/Contents/Resources/resources" "$APP_SUPPORT/resources"
    if [[ -L "$APP_SUPPORT/savedatapath.txt" ]]; then
        rm -f "$APP_SUPPORT/savedatapath.txt"
    fi
fi

codesign --force --deep --sign - "$DEST_APP"
codesign --verify --deep --strict "$DEST_APP"
echo "installed: $DEST_APP"
