# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# The network: LTE on the nRF91 boards, Wi-Fi on the nRF7002 DK. For another
# board, pass -DFLEET_NET=lte or -DFLEET_NET=wifi.
# In a sysbuild build the board name is only in sysbuild's cache this early.
set(board "${BOARD}")
if(NOT board AND SYSBUILD_CACHE)
  file(STRINGS ${SYSBUILD_CACHE} board REGEX "^BOARD:STRING=" LIMIT_COUNT 1)
endif()
if(NOT FLEET_NET)
  if(board MATCHES "nrf7002dk")
    set(FLEET_NET wifi)
  else()
    set(FLEET_NET lte)
  endif()
endif()
set(EXTRA_CONF_FILE ${CMAKE_CURRENT_LIST_DIR}/net-${FLEET_NET}.conf)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(hello_fleet)

target_sources(app PRIVATE src/main.c src/net_${FLEET_NET}.c)
