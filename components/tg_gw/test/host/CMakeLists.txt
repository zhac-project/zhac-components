# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host tests of tg_gw_body.cpp: token, chat and parse_mode checks, the JSON
# body with its escaping, which HTTP answers are worth a retry.
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(tg_gw_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(tg_gw_body_host_test
    test_tg_gw_body.cpp
    ../../tg_gw_body.cpp
)

target_include_directories(tg_gw_body_host_test PRIVATE ../.. ../../include)
target_compile_options(tg_gw_body_host_test PRIVATE -Wall -Wextra -Werror)

enable_testing()
add_test(NAME tg_gw_body_host COMMAND tg_gw_body_host_test)
