/*
 * Copyright (c) 2026 Francesco Valla
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _APP_VIRTIO_CONFIG_H
#define _APP_VIRTIO_CONFIG_H

#include <zephyr/types.h>
#include <zephyr/devicetree.h>

#define V_GPIO_NUM 28

extern const uint8_t v_gpio_names[];
extern const size_t v_gpio_names_len;

/* Devicetree node of the network device (zephyr,multi-vdev-net) */
#define V_NET_NODE		DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_multi_vdev_net)

#endif // _APP_VIRTIO_CONFIG_H
