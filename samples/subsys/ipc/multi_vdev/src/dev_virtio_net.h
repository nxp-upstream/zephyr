/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Virtio network device implementation
 *
 * Directions are named from the driver's point of view, as in the CAN
 * module: the driver receives on queue 0 and transmits on queue 1.
 *
 * Receive (queue 0): dev_virtio_net_receive() takes one writable chain per
 * frame and fills it with a zeroed virtio_net_hdr_v1 (num_buffers = 1)
 * followed by the frame, copied straight from the net_pkt fragments. The
 * device does not ask for notifications on this queue: it looks for a
 * buffer whenever it has a frame.
 *
 * Transmit (queue 1): the device skips the 12-byte header and copies the
 * frame straight into a net_pkt, which it hands to the network stack. The
 * net_pkt is allocated before the chain is taken from the ring: without
 * one the chain stays in the ring and dev_virtio_net_tx_pending() reports
 * that the queue has to be served again after DEV_VIRTIO_NET_RETRY_MS.
 * While the queue is drained, notifications from the driver are turned
 * off; they are turned on again once the queue is empty.
 *
 * Every buffer address and length taken from a descriptor must lie inside
 * the buffer pool given at init time. A chain that breaks this rule, is
 * longer than DEV_VIRTIO_NET_MAX_SEGS, mixes buffer directions or uses
 * indirect descriptors is returned to the driver unused and counted. An
 * out of range head index or an available index that moved by more than
 * the ring size stops the device: no queue is touched any more until the
 * device is deinitialized and initialized again.
 *
 * The device never keeps a chain between calls: every chain it takes is
 * returned to the used ring, or left in the ring, before the call returns.
 *
 * The module takes no lock. The caller serialises the calls that use a
 * queue: dev_virtio_net_receive() calls among themselves, the transmit
 * queue (rproc_virtio_notified() and dev_virtio_net_set_polling()) in one
 * thread, and init and deinit against both. The counters are written
 * without a lock by the code serving each queue; a reader in another
 * thread may see a 64-bit byte counter half updated, and bad_chains,
 * which both queues count, may miss an increment.
 */

#ifndef _DEV_VIRTIO_NET_H_
#define _DEV_VIRTIO_NET_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <metal/io.h>
#include <openamp/virtio.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>

#include "virtio_net.h"

#define VIRTIO_NET_VRINGS	2

/* Most descriptors with data in one chain; Linux without SG uses 1 or 2 */
#define DEV_VIRTIO_NET_MAX_SEGS	8

/* Retry period while a frame from the driver waits for a net_pkt */
#define DEV_VIRTIO_NET_RETRY_MS	1

#if defined __cplusplus
extern "C" {
#endif

/** @brief Counters of the virtio network device, kept across init calls */
struct dev_virtio_net_stats {
	/** Frames put into the receive queue of the driver */
	uint32_t rx_frames;
	/** Bytes of those frames, without the virtio header */
	uint64_t rx_bytes;
	/** Frames for the driver dropped: no receive buffer available */
	uint32_t rx_no_buffer;
	/** Frames for the driver dropped: receive buffer too small or bad */
	uint32_t rx_bad_buffer;
	/** Frames taken from the transmit queue of the driver */
	uint32_t tx_frames;
	/** Bytes of those frames, without the virtio header */
	uint64_t tx_bytes;
	/** Transmitted frames dropped: shorter than an Ethernet header */
	uint32_t tx_short;
	/** Transmitted frames dropped: longer than the interface MTU allows */
	uint32_t tx_long;
	/** Transmitted frames the network stack did not accept */
	uint32_t tx_stack_drops;
	/** Times a transmitted frame stayed in the ring for lack of a net_pkt */
	uint32_t tx_waits;
	/** Chains returned unused because they failed validation */
	uint32_t bad_chains;
};

/** @brief Representation of a network device based on virtio */
struct dev_virtio_net_device {
	/** Pointer to the virtio device */
	struct virtio_device *vdev;

	/** Receive queue of the driver, written by the device */
	struct virtqueue *vq_rx;

	/** Transmit queue of the driver, read by the device */
	struct virtqueue *vq_tx;

	/** Interface that frames transmitted by the driver are passed to */
	struct net_if *iface;

	/** Buffer pool all descriptor addresses must lie in */
	uintptr_t pool_start;
	size_t pool_size;

	/** Set on a malformed ring, cleared only by a new init */
	bool stopped;

	/** A frame transmitted by the driver waits for a net_pkt */
	bool tx_pending;

	/** Never ask the driver for notifications, see dev_virtio_net_set_polling() */
	bool polling;

	/** Counters */
	struct dev_virtio_net_stats stats;
};

/**
 * @brief Initialize virtio network device
 *
 * The counters are kept from earlier calls.
 *
 * @param vndev		Pointer to the network virtio device
 * @param vdev		Pointer to the virtio device
 * @param iface		Interface frames transmitted by the driver go to
 * @param pool_start	Start of the buffer pool
 * @param pool_size	Size of the buffer pool
 * @param shm_io	Pointer to the share memory I/O region.
 *
 * @return Status of function execution
 */
int dev_virtio_net_init_vdev(struct dev_virtio_net_device *vndev,
			     struct virtio_device *vdev, struct net_if *iface,
			     uintptr_t pool_start, size_t pool_size,
			     struct metal_io_region *shm_io);

/**
 * @brief Deinitialize network virtio device
 *
 * @param vndev	Pointer to the network virtio device
 */
void dev_virtio_net_deinit_vdev(struct dev_virtio_net_device *vndev);

/**
 * @brief Pass one Ethernet frame to the receive queue of the driver
 *
 * Never waits for a buffer: without an available receive buffer of the
 * driver the frame is dropped. The caller keeps the net_pkt.
 *
 * @param vndev	Pointer to the network virtio device
 * @param pkt	Ethernet frame without FCS, at most MTU plus 14 bytes
 *
 * @return 0 on success, -EMSGSIZE for a bad length, -ENOBUFS when no
 *	   usable buffer was available, -EIO when the device is stopped
 */
int dev_virtio_net_receive(struct dev_virtio_net_device *vndev, struct net_pkt *pkt);

/**
 * @brief Serve the transmit queue by polling only
 *
 * Sets VRING_USED_F_NO_NOTIFY on the transmit queue for good, so the
 * driver does not notify for either queue. The caller then has to serve
 * the transmit queue periodically. Call after dev_virtio_net_init_vdev().
 *
 * @param vndev	Pointer to the network virtio device
 */
void dev_virtio_net_set_polling(struct dev_virtio_net_device *vndev);

/**
 * @brief Whether a frame transmitted by the driver waits for a net_pkt
 *
 * The caller then has to serve the transmit queue again after
 * DEV_VIRTIO_NET_RETRY_MS: the driver is not asked to notify meanwhile.
 *
 * @param vndev	Pointer to the network virtio device
 */
bool dev_virtio_net_tx_pending(struct dev_virtio_net_device *vndev);

#if defined __cplusplus
}
#endif

#endif	/* _DEV_VIRTIO_NET_H_ */
