# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

if(SB_CONFIG_SAMPLE_USE_CPU1)
  # The main image inherits global extra overlays if it has no image-specific list.
  if(DEFINED CACHE{${DEFAULT_IMAGE}_EXTRA_DTC_OVERLAY_FILE})
    set(overlay_var ${DEFAULT_IMAGE}_EXTRA_DTC_OVERLAY_FILE)
  else()
    set(overlay_var EXTRA_DTC_OVERLAY_FILE)
  endif()
  sysbuild_cache_set(VAR ${overlay_var} APPEND REMOVE_DUPLICATES "${APP_DIR}/dual.overlay")

  ExternalZephyrProject_Add(
    APPLICATION remote
    SOURCE_DIR ${APP_DIR}/remote
    BOARD frdm_mcxe32b/mcxe32b/cpu1
  )
  set_config_bool(${DEFAULT_IMAGE} CONFIG_SAMPLE_USE_CPU1 y)
  set_config_int(${DEFAULT_IMAGE} CONFIG_FLASH_LOAD_SIZE 0x200000)
  sysbuild_add_dependencies(FLASH ${DEFAULT_IMAGE} remote)
endif()
