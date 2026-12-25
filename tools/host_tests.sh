#!/bin/sh
# SPDX-FileCopyrightText: 2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Every host test of this repo: each CTest tree under a component's test/ (or test/ itself) that is no IDF project.
#   sh tools/host_tests.sh        exits 1 when one failed; a failure prints the end of its log
# Needs g++, cmake, a sibling embedded-zhc checkout (or EMBEDDED_ZHC_PATH), and Lua: LUA_DIR=<georgik__lua>, or the
# one a sibling zhac-wired-core has after its IDF configure. JOBS trees at once (default 3). Builds outside the trees.
set -u
export R=$(cd "$(dirname "$0")/.." && pwd)
export B=$(mktemp -d "${TMPDIR:-/tmp}/zhac-components-tests.XXXXXX")
trap 'rm -rf "$B"' EXIT
export LUA_DIR=${LUA_DIR:-$R/../zhac-wired-core/managed_components/georgik__lua}
for t in "$R"/components/*/test "$R"/components/*/test/*; do
    [ -f "$t/CMakeLists.txt" ] || continue
    grep -qE 'project\.cmake|idf_component_register' "$t/CMakeLists.txt" || echo "$t"
done > "$B/trees"
[ -s "$B/trees" ] || { echo "no host tests found" >&2; exit 1; }
xargs -P "${JOBS:-3}" -I{} sh -c '
    t=$1; n=$(printf %s "${t#"$R/components/"}" | tr / _); log=$B/$n.log
    if cmake -S "$t" -B "$B/$n" -DLUA_DIR="$LUA_DIR" > "$log" 2>&1 && cmake --build "$B/$n" -j2 >> "$log" 2>&1 &&
        ctest --test-dir "$B/$n" --output-on-failure --no-tests=error >> "$log" 2>&1; then
        echo "ok      $n"
    else
        printf "FAILED  %s\n%s\n" "$n" "$(tail -n 40 "$log")"; exit 1
    fi' _ {} < "$B/trees"
