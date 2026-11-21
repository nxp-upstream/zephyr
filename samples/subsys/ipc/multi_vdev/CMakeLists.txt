cmake_minimum_required(VERSION 3.20.0)
# Copyright (c) 2020 STMicroelectronics
#
# SPDX-License-Identifier: Apache-2.0
#

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(multi_vdev)

target_include_directories(app PRIVATE ${LIBMETAL_INCLUDE_DIR} ${OPENAMP_INCLUDE_DIR} ${PLATFORM_DIR})

# The SoC linker scripts place .resource_table only together with the
# generic OpenAMP resource table (CONFIG_OPENAMP_RSC_TABLE), which this
# sample does not use.
if(NOT CONFIG_OPENAMP_RSC_TABLE)
  zephyr_linker_sources(ROM_SECTIONS resource_table.ld)
endif()

target_sources(app
        PRIVATE
        src/main.c
        src/resource_table.c
        src/addr_translation.c
)
target_sources_ifdef(CONFIG_MULTI_VDEV_CAN app PRIVATE src/dev_virtio_can.c)
target_sources_ifdef(CONFIG_MULTI_VDEV_ENTROPY app PRIVATE src/dev_virtio_entropy.c)
target_sources_ifdef(CONFIG_MULTI_VDEV_GPIO app PRIVATE src/dev_virtio_gpio.c)
target_sources_ifdef(CONFIG_MULTI_VDEV_I2C app PRIVATE src/dev_virtio_i2c.c)
target_sources_ifdef(CONFIG_MULTI_VDEV_SPI app PRIVATE src/dev_virtio_spi.c)
target_sources_ifdef(CONFIG_MULTI_VDEV_NET app PRIVATE src/dev_virtio_net.c)
