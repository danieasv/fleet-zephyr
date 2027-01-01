# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  fleet.c
  coap.c
  map.c
  enrol.c
  shadow.c
  status.c
)
zephyr_library_sources_ifdef(CONFIG_FLEET_TRANSPORT_NRF91 session_nrf91.c)
zephyr_library_sources_ifdef(CONFIG_FLEET_TRANSPORT_NATIVE session_native.c)
zephyr_library_sources_ifdef(CONFIG_FLEET_OTA ota.c)
zephyr_library_sources_ifdef(CONFIG_FLEET_REMOTE_LOG log_backend.c)
zephyr_library_sources_ifdef(CONFIG_FLEET_COREDUMP coredump.c)

# A new build id for every build (the target always runs). The server finds
# the same string in log_dictionary.json and zephyr.elf, which is how logs and
# crash dumps are matched to the build that sent them.
set(FLEET_BUILD_ID_C ${CMAKE_CURRENT_BINARY_DIR}/fleet_build_id.c)
add_custom_target(fleet_build_id
  COMMAND ${CMAKE_COMMAND} -DOUT=${FLEET_BUILD_ID_C}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/build_id.cmake
  BYPRODUCTS ${FLEET_BUILD_ID_C}
)
zephyr_library_sources(${FLEET_BUILD_ID_C})
add_dependencies(${ZEPHYR_CURRENT_LIBRARY} fleet_build_id)
