/* SPDX-License-Identifier: Apache-2.0 */

#include <metal/compiler.h>

#ifndef _VIRTIO_NET_H
#define _VIRTIO_NET_H

/* Device has a MAC address in its configuration space. */
#define VIRTIO_NET_F_MAC	5

/* Queue indexes: receive queue and transmit queue as seen by the driver */
#define VIRTIO_NET_Q_RX		0
#define VIRTIO_NET_Q_TX		1

/* Ethernet header length */
#define VIRTIO_NET_ETH_HLEN	14

/*
 * Configuration space prefix used by the device. Only mac is meaningful,
 * status is present but VIRTIO_NET_F_STATUS is not offered.
 */
METAL_PACKED_BEGIN
struct virtio_net_config {
	uint8_t mac[6];
	uint16_t status;
} METAL_PACKED_END;

/*
 * Header in front of every frame (virtio 1.x layout, little-endian). The
 * driver negotiates VIRTIO_F_VERSION_1, so num_buffers is always present.
 */
METAL_PACKED_BEGIN
struct virtio_net_hdr_v1 {
	uint8_t flags;
	uint8_t gso_type;
	uint16_t hdr_len;
	uint16_t gso_size;
	uint16_t csum_start;
	uint16_t csum_offset;
	uint16_t num_buffers;
} METAL_PACKED_END;

#endif /* _VIRTIO_NET_H */
