# SPDX-License-Identifier: Apache-2.0

# nRF7002 DK: MCUboot gets the layout with the secondary slot in external
# flash. (sysbuild/mcuboot.conf applies to every board.)
if(SB_CONFIG_BOARD_NRF7002DK_NRF5340_CPUAPP_NS)
  foreach(kind EXTRA_DTC_OVERLAY_FILE:overlay EXTRA_CONF_FILE:conf)
    string(REPLACE ":" ";" kind ${kind})
    list(GET kind 0 var)
    list(GET kind 1 ext)
    set(file ${CMAKE_CURRENT_LIST_DIR}/sysbuild/mcuboot_nrf7002dk.${ext})
    if(NOT file IN_LIST mcuboot_${var})
      set(mcuboot_${var} ${mcuboot_${var}} ${file} CACHE INTERNAL "" FORCE)
    endif()
  endforeach()
endif()
