# Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcux_isi)

set(isi_dir "${ZEPHYR_HAL_NXP_MODULE_DIR}/mcux/mcux-sdk-ng/drivers/isi")
target_compile_definitions(app PRIVATE CPU_MIMX9596AVZXN_cm7)
target_include_directories(app PRIVATE
  include
  "${ZEPHYR_BASE}/drivers/video"
  "${isi_dir}"
  "${ZEPHYR_HAL_NXP_MODULE_DIR}/mcux/mcux-sdk-ng/devices/i.MX/i.MX95/periph"
)
target_sources(app PRIVATE
  src/main.c
  "${isi_dir}/fsl_isi.c"
)
