#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$ROOT/build"

for command_name in cmake pkg-config; do
    if ! command -v "$command_name" >/dev/null 2>&1; then
        printf 'Missing required command: %s\n' "$command_name" >&2
        exit 1
    fi
done

if ! pkg-config --exists gtk+-3.0 gtksourceview-4; then
    printf '%s\n' 'Missing GTK development packages.' >&2
    printf '%s\n' 'Install: libgtk-3-dev libgtksourceview-4-dev' >&2
    exit 1
fi

if [[ -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    cmake -S "$ROOT" -B "$BUILD_DIR"
elif command -v ninja >/dev/null 2>&1; then
    cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja
else
    cmake -S "$ROOT" -B "$BUILD_DIR"
fi

cmake --build "$BUILD_DIR" --parallel
ctest --test-dir "$BUILD_DIR" --output-on-failure
