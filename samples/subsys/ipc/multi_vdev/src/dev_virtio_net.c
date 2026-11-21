/* SPDX-License-Identifier: Apache-2.0 */

/*
 * Virtio network device implementation, see dev_virtio_net.h
 */

#include <errno.h>
#include <string.h>

#include <metal/sys.h>
#include <metal/utilities.h>

#include <openamp/virtqueue.h>
#include <openamp/remoteproc_virtio.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_core.h>
#include <zephyr/sys/byteorder.h>

#include "dev_virtio_net.h"
#include "dev_virtio_common.h"

LOG_MODULE_REGISTER(multi_vdev_net, CONFIG_LOG_DEFAULT_LEVEL);

#define VNET_HDR_LEN	sizeof(struct virtio_net_hdr_v1)

/* Results of vnet_pop_chain() besides a chain (1) or an empty queue (0) */
#define VNET_BAD_CHAIN	(-EBADMSG)	/* chain taken, return it unused */
#define VNET_BAD_RING	(-EIO)		/* nothing can be returned */

struct vnet_seg {
	uint8_t *p;
	uint32_t len;
};

struct vnet_chain {
	uint16_t head;
	uint16_t nseg;
	size_t total;
	struct vnet_seg seg[DEV_VIRTIO_NET_MAX_SEGS];
};

/* Largest Ethernet frame without FCS the interface MTU allows */
static size_t vnet_frame_max(const struct dev_virtio_net_device *vndev)
{
	return net_if_get_mtu(vndev->iface) + VIRTIO_NET_ETH_HLEN;
}

/*
 * Take the next available chain of vq into ch. Every descriptor is read
 * once into a local copy; the address and length OpenAMP translated must
 * match that copy, and only the copy is used for the checks and the next
 * index. Returns 1 for a valid chain, 0 if the queue is empty,
 * VNET_BAD_CHAIN for a chain that has to be returned unused (ch->head is
 * valid), VNET_BAD_RING if the ring is malformed.
 */
static int vnet_pop_chain(struct dev_virtio_net_device *vndev, struct virtqueue *vq,
			  bool writable, struct vnet_chain *ch)
{
	uint16_t prev = vq->vq_available_idx;
	uint16_t avail, idx, steps;
	uint32_t len;
	void *buf;

	BUFFER_INVALIDATE(&vq->vq_ring.avail->idx, sizeof(vq->vq_ring.avail->idx));
	avail = vq->vq_ring.avail->idx;
	if (avail == prev) {
		return 0;
	}
	if ((uint16_t)(avail - prev) > vq->vq_nentries) {
		return VNET_BAD_RING;
	}

	ch->head = UINT16_MAX;
	ch->nseg = 0;
	ch->total = 0;
	buf = virtqueue_get_first_avail_buffer(vq, &ch->head, &len);
	if (ch->head >= vq->vq_nentries) {
		return VNET_BAD_RING;
	}

	idx = ch->head;
	for (steps = 0;; steps++) {
		struct vring_desc d;
		uint64_t off;

		if (steps >= vq->vq_nentries) {
			return VNET_BAD_CHAIN;
		}

		BUFFER_INVALIDATE(&vq->vq_ring.desc[idx], sizeof(d));
		memcpy(&d, &vq->vq_ring.desc[idx], sizeof(d));

		if ((d.flags & VRING_DESC_F_INDIRECT) || d.len != len) {
			return VNET_BAD_CHAIN;
		}
		if (d.len) {
			off = d.addr - vndev->pool_start;
			if (ch->nseg == DEV_VIRTIO_NET_MAX_SEGS ||
			    buf != (void *)(uintptr_t)d.addr ||
			    virtqueue_is_buffer_device_writable(vq, idx) != writable ||
			    d.addr < vndev->pool_start || off >= vndev->pool_size ||
			    d.len > vndev->pool_size - off) {
				return VNET_BAD_CHAIN;
			}
			ch->seg[ch->nseg].p = buf;
			ch->seg[ch->nseg].len = d.len;
			ch->nseg++;
			ch->total += d.len;
		}

		if (!(d.flags & VRING_DESC_F_NEXT)) {
			return 1;
		}
		if (d.next >= vq->vq_nentries) {
			return VNET_BAD_CHAIN;
		}
		idx = d.next;
		buf = virtqueue_get_buffer_addr(vq, idx);
		len = virtqueue_get_buffer_length(vq, idx);
	}
}

/*
 * Leave the chain just taken by vnet_pop_chain() in the ring. Taking a
 * chain only advances vq_available_idx, so stepping it back makes the
 * same chain the next one again.
 */
static void vnet_unpop_chain(struct virtqueue *vq)
{
	vq->vq_available_idx--;
}

/* Write len bytes into the chain, starting off bytes into it */
static void vnet_chain_write(const struct vnet_chain *ch, size_t off, const uint8_t *src,
			     size_t len)
{
	for (uint16_t s = 0; s < ch->nseg && len; s++) {
		const struct vnet_seg *sg = &ch->seg[s];
		size_t n;

		if (off >= sg->len) {
			off -= sg->len;
			continue;
		}
		n = MIN(sg->len - off, len);
		memcpy(sg->p + off, src, n);
		BUFFER_FLUSH(sg->p + off, n);
		src += n;
		len -= n;
		off = 0;
	}
}

/* Append len bytes of the chain, starting off bytes into it, to pkt */
static int vnet_chain_to_pkt(const struct vnet_chain *ch, size_t off, struct net_pkt *pkt,
			     size_t len)
{
	for (uint16_t s = 0; s < ch->nseg && len; s++) {
		const struct vnet_seg *sg = &ch->seg[s];
		size_t n;

		if (off >= sg->len) {
			off -= sg->len;
			continue;
		}
		n = MIN(sg->len - off, len);
		BUFFER_INVALIDATE(sg->p + off, n);
		if (net_pkt_write(pkt, sg->p + off, n)) {
			return -ENOBUFS;
		}
		len -= n;
		off = 0;
	}

	return 0;
}

static void vnet_stop(struct dev_virtio_net_device *vndev, const char *queue)
{
	if (!vndev->stopped) {
		LOG_ERR("%s queue malformed, device stopped until reinitialized", queue);
	}
	vndev->stopped = true;
}

/**
 * @internal
 *
 * @brief Transmit queue callback: frames transmitted by the driver.
 *
 * @param vq	Pointer to virtqueue on which frames are received
 */
static void dev_virtio_net_tx_callback(struct virtqueue *vq)
{
	struct virtio_device *vdev = vq->vq_dev;
	struct dev_virtio_net_device *vndev = vdev->priv;
	size_t frame_max = vnet_frame_max(vndev);
	bool consumed = false;
	struct vnet_chain ch;
	struct net_pkt *pkt;
	size_t len;
	int ret;

	vndev->tx_pending = false;
	if (vndev->stopped) {
		return;
	}

	/* No notifications from the driver while the queue is drained */
	virtqueue_disable_cb(vq);

	while (1) {
		ret = vnet_pop_chain(vndev, vq, false, &ch);
		if (ret == 0) {
			/*
			 * Empty: ask for notifications again, unless polling.
			 * virtqueue_enable_cb() returns 1 when the driver added
			 * a chain before it could see the change.
			 */
			if (vndev->polling || !virtqueue_enable_cb(vq)) {
				break;
			}
			virtqueue_disable_cb(vq);
			continue;
		}
		if (ret == VNET_BAD_RING) {
			vnet_stop(vndev, "transmit");
			break;
		}

		pkt = NULL;
		if (ret == VNET_BAD_CHAIN) {
			vndev->stats.bad_chains++;
		} else if (ch.total < VNET_HDR_LEN + VIRTIO_NET_ETH_HLEN) {
			vndev->stats.tx_short++;
		} else if (ch.total - VNET_HDR_LEN > frame_max) {
			vndev->stats.tx_long++;
		} else {
			len = ch.total - VNET_HDR_LEN;
			pkt = net_pkt_rx_alloc_with_buffer(vndev->iface, len, NET_AF_UNSPEC, 0,
							   K_NO_WAIT);
			if (!pkt) {
				/*
				 * Leave the frame in the ring with notifications
				 * off; the caller serves the queue again after
				 * DEV_VIRTIO_NET_RETRY_MS.
				 */
				vnet_unpop_chain(vq);
				vndev->tx_pending = true;
				vndev->stats.tx_waits++;
				break;
			}
			if (vnet_chain_to_pkt(&ch, VNET_HDR_LEN, pkt, len)) {
				net_pkt_unref(pkt);
				pkt = NULL;
				vndev->stats.tx_stack_drops++;
			} else {
				vndev->stats.tx_frames++;
				vndev->stats.tx_bytes += len;
			}
		}

		virtqueue_add_consumed_buffer(vq, ch.head, 0);
		consumed = true;

		if (pkt && net_recv_data(vndev->iface, pkt) < 0) {
			net_pkt_unref(pkt);
			vndev->stats.tx_stack_drops++;
		}
	}

	/* One notification for the whole batch */
	if (consumed && !vndev->stopped) {
		virtqueue_kick(vq);
	}
}

int dev_virtio_net_receive(struct dev_virtio_net_device *vndev, struct net_pkt *pkt)
{
	struct virtio_net_hdr_v1 hdr = {
		.num_buffers = sys_cpu_to_le16(1),
	};
	size_t len = net_pkt_get_len(pkt);
	struct vnet_chain ch;
	struct net_buf *frag;
	size_t off;
	int ret;

	if (len < VIRTIO_NET_ETH_HLEN || len > vnet_frame_max(vndev)) {
		return -EMSGSIZE;
	}

	if (vndev->stopped) {
		return -EIO;
	}

	ret = vnet_pop_chain(vndev, vndev->vq_rx, true, &ch);
	if (ret == 0) {
		vndev->stats.rx_no_buffer++;
		return -ENOBUFS;
	}
	if (ret == VNET_BAD_RING) {
		vnet_stop(vndev, "receive");
		return -EIO;
	}

	if (ret == VNET_BAD_CHAIN || ch.total < VNET_HDR_LEN + len) {
		/* Give the buffer back empty; the driver counts a length error */
		if (ret == VNET_BAD_CHAIN) {
			vndev->stats.bad_chains++;
		}
		vndev->stats.rx_bad_buffer++;
		virtqueue_add_consumed_buffer(vndev->vq_rx, ch.head, 0);
		virtqueue_kick(vndev->vq_rx);
		return -ENOBUFS;
	}

	/* Header, then the fragments of the frame, straight into the chain */
	vnet_chain_write(&ch, 0, (const uint8_t *)&hdr, VNET_HDR_LEN);
	off = VNET_HDR_LEN;
	for (frag = pkt->buffer; frag; frag = frag->frags) {
		vnet_chain_write(&ch, off, frag->data, frag->len);
		off += frag->len;
	}

	virtqueue_add_consumed_buffer(vndev->vq_rx, ch.head, VNET_HDR_LEN + len);
	virtqueue_kick(vndev->vq_rx);
	vndev->stats.rx_frames++;
	vndev->stats.rx_bytes += len;

	return 0;
}

bool dev_virtio_net_tx_pending(struct dev_virtio_net_device *vndev)
{
	return vndev->tx_pending;
}

int dev_virtio_net_init_vdev(struct dev_virtio_net_device *vndev,
			     struct virtio_device *vdev, struct net_if *iface,
			     uintptr_t pool_start, size_t pool_size,
			     struct metal_io_region *shm_io)
{
	const char *vq_names[VIRTIO_NET_VRINGS];
	vq_callback callbacks[VIRTIO_NET_VRINGS];
	struct dev_virtio_net_stats stats;
	int status;

	if (!vndev || !vdev || !iface || !shm_io || !pool_size) {
		return -EINVAL;
	}

	if (VIRTIO_ROLE_IS_DRIVER(vdev)) {
		return -ENOTSUP;
	}

	stats = vndev->stats;
	memset(vndev, 0, sizeof(*vndev));
	vndev->stats = stats;

	vndev->vdev = vdev;
	vdev->priv = vndev;
	vndev->iface = iface;
	vndev->pool_start = pool_start;
	vndev->pool_size = pool_size;

	/* Receive buffers are only taken when a frame is passed: no callback */
	vq_names[VIRTIO_NET_Q_RX] = "receiveq";
	callbacks[VIRTIO_NET_Q_RX] = NULL;
	vq_names[VIRTIO_NET_Q_TX] = "transmitq";
	callbacks[VIRTIO_NET_Q_TX] = dev_virtio_net_tx_callback;

	/* Create virtqueues for remote device */
	status = virtio_create_virtqueues(vdev, 0, VIRTIO_NET_VRINGS,
					  vq_names, callbacks, NULL);
	if (status != 0) {
		return status;
	}

	vndev->vq_rx = vdev->vrings_info[VIRTIO_NET_Q_RX].vq;
	vndev->vq_rx->shm_io = shm_io;
	vndev->vq_tx = vdev->vrings_info[VIRTIO_NET_Q_TX].vq;
	vndev->vq_tx->shm_io = shm_io;

	/* The device looks for receive buffers when it has a frame */
	virtqueue_disable_cb(vndev->vq_rx);

	return 0;
}

void dev_virtio_net_set_polling(struct dev_virtio_net_device *vndev)
{
	vndev->polling = true;
	virtqueue_disable_cb(vndev->vq_tx);
}

void dev_virtio_net_deinit_vdev(struct dev_virtio_net_device *vndev)
{
	if (vndev) {
		vndev->vq_rx = NULL;
		vndev->vq_tx = NULL;

		virtio_delete_virtqueues(vndev->vdev);
		vndev->vdev = NULL;
	}
}
