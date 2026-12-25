#!/bin/sh
# SPDX-FileCopyrightText: 2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# CI's host test run, inside an ESP-IDF environment: fetches the Lua of lua_engine's manifest through an empty IDF
# project, then tools/host_tests.sh.
set -eu
cd "$(dirname "$0")/.."
P=$(mktemp -d)
idf.py create-project --path "$P" lua_fetch > /dev/null
cp components/lua_engine/idf_component.yml "$P/main/"
idf.py -C "$P" reconfigure > "$P/log" 2>&1 || { tail -n 40 "$P/log"; exit 1; }
LUA_DIR=$P/managed_components/georgik__lua sh tools/host_tests.sh
