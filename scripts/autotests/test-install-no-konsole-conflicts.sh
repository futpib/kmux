#!/usr/bin/env bash
# Verify that `cmake --install` installs no files conflicting with upstream
# KDE Konsole (such as konsole.kcfg, libkonsole*.so, or doc/HTML/*/konsole).

set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
BUILD_DIR="${KMUX_BUILD_DIR:-$REPO_ROOT/build}"

if [[ ! -f "$BUILD_DIR/cmake_install.cmake" ]]; then
    echo "INFRASTRUCTURE: $BUILD_DIR/cmake_install.cmake missing — configure and build first" >&2
    exit 2
fi

STAGE_DIR=$(mktemp -d "${TMPDIR:-/tmp}/kmux-install-conflict-test.XXXXXX")
trap 'rm -rf "$STAGE_DIR"' EXIT

DESTDIR="$STAGE_DIR" cmake --install "$BUILD_DIR" >/dev/null

mapfile -t all_files < <(
    find "$STAGE_DIR" -not -type d | sed "s|^$STAGE_DIR||" | sort
)

if (( ${#all_files[@]} == 0 )); then
    echo "FAIL: cmake --install produced no files" >&2
    exit 1
fi

conflicts=()
for path in "${all_files[@]}"; do
    if [[ "${path,,}" == *konsole* ]]; then
        conflicts+=("$path")
    fi
done

if (( ${#conflicts[@]} > 0 )); then
    echo "FAIL: installed files conflict with upstream konsole:" >&2
    printf '  %s\n' "${conflicts[@]}" >&2
    exit 1
fi

require_pattern() {
    local pattern=$1
    local desc=$2
    local path
    for path in "${all_files[@]}"; do
        if [[ "$path" == $pattern ]]; then
            return 0
        fi
    done
    echo "FAIL: expected installed file matching $desc ($pattern) not found" >&2
    exit 1
}

require_pattern '*/bin/kmux' 'kmux binary'
require_pattern '*/config.kcfg/kmux.kcfg' 'renamed kmux.kcfg'
require_pattern '*/libkmuxprivate.so*' 'kmuxprivate library'
require_pattern '*/libkmuxapp.so*' 'kmuxapp library'
require_pattern '*/doc/HTML/ar/kmux/index.docbook' 'Arabic kmux handbook'

echo "PASS: cmake --install installed ${#all_files[@]} files with zero konsole path conflicts"
