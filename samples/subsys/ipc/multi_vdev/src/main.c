/*
 * Copyright (c) 2026 Francesco Valla
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "zephyr/sys/util.h"
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/ipm.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/random/random.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>
#ifdef CONFIG_MULTI_VDEV_NET
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#endif
#ifdef CONFIG_MULTI_VDEV_RPMSGFS
#include <zephyr/fs/fs.h>
#include <zephyr/fs/rpmsgfs.h>
#endif

#include <metal/sys.h>
#include <metal/io.h>

#include <openamp/open_amp.h>
#include <openamp/remoteproc.h>
#include <openamp/remoteproc_virtio.h>
#include <openamp/virtio.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(multi_vdev);

#include "addr_translation.h"
#include "resource_table.h"

#include "dev_virtio_entropy.h"
#include "dev_virtio_gpio.h"
#include "dev_virtio_i2c.h"
#include "dev_virtio_spi.h"
#include "dev_virtio_can.h"
#include "dev_virtio_net.h"

#include "app_virtio_config.h"
#include "dev_virtio_common.h"

#define VIRTIO_RPMSG_VRINGS 2

#define VDEV_THREAD_PRIORITY 8

enum {
	SEM_RPMSG,
#ifdef CONFIG_MULTI_VDEV_ENTROPY
	SEM_ENTROPY,
#endif
#ifdef CONFIG_MULTI_VDEV_GPIO
	SEM_GPIO,
#endif
#ifdef CONFIG_MULTI_VDEV_I2C
	SEM_I2C,
#endif
#ifdef CONFIG_MULTI_VDEV_SPI
	SEM_SPI,
#endif
#ifdef CONFIG_MULTI_VDEV_CAN
	SEM_CAN,
#endif
#ifdef CONFIG_MULTI_VDEV_NET
	SEM_NET,
#endif
	NUM_SEMAPHORES
};

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
/*
 * Driver state as seen by a device thread. The driver writes status 0 on
 * a reset and zeroes the rings on every bind, without notifying the
 * device, so the thread polls the status on every wake-up.
 */
enum vdev_state {
	/* Rings may be stale: wait for a status without DRIVER_OK */
	VDEV_STATE_WAIT_RESET,
	/* Reset seen: wait for DRIVER_OK */
	VDEV_STATE_RESET,
	/* Virtqueues created and in use */
	VDEV_STATE_UP,
};

enum vdev_event {
	VDEV_EVENT_NONE,
	/* Create the virtqueues now, then call vdev_check_attached() */
	VDEV_EVENT_ATTACH,
	/* Stop using and delete the virtqueues, then call vdev_release_vqs() */
	VDEV_EVENT_DETACH,
};
#endif

struct app_data {
	// Resource table
	metal_phys_addr_t physmap_rsc_table;
	struct metal_io_region mr_rsc_table;

	// Shared memory
	metal_phys_addr_t physmap_shm;
	struct metal_io_region mr_shm;

	// Shared IPM
	const struct device *ipm_handle;

	// RPMSG vdev
	struct {
		struct virtio_device *vdev;
		struct rpmsg_virtio_device dev_ctx;
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);

		struct k_sem sem_client;
		struct k_thread thread_client;
		K_KERNEL_STACK_MEMBER(stack_client, 1024);
	} rpmsg;

#ifdef CONFIG_MULTI_VDEV_ENTROPY
	// Entropy vdev
	struct {
		struct virtio_device *vdev;
		struct dev_virtio_entropy_device dev_ctx;
#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
		enum vdev_state state;
#endif
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);
	} entropy;
#endif

#ifdef CONFIG_MULTI_VDEV_GPIO
	// GPIO vdev
	struct {
		struct virtio_device *vdev;
		struct dev_virtio_gpio_device dev_ctx;
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);

		struct gpio_callback irq_cb;
	} gpio;
#endif

#ifdef CONFIG_MULTI_VDEV_I2C
	// I2C vdev
	struct {
		struct virtio_device *vdev;
		struct dev_virtio_i2c_device dev_ctx;
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);
	} i2c;
#endif

#ifdef CONFIG_MULTI_VDEV_SPI
	// SPI vdev
	struct {
		struct virtio_device *vdev;
		struct dev_virtio_spi_device dev_ctx;
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);
	} spi;
#endif

#ifdef CONFIG_MULTI_VDEV_CAN
	// CAN vdev
	struct {
		struct virtio_device *vdev;
		struct dev_virtio_can_device dev_ctx;
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);
	} can;
#endif

#ifdef CONFIG_MULTI_VDEV_NET
	// Net vdev
	struct {
		struct virtio_device *vdev;
		struct dev_virtio_net_device dev_ctx;
		struct k_thread thread;
		K_KERNEL_STACK_MEMBER(stack, 4096);

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
		enum vdev_state state;
#endif
		struct net_if *iface;
		/* Serializes the send path with changes of the virtqueues */
		struct k_mutex lock;
		bool ready;
		uint8_t mac[NET_ETH_ADDR_LEN];
#ifdef CONFIG_NET_STATISTICS_ETHERNET
		uint32_t tx_not_ready;
		struct net_stats_eth stats;
#endif
	} net;
#endif

	struct k_sem sem[NUM_SEMAPHORES];

#ifdef CONFIG_MULTI_VDEV_SHELL
	/* Notifications not sent because the previous one was still unread */
	atomic_t notify_skipped;
#if defined(CONFIG_MULTI_VDEV_NET) && defined(CONFIG_MULTI_VDEV_DRIVER_RESET)
	/* Carrier transitions of the network device */
	atomic_t net_link_up;
	atomic_t net_link_down;
#endif
#endif
} static data_inst;

static int vdev_notify(void *priv, uint32_t id)
{
	struct app_data *data = priv;
	int ret;

	// On i.MX, the notify ID is sent in the upper 16 bits of the message,
	// so we need to shift it down to get the actual ID.
	if (IS_ENABLED(CONFIG_MBOX_NXP_IMX_MU))
		id >>= 16;

	ret = ipm_send(data->ipm_handle, -1, 0, &id, sizeof(id));

	/*
	 * With MBOX_NXP_IMX_MU_TX_NO_WAIT the previous word may still be
	 * unread. The driver reads it after the ring entries above were
	 * published and then checks every virtqueue, so it covers this
	 * notification as well.
	 */
	if (ret == -EBUSY) {
#ifdef CONFIG_MULTI_VDEV_SHELL
		atomic_inc(&data->notify_skipped);
#endif
		return 0;
	}

	return ret;
}

static int init_vrings(unsigned int vdev_idx, struct virtio_device *vdev,
		       unsigned int num_vrings, struct metal_io_region *shm)
{
	const struct fw_rsc_vdev_vring *rsc_vring;
	unsigned int v;
	int ret;

	for (v = 0; v < num_vrings; v++) {
		rsc_vring = resource_table_get_vring(vdev_idx, v);
		if (!rsc_vring)
			return -ENODEV;

		/* da and notifyid were written by the remote */
		BUFFER_INVALIDATE((void *)rsc_vring, sizeof(*rsc_vring));

		LOG_DBG("vdev%uvring%u is at %08X with notify %u", vdev_idx, v,
			(unsigned int)rsc_vring->da, rsc_vring->notifyid);

#ifdef CONFIG_MULTI_VDEV_VRING_RANGE_CHECK
		uintptr_t start = (uintptr_t)rsc_vring->da;
		uintptr_t end = start + vring_size(rsc_vring->num, rsc_vring->align);

		/* The whole vring must lie in the shared memory region */
		if (start < (uintptr_t)shm->virt || end <= start ||
		    end > (uintptr_t)shm->virt + shm->size) {
			LOG_ERR("vdev%uvring%u at %08X is outside the shared memory",
				vdev_idx, v, (unsigned int)rsc_vring->da);
			return -EINVAL;
		}
#endif

		ret = rproc_virtio_init_vring(vdev, v, rsc_vring->notifyid,
					      (void *)rsc_vring->da, shm,
					      rsc_vring->num, rsc_vring->align);
		if (ret)
			return ret;
	}

	return 0;
}

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
/*******************************************************************************
 ******************************** DRIVER RESET *********************************
 ******************************************************************************/
#define VDEV_POLL_TIMEOUT(ms)	((ms) ? K_MSEC(ms) : K_FOREVER)

#if defined(CONFIG_MULTI_VDEV_NET_NO_NOTIFY)
BUILD_ASSERT(CONFIG_MULTI_VDEV_NET_POLL_PERIOD_MS > 0,
	     "Polling mode needs MULTI_VDEV_NET_POLL_PERIOD_MS");
#endif

/*
 * Only the device writes the used index of a ring. For a device module
 * that returns every chain it takes before the call that took it returns,
 * such as the entropy and network modules, the used index then equals the
 * number of chains taken (vq_available_idx), unless the driver zeroed the
 * ring, for example during a rebind whose short status 0 phase was not
 * seen. Not valid for modules that keep chains between calls, such as the
 * GPIO event queue. Called from the thread that serves the device, with
 * the lock that keeps other users of its queues out, if there are any.
 */
static bool vdev_rings_reinitialized(struct virtio_device *vdev)
{
	unsigned int i;

	for (i = 0; i < vdev->vrings_num; i++) {
		struct virtqueue *vq = vdev->vrings_info[i].vq;

		if (!vq) {
			continue;
		}
		BUFFER_INVALIDATE(&vq->vq_ring.used->idx, sizeof(vq->vq_ring.used->idx));
		if (vq->vq_ring.used->idx != vq->vq_available_idx) {
			return true;
		}
	}

	return false;
}

/* Poll the status of vdev and return what the caller has to do */
static enum vdev_event vdev_poll(struct virtio_device *vdev, enum vdev_state *state)
{
	uint8_t status = 0;
	bool driver_ok;

	(void)virtio_get_status(vdev, &status);
	driver_ok = (status & VIRTIO_CONFIG_STATUS_DRIVER_OK) &&
		    !(status & VIRTIO_CONFIG_STATUS_FAILED);

	switch (*state) {
	case VDEV_STATE_WAIT_RESET:
		if (!driver_ok) {
			*state = VDEV_STATE_RESET;
		}
		break;
	case VDEV_STATE_RESET:
		if (driver_ok) {
			return VDEV_EVENT_ATTACH;
		}
		break;
	case VDEV_STATE_UP:
		if (!driver_ok) {
			*state = VDEV_STATE_RESET;
			return VDEV_EVENT_DETACH;
		}
		if (vdev_rings_reinitialized(vdev)) {
			LOG_WRN("vdev %u: rings reinitialized by the driver",
				vdev->notifyid);
			*state = VDEV_STATE_RESET;
			return VDEV_EVENT_DETACH;
		}
		break;
	}

	return VDEV_EVENT_NONE;
}

/*
 * Read the vring addresses again from the resource table (the driver may
 * move them on every bind) and drop stale cache lines of the zeroed rings.
 */
static int vdev_init_vrings(unsigned int vdev_idx, struct virtio_device *vdev,
			    unsigned int num_vrings, struct metal_io_region *shm)
{
	unsigned int v;
	int ret;

	ret = init_vrings(vdev_idx, vdev, num_vrings, shm);
	if (ret) {
		return ret;
	}

	for (v = 0; v < num_vrings; v++) {
		struct vring_alloc_info *info = &vdev->vrings_info[v].info;

		BUFFER_INVALIDATE(info->vaddr, vring_size(info->num_descs, info->align));
	}

	return 0;
}

/*
 * After VDEV_EVENT_ATTACH and creating the virtqueues: accept them only on
 * freshly zeroed rings. Rings with history mean that the device restarted
 * while the driver kept running, so wait for the next driver reset.
 */
static bool vdev_check_attached(struct virtio_device *vdev, enum vdev_state *state)
{
	unsigned int i;

	for (i = 0; i < vdev->vrings_num; i++) {
		struct virtqueue *vq = vdev->vrings_info[i].vq;

		BUFFER_INVALIDATE(&vq->vq_ring.used->idx, sizeof(vq->vq_ring.used->idx));
		if (vq->vq_ring.used->idx != 0) {
			LOG_WRN("vdev %u: stale rings, waiting for a driver reset",
				vdev->notifyid);
			*state = VDEV_STATE_WAIT_RESET;
			return false;
		}
	}

	*state = VDEV_STATE_UP;

	return true;
}

/*
 * virtio_delete_virtqueues() frees the virtqueues but keeps the pointers,
 * and virtio_create_virtqueues() refuses to create a virtqueue over a
 * non-NULL pointer.
 */
static void vdev_release_vqs(struct virtio_device *vdev)
{
	unsigned int i;

	for (i = 0; i < vdev->vrings_num; i++) {
		vdev->vrings_info[i].vq = NULL;
	}
}

#endif /* CONFIG_MULTI_VDEV_DRIVER_RESET */

/*******************************************************************************
 ************************************ RPMSG ************************************
 ******************************************************************************/
static char rx_sc_msg[20];  /* should receive "Hello world!" */
static struct {
	void *data;
	size_t len;
} sc_msg = {
	.data = rx_sc_msg,
	.len = 0,
};

static int rpmsg_recv_cs_callback(struct rpmsg_endpoint *ept, void *data,
				  size_t len, uint32_t src, void *priv)
{
	struct k_sem *sem = priv;

	len = MIN(len, sizeof(rx_sc_msg));
	memcpy(sc_msg.data, data, len);
	sc_msg.len = len;
	k_sem_give(sem);

	return RPMSG_SUCCESS;
}

void app_rpmsg_client_sample(void *arg1, void *arg2, void *arg3)
{
	struct rpmsg_device *rpdev = arg1;
	struct k_sem *sem = arg2;
	ARG_UNUSED(arg3);

	struct rpmsg_endpoint sc_ept;
	unsigned int msg_cnt = 0;
	int ret = 0;

	memset(&sc_ept, 0, sizeof(sc_ept));

	sc_ept.priv = (void *)sem;

	ret = rpmsg_create_ept(&sc_ept, rpdev, "rpmsg-client-sample",
			       RPMSG_ADDR_ANY, RPMSG_ADDR_ANY,
			       rpmsg_recv_cs_callback, NULL);
	if (ret) {
		LOG_ERR("[RPMSG] Could not create rpmsg-client-sample endpoint: %d", ret);
		return;
	}

	LOG_INF("[RPMSG] Linux sample client responder started");

	while (CONFIG_MULTI_VDEV_RPMSG_CLIENT_MSG_COUNT == 0 ||
	       msg_cnt < CONFIG_MULTI_VDEV_RPMSG_CLIENT_MSG_COUNT) {
		k_sem_take(sem, K_FOREVER);
		msg_cnt++;
		LOG_DBG("[RPMSG] rpmsg-client-sample: incoming msg %d: %.*s",
			msg_cnt, sc_msg.len, (char *)sc_msg.data);
		rpmsg_send(&sc_ept, sc_msg.data, sc_msg.len);
	}
	rpmsg_destroy_ept(&sc_ept);

	LOG_INF("[RPMSG] Linux sample client responder ended");
}

#ifdef CONFIG_MULTI_VDEV_RPMSGFS
/* Given when rpmsg is ready, and again when it stopped after a driver reset */
static K_SEM_DEFINE(rpmsgfs_sem, 0, 2);

static struct fs_mount_t rpmsgfs_mnt = {
	.type = FS_RPMSGFS,
	.mnt_point = "/rpmsgfs",
	.fs_data = "/tmp",
};

/*
 * fs_mount() returns once the server has sent its first message on the
 * announced channel, and holds the file system lock until then. After a
 * driver reset the replies would never arrive and new requests could land
 * in the rings of the next driver instance, so the mount is removed and
 * later file operations fail with -ENOENT. A request already waiting for
 * its reply at that moment keeps waiting.
 */
static void rpmsgfs_run(void)
{
	int ret;

	k_sem_take(&rpmsgfs_sem, K_FOREVER);
	LOG_INF("[RPMSGFS] Wait for the rpmsgfs server...");
	ret = fs_mount(&rpmsgfs_mnt);
	if (ret) {
		LOG_ERR("[RPMSGFS] Failed to mount %s: %d", rpmsgfs_mnt.mnt_point, ret);
		return;
	}
	LOG_INF("[RPMSGFS] %s mounted", rpmsgfs_mnt.mnt_point);

	k_sem_take(&rpmsgfs_sem, K_FOREVER);
	ret = fs_unmount(&rpmsgfs_mnt);
	LOG_ERR("[RPMSGFS] rpmsg stopped, unmount %s: %d", rpmsgfs_mnt.mnt_point, ret);
}
#endif

static void rpmsg_reset_callback(struct virtio_device *vdev)
{
	LOG_INF("[RPMSG] reset callback");
}

static void rpmsg_ns_cb(struct rpmsg_device *rdev, const char *name,
			uint32_t src)
{
	ARG_UNUSED(rdev);
	ARG_UNUSED(src);

	LOG_ERR("[RPMSG] unexpected ns service receive for name %s", name);
}

static int init_rpmsg(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_RPMSG);
	if (!rsc_vdev) {
		LOG_ERR("[RPMSG] Failed to find vdev");
		return -1;
	}

	data->rpmsg.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						    rsc_vdev->notifyid,
						    (void *)rsc_vdev,
						    &data->mr_rsc_table,
						    (void *)data,
						    vdev_notify,
						    rpmsg_reset_callback);
	if (!data->rpmsg.vdev) {
		LOG_ERR("[RPMSG] Failed to create vdev");
		return -1;
	}

	LOG_INF("[RPMSG] Wait for remote driver to be ready...");
	rproc_virtio_wait_remote_ready(data->rpmsg.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_RPMSG, data->rpmsg.vdev,
			  VIRTIO_RPMSG_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[RPMSG] Failed to init vrings: %d", ret);
		return ret;
	}

	ret = rpmsg_init_vdev(&data->rpmsg.dev_ctx, data->rpmsg.vdev,
			      rpmsg_ns_cb, &data->mr_shm, NULL);
	if (ret) {
		LOG_ERR("[RPMSG] Failed to init vdev: %d", ret);
		return ret;
	}

	LOG_INF("[RPMSG] vdev ready");

	return 0;
}

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
/*
 * Whether the driver reset the rpmsg device: DRIVER_OK is gone, or the
 * receive ring was zeroed. Chains of the receive queue are taken and
 * returned by this thread only, in rproc_virtio_notified(), so between two
 * calls its used index equals the number of chains taken unless the driver
 * re-initialised the ring. The transmit queue is also used by senders in
 * other threads and is not checked.
 *
 * rpmsg is not restarted: that needs rpmsg_deinit_vdev(), which destroys
 * the endpoints other threads hold, and new endpoints and name service
 * announcements. Stopping keeps the device from writing into the rings of
 * the new driver instance.
 */
static bool rpmsg_driver_gone(struct app_data *data)
{
	struct virtqueue *vq = data->rpmsg.dev_ctx.rvq;
	uint8_t status = 0;

	(void)virtio_get_status(data->rpmsg.vdev, &status);
	if (!(status & VIRTIO_CONFIG_STATUS_DRIVER_OK) ||
	    (status & VIRTIO_CONFIG_STATUS_FAILED)) {
		return true;
	}

	BUFFER_INVALIDATE(&vq->vq_ring.used->idx, sizeof(vq->vq_ring.used->idx));

	return vq->vq_ring.used->idx != vq->vq_available_idx;
}
#endif

static void rpmsg_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;

	struct rpmsg_device *rpdev;
	k_tid_t tid;
	int ret;

	ARG_UNUSED(p3);

	ret = init_rpmsg(data);
	if (ret)
		return;

	rpdev = rpmsg_virtio_get_rpmsg_device(&data->rpmsg.dev_ctx);
	if (!rpdev) {
		LOG_ERR("[RPMSG] Failed to get rpmsg device");
		return;
	}

	// Init client
	ret = k_sem_init(&data->rpmsg.sem_client, 0, 1);
	if (ret) {
		LOG_ERR("[RPMSG] Failed to init client semaphore: %d", ret);
		return;
	}

	tid = k_thread_create(&data->rpmsg.thread_client,
			      data->rpmsg.stack_client,
			      K_THREAD_STACK_SIZEOF(data->rpmsg.stack_client),
			      app_rpmsg_client_sample,
			      (void *)rpdev, (void *)&data->rpmsg.sem_client, NULL,
			      VDEV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "rpmsg-client");

#ifdef CONFIG_MULTI_VDEV_RPMSGFS
	rpmsgfs_init_rpmsg(rpdev);
	k_sem_give(&rpmsgfs_sem);
#endif

	for (;;) {
#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
		/* The driver does not notify status changes: poll the status */
		k_sem_take(sem, VDEV_POLL_TIMEOUT(CONFIG_MULTI_VDEV_POLL_PERIOD_MS));

		if (rpmsg_driver_gone(data)) {
			LOG_ERR("[RPMSG] driver reset, rpmsg stopped until restart");
#ifdef CONFIG_MULTI_VDEV_RPMSGFS
			k_sem_give(&rpmsgfs_sem);
#endif
			break;
		}
#else
		k_sem_take(sem, K_FOREVER);
#endif
		rproc_virtio_notified(data->rpmsg.vdev, RSC_NOTIFY_ID_ANY);
	}
}

#ifdef CONFIG_MULTI_VDEV_ENTROPY
/*******************************************************************************
 ********************************* ENTROPY *************************************
 ******************************************************************************/
static void entropy_reset_callback(struct virtio_device *vdev)
{
	LOG_INF("[ENTROPY] reset callback");
}

static void entropy_vedev_callback(uint8_t *data, uint32_t *len)
{
	LOG_DBG("[ENTROPY] fill buffer");

	sys_rand_get((void *)data, *len);
}

static int init_entropy(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_ENTROPY);
	if (!rsc_vdev) {
		LOG_ERR("[ENTROPY] Failed to find vdev");
		return -1;
	}

	data->entropy.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						      rsc_vdev->notifyid,
						      (void *)rsc_vdev,
						      &data->mr_rsc_table,
						      (void *)data,
						      vdev_notify,
						      entropy_reset_callback);
	if (!data->entropy.vdev) {
		LOG_ERR("[ENTROPY] Failed to create vdev");
		return -1;
	}

	LOG_INF("[ENTROPY] Wait for remote driver to be ready...");
#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
	/* The thread attaches when it sees DRIVER_OK */
	data->entropy.state = VDEV_STATE_RESET;
	ARG_UNUSED(ret);
	return 0;
#else
	rproc_virtio_wait_remote_ready(data->entropy.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_ENTROPY, data->entropy.vdev,
			  VIRTIO_ENTROPY_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[ENTROPY] Failed to init vrings: %d", ret);
		return ret;
	}

	ret = dev_virtio_entropy_init_vdev(&data->entropy.dev_ctx,
					   data->entropy.vdev,
					   entropy_vedev_callback,
					   &data->mr_shm);
	if (ret) {
		LOG_ERR("[ENTROPY] Failed to init vdev");
		return ret;
	}

	LOG_INF("[ENTROPY] vdev ready");

	return 0;
#endif
}

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
static void entropy_attach(struct app_data *data)
{
	int ret;

	ret = vdev_init_vrings(RSC_TABLE_VDEV_ENTROPY, data->entropy.vdev,
			       VIRTIO_ENTROPY_VRINGS, &data->mr_shm);
	if (ret == 0) {
		ret = dev_virtio_entropy_init_vdev(&data->entropy.dev_ctx,
						   data->entropy.vdev,
						   entropy_vedev_callback,
						   &data->mr_shm);
	}
	if (ret) {
		LOG_ERR("[ENTROPY] Failed to init vdev: %d", ret);
		vdev_release_vqs(data->entropy.vdev);
		data->entropy.state = VDEV_STATE_WAIT_RESET;
		return;
	}

	if (!vdev_check_attached(data->entropy.vdev, &data->entropy.state)) {
		dev_virtio_entropy_deinit_vdev(&data->entropy.dev_ctx);
		vdev_release_vqs(data->entropy.vdev);
		return;
	}

	LOG_INF("[ENTROPY] vdev ready");
}

static void entropy_detach(struct app_data *data)
{
	dev_virtio_entropy_deinit_vdev(&data->entropy.dev_ctx);
	vdev_release_vqs(data->entropy.vdev);

	LOG_INF("[ENTROPY] driver reset, vdev stopped");
}
#endif

static void entropy_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;
	int ret;

	ARG_UNUSED(p3);

	ret = init_entropy(data);
	if (ret)
		return;

	for (;;) {
#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
		/* The driver does not notify status changes: poll the status */
		k_sem_take(sem, VDEV_POLL_TIMEOUT(CONFIG_MULTI_VDEV_POLL_PERIOD_MS));

		switch (vdev_poll(data->entropy.vdev, &data->entropy.state)) {
		case VDEV_EVENT_ATTACH:
			entropy_attach(data);
			break;
		case VDEV_EVENT_DETACH:
			entropy_detach(data);
			break;
		default:
			break;
		}

		if (data->entropy.state != VDEV_STATE_UP) {
			continue;
		}
#else
		k_sem_take(sem, K_FOREVER);
#endif
		rproc_virtio_notified(data->entropy.vdev, RSC_NOTIFY_ID_ANY);
	}
}

#endif /* CONFIG_MULTI_VDEV_ENTROPY */

#ifdef CONFIG_MULTI_VDEV_GPIO
/*******************************************************************************
 ************************************* GPIO ************************************
 ******************************************************************************/
static void gpio_reset_callback(struct virtio_device *vdev)
{
	LOG_INF("[GPIO] reset callback");
}

static int gpio_get_names(uint8_t *data, size_t len)
{
	if (len != v_gpio_names_len)
		return -1;

	memcpy(data, v_gpio_names, v_gpio_names_len);
	
	return 0;
}

static const struct device *gpio_controller = DEVICE_DT_GET(DT_CHOSEN(gpio_controller));

static struct {
	dev_virtio_gpio_direction_t dir;
	gpio_flags_t flags;

	void *irq_ctx;
	unsigned int irq_ctx2;
} gpio_conf[V_GPIO_NUM];

static atomic_t gpio_irq_pending_mask = ATOMIC_INIT(0);

static bool is_function_pin(unsigned int gpio)
{
	switch (gpio) {
	// I2C pins
	case 2:
	case 3:
		return true;

	// SPI pins
	case 7:
	case 9:
	case 10:
	case 11:
	case 25:
		return true;

	default:
		return false;
	}
}

static int gpio_get_direction(unsigned int gpio, dev_virtio_gpio_direction_t *dir)
{
	if (gpio >= V_GPIO_NUM)
		return -1;

	if (is_function_pin(gpio)) {
		*dir = DEV_VIRTIO_GPIO_DIRECTION_NONE;
	} else {
		*dir = gpio_conf[gpio].dir;
	}

	return 0;
}

static int gpio_set_direction(unsigned int gpio, dev_virtio_gpio_direction_t dir)
{
	if (gpio >= V_GPIO_NUM || is_function_pin(gpio))
		return -1;

	gpio_conf[gpio].dir = dir;

	switch (dir) {
	case DEV_VIRTIO_GPIO_DIRECTION_IN:
		LOG_INF("[GPIO] Configure GPIO %u as INPUT", gpio);
		return gpio_pin_configure(gpio_controller, gpio, GPIO_INPUT);

	case DEV_VIRTIO_GPIO_DIRECTION_OUT:
		LOG_INF("[GPIO] Configure GPIO %u as OUTPUT", gpio);
		return gpio_pin_configure(gpio_controller, gpio, GPIO_OUTPUT);

	default:
		return 0;
	}
}

static int gpio_get_value(unsigned int gpio, unsigned int *value)
{
	int ret;

	if (gpio >= V_GPIO_NUM || is_function_pin(gpio))
		return -1;

	ret = gpio_pin_get(gpio_controller, gpio);
	if (ret < 0)
		return -1;

	*value = (ret == 0) ? 0 : 1;

	return 0;
}

static int gpio_set_value(unsigned int gpio, unsigned int value)
{
	if (gpio >= V_GPIO_NUM || is_function_pin(gpio))
		return -1;

	gpio_conf[gpio].dir = DEV_VIRTIO_GPIO_DIRECTION_OUT;

	return gpio_pin_configure(gpio_controller, gpio,
				  value ? GPIO_OUTPUT_ACTIVE : GPIO_OUTPUT_INACTIVE);
}

static int gpio_set_irq_type(unsigned int gpio, dev_virtio_irq_type_t type)
{
	if (gpio >= V_GPIO_NUM || is_function_pin(gpio))
		return -1;

	LOG_INF("[GPIO] Set IRQ %u type %u", gpio, type);

	switch (type) {
	case DEV_VIRTIO_GPIO_IRQ_TYPE_NONE:
		gpio_conf[gpio].flags = GPIO_INT_DISABLE;
		break;
	case DEV_VIRTIO_GPIO_IRQ_TYPE_EDGE_RISING:
		gpio_conf[gpio].flags = GPIO_INT_EDGE_RISING;
		break;
	case DEV_VIRTIO_GPIO_IRQ_TYPE_EDGE_FALLING:
		gpio_conf[gpio].flags = GPIO_INT_EDGE_FALLING;
		break;
	case DEV_VIRTIO_GPIO_IRQ_TYPE_EDGE_BOTH:
		gpio_conf[gpio].flags = GPIO_INT_EDGE_BOTH;
		break;
	case DEV_VIRTIO_GPIO_IRQ_TYPE_LEVEL_HIGH:
		gpio_conf[gpio].flags = GPIO_INT_LEVEL_HIGH;
		break;
	case DEV_VIRTIO_GPIO_IRQ_TYPE_LEVEL_LOW:
		gpio_conf[gpio].flags = GPIO_INT_LEVEL_LOW;
		break;
	default:
		return -1;
	}

	return 0;
}

static int gpio_unmask_irq(unsigned int gpio, void *ctx, unsigned int ctx2)
{
	if (gpio >= V_GPIO_NUM || is_function_pin(gpio))
		return -1;

	gpio_conf[gpio].irq_ctx = ctx;
	gpio_conf[gpio].irq_ctx2 = ctx2;

	LOG_DBG("[GPIO] Unmask IRQ %u (flags:%Xh)", gpio, gpio_conf[gpio].flags);

	return gpio_pin_interrupt_configure(gpio_controller, gpio,
					    gpio_conf[gpio].flags);
}

static const dev_virtio_gpio_cb_set gpio_callbacks = {
	.get_names = gpio_get_names,
	.get_direction = gpio_get_direction,
	.set_direction = gpio_set_direction,
	.get_value = gpio_get_value,
	.set_value = gpio_set_value,
	.set_irq_type = gpio_set_irq_type,
	.unmask_irq = gpio_unmask_irq,
};

static void gpio_interrupt_callback(const struct device *dev,
				    struct gpio_callback *gpio_cb,
				    uint32_t pins)
{
	struct app_data *data = CONTAINER_OF(gpio_cb, struct app_data, gpio.irq_cb);
	unsigned int gpio;

	LOG_INF("[GPIO] Interrupt received for pins: 0x%X", pins);

	// Mask interrupts, will be re-enabled by gpio_unmask_irq
	for (gpio = 0; gpio < V_GPIO_NUM; gpio++) {
		if (pins & BIT(gpio)) {
			gpio_pin_interrupt_configure(gpio_controller, gpio,
						     GPIO_INT_MODE_DISABLED);
		}
	}

	atomic_or(&gpio_irq_pending_mask, (atomic_val_t)pins);
	k_sem_give(&data->sem[SEM_GPIO]);
}

static void gpio_process_irqs(struct dev_virtio_gpio_device *vgdev)
{
	uint32_t irq_pending_mask = atomic_clear(&gpio_irq_pending_mask);
	unsigned int gpio;

	for (gpio = 0; gpio < V_GPIO_NUM; gpio++) {
		if (irq_pending_mask & BIT(gpio)) {
			LOG_DBG("[GPIO] Send IRQ for GPIO %u", gpio);
			dev_virtio_send_irq(vgdev, gpio,
					    gpio_conf[gpio].irq_ctx,
					    gpio_conf[gpio].irq_ctx2);
		}
	}
}

static int init_gpio(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_GPIO);
	if (!rsc_vdev) {
		LOG_ERR("[GPIO] Failed to find vdev");
		return -1;
	}

	data->gpio.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						   rsc_vdev->notifyid,
						   (void *)rsc_vdev,
						   &data->mr_rsc_table,
						   (void *)data,
						   vdev_notify,
						   gpio_reset_callback);
	if (!data->gpio.vdev) {
		LOG_ERR("[GPIO] Failed to create vdev");
		return -1;
	}

	LOG_INF("[GPIO] Wait for remote driver to be ready...");
	rproc_virtio_wait_remote_ready(data->gpio.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_GPIO, data->gpio.vdev,
			  VIRTIO_GPIO_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[GPIO] Failed to init vrings: %d", ret);
		return ret;
	}

	ret = dev_virtio_gpio_init_vdev(&data->gpio.dev_ctx, data->gpio.vdev,
					&gpio_callbacks, &data->mr_shm);
	if (ret) {
		LOG_ERR("[GPIO] Failed to init vdev: %d", ret);
		return ret;
	}

	LOG_INF("[GPIO] vdev ready");

	return 0;
}

static void gpio_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;
	int ret;

	ARG_UNUSED(p3);

	gpio_init_callback(&data->gpio.irq_cb, gpio_interrupt_callback,
			   BIT_MASK(V_GPIO_NUM));
	ret = gpio_add_callback(gpio_controller, &data->gpio.irq_cb);
	if (ret) {
		LOG_ERR("[GPIO] Could not set gpio callback.");
	}

	ret = init_gpio(data);
	if (ret)
		return;

	for (;;) {
		k_sem_take(sem, K_FOREVER);

		gpio_process_irqs(&data->gpio.dev_ctx);

		rproc_virtio_notified(data->gpio.vdev, RSC_NOTIFY_ID_ANY);
	}
}

#endif /* CONFIG_MULTI_VDEV_GPIO */

#ifdef CONFIG_MULTI_VDEV_I2C
/*******************************************************************************
 ************************************* I2C *************************************
 ******************************************************************************/
static void i2c_reset_callback(struct virtio_device *vdev)
{
	LOG_INF("[I2C] reset callback");
}

static const struct device *i2c_controller = DEVICE_DT_GET_OR_NULL(DT_CHOSEN(i2c_controller));

static int i2c_read_cb(uint16_t addr, uint8_t *data, size_t len)
{
	struct i2c_msg msg;

	if (!i2c_controller)
		return -1;

	msg.buf = data;
	msg.len = len;
	msg.flags = I2C_MSG_READ | I2C_MSG_STOP;

	return i2c_transfer(i2c_controller, &msg, 1, addr);
}

static int i2c_write_cb(uint16_t addr, const uint8_t *data, size_t len)
{
	struct i2c_msg msg;

	if (!i2c_controller)
		return -1;

	msg.buf = (uint8_t *)data;
	msg.len = len;
	msg.flags = I2C_MSG_WRITE | I2C_MSG_STOP;

	return i2c_transfer(i2c_controller, &msg, 1, addr);
}

static const dev_virtio_i2c_cb_set i2c_callbacks = {
	.read = i2c_read_cb,
	.write = i2c_write_cb,
};

static int init_i2c(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_I2C);
	if (!rsc_vdev) {
		LOG_ERR("[I2C] Failed to find vdev");
		return -1;
	}

	data->i2c.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						  rsc_vdev->notifyid,
						  (void *)rsc_vdev,
						  &data->mr_rsc_table,
						  (void *)data,
						  vdev_notify,
						  i2c_reset_callback);
	if (!data->i2c.vdev) {
		LOG_ERR("[I2C] Failed to create vdev");
		return -1;
	}

	LOG_INF("[I2C] Wait for remote driver to be ready...");
	rproc_virtio_wait_remote_ready(data->i2c.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_I2C, data->i2c.vdev,
			  VIRTIO_I2C_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[I2C] Failed to init vrings: %d", ret);
		return ret;
	}

	ret = dev_virtio_i2c_init_vdev(&data->i2c.dev_ctx, data->i2c.vdev,
				       &i2c_callbacks, &data->mr_shm);
	if (ret) {
		LOG_ERR("[I2C] Failed to init vdev: %d", ret);
		return ret;
	}

	LOG_INF("[I2C] vdev ready");

	return 0;
}

static void i2c_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;
	int ret;

	ARG_UNUSED(p3);

	if (i2c_controller) {
		ret = i2c_configure(i2c_controller,
				    I2C_MODE_CONTROLLER | I2C_SPEED_SET(I2C_SPEED_STANDARD));
		if (ret) {
			LOG_ERR("[I2C] Failed to init controller");
			i2c_controller = NULL;
		}
	} else {
		LOG_WRN("[I2C] No controller found!");
	}

	ret = init_i2c(data);
	if (ret)
		return;

	for (;;) {
		k_sem_take(sem, K_FOREVER);
		rproc_virtio_notified(data->i2c.vdev, RSC_NOTIFY_ID_ANY);
	}
}

#endif /* CONFIG_MULTI_VDEV_I2C */

#ifdef CONFIG_MULTI_VDEV_SPI
/*******************************************************************************
 ************************************* SPI *************************************
 ******************************************************************************/
static const struct device *spi_controller = DEVICE_DT_GET_OR_NULL(DT_CHOSEN(spi_controller));

static const struct gpio_dt_spec spi_cd_gpios[] = {
	GPIO_DT_SPEC_GET_BY_IDX(DT_CHOSEN(spi_controller), cs_gpios, 0),
	GPIO_DT_SPEC_GET_BY_IDX(DT_CHOSEN(spi_controller), cs_gpios, 1),
};

static int spi_transceive_cb(const struct dev_virtio_spi_xcv_config *xcv_config,
			     const uint8_t *tx_buf, uint8_t *rx_buf, size_t len)
{
	static struct spi_config config_buf[2] = { 0 };
	static unsigned int config_sel = 0;

	struct spi_buf txb = { .buf = (uint8_t *)tx_buf, .len = len };
	struct spi_buf rxb = { .buf = rx_buf, .len = len };

	struct spi_buf_set tx_set = { .buffers = &txb, .count = 1 };
	struct spi_buf_set rx_set = { .buffers = &rxb, .count = 1 };

	struct spi_config *config;

	int ret;

	if (!spi_controller) {
		LOG_ERR("[SPI] Controller not available");
		return -1;
	}

	if (xcv_config->chip_select_id >= ARRAY_SIZE(spi_cd_gpios)) {
		LOG_ERR("[SPI] Invalid CS id %u", xcv_config->chip_select_id);
		return -1;
	}

	/*
	 * The SPI configuration parameters may vary between invocations, so we
	 * shall force the SPI subsystem to reload it every time by alternating
	 * between two config buffers, since the aforementioned subsystem uses
	 * the configuration address (and not its content) to decide if the SPI
	 * hardware needs to be re-configured.
	 * This is not a bug but a Zephyr architectural choice.
	 */
	config = &config_buf[config_sel];
	config_sel ^= 1;

	config->frequency = xcv_config->frequency;
	config->operation = SPI_OP_MODE_CONTROLLER |
			    SPI_WORD_SET(xcv_config->bits_per_word);

	if (xcv_config->cpol)
		config->operation |= SPI_MODE_CPOL;

	if (xcv_config->cpha)
		config->operation |= SPI_MODE_CPHA;

	if (xcv_config->loopback)
		config->operation |= SPI_MODE_LOOP;

	if (xcv_config->lsb_first)
		config->operation |= SPI_TRANSFER_LSB;

	if (xcv_config->cs_active_high)
		config->operation |= SPI_CS_ACTIVE_HIGH;

	if (!xcv_config->cs_change)
		config->operation |= SPI_HOLD_ON_CS;

	if (xcv_config->tx_nbits != xcv_config->rx_nbits) {
		LOG_ERR("[SPI] TX (%u) and RX (%u) bits differ",
			xcv_config->tx_nbits, xcv_config->rx_nbits);
		return -1;
	}

	switch (xcv_config->tx_nbits) {
		case 1:
			config->operation |= SPI_LINES_SINGLE;
			break;

		case 2:
			config->operation |= SPI_LINES_DUAL;
			break;

		case 4:
			config->operation |= SPI_LINES_QUAD;
			break;

		case 8:
			config->operation |= SPI_LINES_OCTAL;
			break;

		default:
			LOG_ERR("[SPI] Unsupported transfer bits (%u)",
				xcv_config->tx_nbits);
			return -1;
	}

	config->peripheral = xcv_config->chip_select_id;
	config->word_delay = xcv_config->word_delay_ns;
	config->cs.gpio = spi_cd_gpios[xcv_config->chip_select_id];
	config->cs.cs_is_gpio = true;
	config->cs.delay = 1000;

	ret = spi_transceive(spi_controller, config,
			     tx_buf ? &tx_set : NULL,
			     rx_buf ? &rx_set : NULL);

	if (ret != 0)
		LOG_ERR("[SPI] Transceive failed %u -> %d", len, ret);

	return ret;
}

static const dev_virtio_spi_cb_set spi_callbacks = {
	.transceive = spi_transceive_cb,
};

static int init_spi(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_SPI);
	if (!rsc_vdev) {
		LOG_ERR("[SPI] Failed to find vdev");
		return -1;
	}

	data->spi.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						  rsc_vdev->notifyid,
						  (void *)rsc_vdev,
						  &data->mr_rsc_table,
						  (void *)data,
						  vdev_notify,
						  i2c_reset_callback);
	if (!data->spi.vdev) {
		LOG_ERR("[SPI] Failed to create vdev");
		return -1;
	}

	LOG_INF("[SPI] Wait for remote driver to be ready...");
	rproc_virtio_wait_remote_ready(data->spi.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_SPI, data->spi.vdev,
			  VIRTIO_SPI_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[SPI] Failed to init vrings: %d", ret);
		return ret;
	}

	ret = dev_virtio_spi_init_vdev(&data->spi.dev_ctx, data->spi.vdev,
				       &spi_callbacks, &data->mr_shm);
	if (ret) {
		LOG_ERR("[SPI] Failed to init vdev: %d", ret);
		return ret;
	}

	LOG_INF("[SPI] vdev ready");

	return 0;
}

static void spi_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;
	unsigned int pin;
	int ret;

	ARG_UNUSED(p3);

	if (!spi_controller)
		LOG_WRN("No SPI controller found!");
	else
		for (pin = 0; pin < ARRAY_SIZE(spi_cd_gpios); pin++)
			gpio_pin_configure_dt(&spi_cd_gpios[pin],
					      GPIO_OUTPUT_INACTIVE);

	ret = init_spi(data);
	if (ret)
		return;

	for (;;) {
		k_sem_take(sem, K_FOREVER);
		rproc_virtio_notified(data->spi.vdev, RSC_NOTIFY_ID_ANY);
	}
}

#endif /* CONFIG_MULTI_VDEV_SPI */

#ifdef CONFIG_MULTI_VDEV_CAN
/*******************************************************************************
 ************************************* CAN *************************************
 ******************************************************************************/
static void can_reset_callback(struct virtio_device *vdev)
{
	LOG_INF("[CAN] reset callback");
}

static int can_set_started(bool start)
{
	LOG_INF("[CAN] %s", start ? "started" : "stopped");

	return 0;
}

static int can_send_cb(uint32_t id, uint16_t length, const uint8_t *sdu,
		       bool extended, bool fd, bool rtr)
{
	LOG_INF("[CAN] send %s msg ID=%0*Xh length=%u%s", fd ? "FD" : "CC",
		extended ? 8 : 3, id, length, rtr ? " (RTR)" : "");

	return 0;
}

static const dev_virtio_can_cb_set can_callbacks = {
	.set_started = can_set_started,
	.send = can_send_cb,
};

static int init_can(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_CAN);
	if (!rsc_vdev) {
		LOG_ERR("[CAN] Failed to find vdev");
		return -1;
	}

	data->can.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						  rsc_vdev->notifyid,
						  (void *)rsc_vdev,
						  &data->mr_rsc_table,
						  (void *)data,
						  vdev_notify,
						  can_reset_callback);
	if (!data->can.vdev) {
		LOG_ERR("[CAN] Failed to create vdev");
		return -1;
	}

	LOG_INF("[CAN] Wait for remote driver to be ready...");
	rproc_virtio_wait_remote_ready(data->can.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_CAN, data->can.vdev,
			  VIRTIO_CAN_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[CAN] Failed to init vrings: %d", ret);
		return ret;
	}

	ret = dev_virtio_can_init_vdev(&data->can.dev_ctx, data->can.vdev,
				       &can_callbacks, &data->mr_shm);
	if (ret) {
		LOG_ERR("[CAN] Failed to init vdev: %d", ret);
		return ret;
	}

	LOG_INF("[CAN] vdev ready");

	return 0;
}

static void can_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;
	int ret;

	ARG_UNUSED(p3);

	ret = init_can(data);
	if (ret)
		return;

	for (;;) {
		k_sem_take(sem, K_FOREVER);
		rproc_virtio_notified(data->can.vdev, RSC_NOTIFY_ID_ANY);
	}
}

#endif /* CONFIG_MULTI_VDEV_CAN */

#ifdef CONFIG_MULTI_VDEV_NET
/*******************************************************************************
 ************************************* NET *************************************
 ******************************************************************************/
BUILD_ASSERT(DT_NODE_EXISTS(V_NET_NODE), "The network device needs a zephyr,multi-vdev-net node");

#define NET_POOL_NODE		DT_PHANDLE(V_NET_NODE, memory_region)

static const struct net_eth_mac_config net_mac_config = NET_ETH_MAC_DT_CONFIG_INIT(V_NET_NODE);

static void net_reset_callback(struct virtio_device *vdev)
{
	LOG_INF("[NET] reset callback");
}

static int net_dev_init(const struct device *dev)
{
	struct app_data *data = dev->data;
	int ret;

	k_mutex_init(&data->net.lock);

	ret = net_eth_mac_load(&net_mac_config, data->net.mac);
	if (ret) {
		LOG_ERR("[NET] No MAC address configured: %d", ret);
		return ret;
	}

	return 0;
}

static void net_iface_init(struct net_if *iface)
{
	struct app_data *data = net_if_get_device(iface)->data;

	data->net.iface = iface;
	net_if_set_link_addr(iface, data->net.mac, sizeof(data->net.mac), NET_LINK_ETHERNET);
	ethernet_init(iface);

	/* No carrier until the driver has set DRIVER_OK */
	net_if_carrier_off(iface);
}

static enum ethernet_hw_caps net_get_capabilities(const struct device *dev,
						  struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	/* A shared memory link has no line speed to report */
	return 0;
}

#ifdef CONFIG_NET_STATISTICS_ETHERNET
/*
 * Ethernet statistics from the point of view of the Zephyr interface: rx
 * is what the driver transmitted, tx is what the driver received.
 */
static struct net_stats_eth *net_get_stats(const struct device *dev, struct net_if *iface)
{
	struct app_data *data = dev->data;
	struct net_stats_eth *st = &data->net.stats;
	struct dev_virtio_net_stats dst;

	ARG_UNUSED(iface);

	k_mutex_lock(&data->net.lock, K_FOREVER);
	dst = data->net.dev_ctx.stats;
	k_mutex_unlock(&data->net.lock);

	st->pkts.rx = dst.tx_frames;
	st->bytes.received = dst.tx_bytes;
	st->error_details.rx_short_length_errors = dst.tx_short;
	st->error_details.rx_long_length_errors = dst.tx_long;
	st->errors.rx = dst.tx_short + dst.tx_long + dst.tx_stack_drops;
	st->pkts.tx = dst.rx_frames;
	st->bytes.sent = dst.rx_bytes;
	st->tx_dropped = dst.rx_no_buffer + dst.rx_bad_buffer + data->net.tx_not_ready;
	st->errors.tx = st->tx_dropped;

	return st;
}
#endif

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
/*
 * Called with data->net.lock held while the device is up: whether the
 * driver reset the device since the last poll of the thread, or a
 * malformed ring stopped it. Only the send path uses the receive queue of
 * the driver, and it holds the lock, so the used index of that queue
 * equals the number of chains taken unless the driver zeroed the ring.
 * Wakes the thread to tear down.
 */
static bool net_driver_gone(struct app_data *data)
{
	struct virtqueue *vq = data->net.dev_ctx.vq_rx;
	uint8_t status = 0;

	(void)virtio_get_status(data->net.vdev, &status);
	BUFFER_INVALIDATE(&vq->vq_ring.used->idx, sizeof(vq->vq_ring.used->idx));
	if (!data->net.dev_ctx.stopped &&
	    (status & VIRTIO_CONFIG_STATUS_DRIVER_OK) &&
	    !(status & VIRTIO_CONFIG_STATUS_FAILED) &&
	    vq->vq_ring.used->idx == vq->vq_available_idx) {
		return false;
	}

	k_sem_give(&data->sem[SEM_NET]);

	return true;
}
#else
static bool net_driver_gone(struct app_data *data)
{
	ARG_UNUSED(data);

	return false;
}
#endif

/* Frame from the Zephyr network stack: pass it to the receive queue of the driver */
static int net_send(const struct device *dev, struct net_pkt *pkt)
{
	struct app_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->net.lock, K_FOREVER);
	if (!data->net.ready || net_driver_gone(data)) {
#ifdef CONFIG_NET_STATISTICS_ETHERNET
		data->net.tx_not_ready++;
#endif
		ret = -ENETDOWN;
	} else {
		ret = dev_virtio_net_receive(&data->net.dev_ctx, pkt);
	}
	k_mutex_unlock(&data->net.lock);

	return ret;
}

static DEVICE_API(ethernet, net_eth_api) = {
	.iface_api.init = net_iface_init,
	.get_capabilities = net_get_capabilities,
#ifdef CONFIG_NET_STATISTICS_ETHERNET
	.get_stats = net_get_stats,
#endif
	.send = net_send,
};

ETH_NET_DEVICE_DT_DEFINE(V_NET_NODE, net_dev_init, NULL, &data_inst, NULL,
			 CONFIG_ETH_INIT_PRIORITY, &net_eth_api, NET_ETH_MTU);

static int init_net(struct app_data *data)
{
	const struct fw_rsc_vdev *rsc_vdev;
	int ret;

	rsc_vdev = resource_table_get_vdev(RSC_TABLE_VDEV_NET);
	if (!rsc_vdev) {
		LOG_ERR("[NET] Failed to find vdev");
		return -1;
	}

	data->net.vdev = rproc_virtio_create_vdev(VIRTIO_DEV_DEVICE,
						  rsc_vdev->notifyid,
						  (void *)rsc_vdev,
						  &data->mr_rsc_table,
						  (void *)data,
						  vdev_notify,
						  net_reset_callback);
	if (!data->net.vdev) {
		LOG_ERR("[NET] Failed to create vdev");
		return -1;
	}

	LOG_INF("[NET] Wait for remote driver to be ready...");
#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
	/* The thread attaches when it sees DRIVER_OK */
	data->net.state = VDEV_STATE_RESET;
	ARG_UNUSED(ret);
	return 0;
#else
	rproc_virtio_wait_remote_ready(data->net.vdev);

	ret = init_vrings(RSC_TABLE_VDEV_NET, data->net.vdev,
			  VIRTIO_NET_VRINGS, &data->mr_shm);
	if (ret != 0) {
		LOG_ERR("[NET] Failed to init vrings: %d", ret);
		return ret;
	}

	k_mutex_lock(&data->net.lock, K_FOREVER);
	ret = dev_virtio_net_init_vdev(&data->net.dev_ctx, data->net.vdev, data->net.iface,
				       DT_REG_ADDR(NET_POOL_NODE), DT_REG_SIZE(NET_POOL_NODE),
				       &data->mr_shm);
	data->net.ready = (ret == 0);
	k_mutex_unlock(&data->net.lock);
	if (ret) {
		LOG_ERR("[NET] Failed to init vdev: %d", ret);
		return ret;
	}

	net_eth_carrier_on(data->net.iface);

	LOG_INF("[NET] vdev ready");

	return 0;
#endif
}

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
/* Called with data->net.lock held */
static void net_attach(struct app_data *data)
{
	int ret;

	ret = vdev_init_vrings(RSC_TABLE_VDEV_NET, data->net.vdev,
			       VIRTIO_NET_VRINGS, &data->mr_shm);
	if (ret == 0) {
		ret = dev_virtio_net_init_vdev(&data->net.dev_ctx, data->net.vdev,
					       data->net.iface,
					       DT_REG_ADDR(NET_POOL_NODE),
					       DT_REG_SIZE(NET_POOL_NODE),
					       &data->mr_shm);
	}
	if (ret) {
		LOG_ERR("[NET] Failed to init vdev: %d", ret);
		vdev_release_vqs(data->net.vdev);
		data->net.state = VDEV_STATE_WAIT_RESET;
		return;
	}

	if (!vdev_check_attached(data->net.vdev, &data->net.state)) {
		dev_virtio_net_deinit_vdev(&data->net.dev_ctx);
		vdev_release_vqs(data->net.vdev);
		return;
	}

	if (IS_ENABLED(CONFIG_MULTI_VDEV_NET_NO_NOTIFY)) {
		/* Ask the driver not to notify: the thread polls the queues */
		dev_virtio_net_set_polling(&data->net.dev_ctx);
	}

	data->net.ready = true;
	LOG_INF("[NET] vdev ready");
}

/* Called with data->net.lock held */
static void net_detach(struct app_data *data, const char *reason)
{
	data->net.ready = false;
	dev_virtio_net_deinit_vdev(&data->net.dev_ctx);
	vdev_release_vqs(data->net.vdev);

	LOG_INF("[NET] %s, vdev stopped", reason);
}

#endif /* CONFIG_MULTI_VDEV_DRIVER_RESET */

static void net_thread(void *p1, void *p2, void *p3)
{
	struct app_data *data = p1;
	struct k_sem *sem = p2;
	int ret;

	ARG_UNUSED(p3);

	ret = init_net(data);
	if (ret)
		return;

#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
	bool was_up = false;

	for (;;) {
		enum vdev_event event;
		bool up;

		/*
		 * The driver does not notify status changes: poll the status.
		 * A frame waiting for a net_pkt is retried after a short delay.
		 */
		if (was_up && dev_virtio_net_tx_pending(&data->net.dev_ctx)) {
			k_sem_take(sem, K_MSEC(DEV_VIRTIO_NET_RETRY_MS));
		} else {
			k_sem_take(sem, VDEV_POLL_TIMEOUT(CONFIG_MULTI_VDEV_NET_POLL_PERIOD_MS));
		}

		/* The lock keeps net_send() out while the queues change */
		k_mutex_lock(&data->net.lock, K_FOREVER);
		if (data->net.state == VDEV_STATE_UP && data->net.dev_ctx.stopped) {
			/* Malformed ring: no carrier until the driver resets the device */
			data->net.state = VDEV_STATE_WAIT_RESET;
			net_detach(data, "malformed ring");
		} else {
			event = vdev_poll(data->net.vdev, &data->net.state);
			if (event == VDEV_EVENT_ATTACH) {
				net_attach(data);
			} else if (event == VDEV_EVENT_DETACH) {
				net_detach(data, "driver reset");
			}
		}
		up = data->net.state == VDEV_STATE_UP;
		k_mutex_unlock(&data->net.lock);

		if (up != was_up) {
			if (up) {
#ifdef CONFIG_MULTI_VDEV_SHELL
				atomic_inc(&data->net_link_up);
#endif
				net_eth_carrier_on(data->net.iface);
			} else {
#ifdef CONFIG_MULTI_VDEV_SHELL
				atomic_inc(&data->net_link_down);
#endif
				net_eth_carrier_off(data->net.iface);
			}
			was_up = up;
		}

		/* Only this thread changes the state, so it is still valid */
		if (up) {
			rproc_virtio_notified(data->net.vdev, RSC_NOTIFY_ID_ANY);
		}
	}
#else
	for (;;) {
		/* A frame waiting for a net_pkt is retried after a short delay */
		k_sem_take(sem, dev_virtio_net_tx_pending(&data->net.dev_ctx) ?
				K_MSEC(DEV_VIRTIO_NET_RETRY_MS) : K_FOREVER);
		rproc_virtio_notified(data->net.vdev, RSC_NOTIFY_ID_ANY);
	}
#endif
}

#endif /* CONFIG_MULTI_VDEV_NET */

/*******************************************************************************
 ************************************* IPM *************************************
 ******************************************************************************/
static void ipm_callback(const struct device *ipm, void *user_data, uint32_t id,
			 volatile void *msg)
{
	struct app_data *data = user_data;
	uint32_t notify_id;
	unsigned int s;

	ARG_UNUSED(ipm);
	ARG_UNUSED(id);

	if (msg == NULL) {
		LOG_ERR("[IPM] received invalid data");
		return;
	}

	notify_id = *(uint32_t *)(msg);

	// On i.MX, the notify ID is sent in the upper 16 bits of the message,
	// so we need to shift it down to get the actual ID.
	if (IS_ENABLED(CONFIG_MBOX_NXP_IMX_MU))
		notify_id >>= 16;

	LOG_DBG("[IPM] received notification for %02Xh", notify_id);

	// Single mailbox design: all semaphores need to be notified, or we might
	// miss a notification under load
	for (s = 0; s < NUM_SEMAPHORES; s++)
		k_sem_give(&data->sem[s]);
}

#ifdef CONFIG_MULTI_VDEV_SHELL
/*******************************************************************************
 ************************************ SHELL ************************************
 ******************************************************************************/
/* Counters the Ethernet statistics ("net stats") do not show */
static int cmd_vdev_stats(const struct shell *sh, size_t argc, char **argv)
{
	struct app_data *data = &data_inst;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "notifications skipped (previous one unread): %ld",
		    (long)atomic_get(&data->notify_skipped));

#ifdef CONFIG_MULTI_VDEV_NET
	struct dev_virtio_net_stats st;
	bool ready, stopped;

	k_mutex_lock(&data->net.lock, K_FOREVER);
	ready = data->net.ready;
	stopped = data->net.dev_ctx.stopped;
	st = data->net.dev_ctx.stats;
	k_mutex_unlock(&data->net.lock);

	shell_print(sh, "net: %s%s", ready ? "up" : "down",
		    stopped ? ", stopped by a malformed ring" : "");
#ifdef CONFIG_MULTI_VDEV_DRIVER_RESET
	shell_print(sh, "net: link up %ld, link down %ld",
		    (long)atomic_get(&data->net_link_up),
		    (long)atomic_get(&data->net_link_down));
#endif
	shell_print(sh, "net: chains returned unused %u", st.bad_chains);
	shell_print(sh, "net: driver receive: frames %u, no buffer %u, bad buffer %u",
		    st.rx_frames, st.rx_no_buffer, st.rx_bad_buffer);
	shell_print(sh, "net: driver transmit: frames %u, too short %u, too long %u, "
		    "not accepted by the stack %u, waits for a net_pkt %u",
		    st.tx_frames, st.tx_short, st.tx_long, st.tx_stack_drops, st.tx_waits);
#endif

	return 0;
}

#ifdef CONFIG_MULTI_VDEV_NET
#define MEMSPEED_TOTAL	(1024 * 1024)
#define MEMSPEED_CHUNK	(16 * 1024)

static uint8_t memspeed_buf[MEMSPEED_CHUNK] __aligned(32);

/* Whether a driver currently uses the buffer pool */
static bool memspeed_pool_in_use(struct app_data *data)
{
	struct virtio_device *vdevs[] = {
#ifdef CONFIG_MULTI_VDEV_ENTROPY
		data->entropy.vdev,
#endif
		data->net.vdev,
	};
	uint8_t status;

	for (size_t i = 0; i < ARRAY_SIZE(vdevs); i++) {
		status = 0;
		if (vdevs[i] && virtio_get_status(vdevs[i], &status) == 0 &&
		    (status & VIRTIO_CONFIG_STATUS_DRIVER_OK)) {
			return true;
		}
	}

	return false;
}

static void memspeed_print(const struct shell *sh, const char *name, uint64_t cycles)
{
	uint64_t us = k_cyc_to_us_ceil64(cycles);

	shell_print(sh, "%-16s %lu us, %lu MB/s", name, (unsigned long)us,
		    us ? (unsigned long)(MEMSPEED_TOTAL / us) : 0UL);
}

/*
 * Time 1 MiB copies between the buffer pool and DTCM, with the same cache
 * maintenance the data path uses, and within DTCM.
 */
static int cmd_vdev_memspeed(const struct shell *sh, size_t argc, char **argv)
{
	struct app_data *data = &data_inst;
	uint8_t *pool = (uint8_t *)DT_REG_ADDR(NET_POOL_NODE);
	uint64_t start;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	BUILD_ASSERT(DT_REG_SIZE(DT_PHANDLE(V_NET_NODE, memory_region)) >= MEMSPEED_TOTAL);

	shell_print(sh, "CPU clock %u Hz (devicetree), cycle counter %u Hz",
		    (unsigned int)DT_PROP(DT_NODELABEL(cpu0), clock_frequency),
		    (unsigned int)sys_clock_hw_cycles_per_sec());

	start = k_cycle_get_64();
	for (size_t off = 0; off < MEMSPEED_TOTAL; off += MEMSPEED_CHUNK) {
		BUFFER_INVALIDATE(pool + off, MEMSPEED_CHUNK);
		memcpy(memspeed_buf, pool + off, MEMSPEED_CHUNK);
	}
	memspeed_print(sh, "pool to DTCM", k_cycle_get_64() - start);

	start = k_cycle_get_64();
	for (size_t off = 0; off < MEMSPEED_TOTAL; off += MEMSPEED_CHUNK / 2) {
		memcpy(memspeed_buf + MEMSPEED_CHUNK / 2, memspeed_buf, MEMSPEED_CHUNK / 2);
	}
	memspeed_print(sh, "DTCM to DTCM", k_cycle_get_64() - start);

	/* Writing the pool would corrupt buffers of an attached driver */
	if (memspeed_pool_in_use(data)) {
		shell_print(sh, "DTCM to pool     skipped: a driver uses the pool "
			    "(run before Linux attaches)");
		return 0;
	}

	start = k_cycle_get_64();
	for (size_t off = 0; off < MEMSPEED_TOTAL; off += MEMSPEED_CHUNK) {
		memcpy(pool + off, memspeed_buf, MEMSPEED_CHUNK);
		BUFFER_FLUSH(pool + off, MEMSPEED_CHUNK);
	}
	memspeed_print(sh, "DTCM to pool", k_cycle_get_64() - start);

	return 0;
}
#endif /* CONFIG_MULTI_VDEV_NET */

SHELL_STATIC_SUBCMD_SET_CREATE(vdev_cmds,
	SHELL_CMD(stats, NULL, "Print virtio device counters", cmd_vdev_stats),
#ifdef CONFIG_MULTI_VDEV_NET
	SHELL_CMD(memspeed, NULL, "Time 1 MiB copies between the buffer pool and DTCM",
		  cmd_vdev_memspeed),
#endif
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(vdev, &vdev_cmds, "Virtio devices", NULL);
#endif /* CONFIG_MULTI_VDEV_SHELL */

#define SHM_START_ADDR		DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_shm))
#define SHM_SIZE		DT_REG_SIZE(DT_CHOSEN(zephyr_ipc_shm))

static int init_vdevs(struct app_data *data)
{
	size_t rsc_table_size;
	void *rsc_table = resource_table_get(&rsc_table_size);
	unsigned int s;
	k_tid_t tid;
	int ret;

	// Map resource table
	data->physmap_rsc_table = (metal_phys_addr_t)rsc_table;
	metal_io_init(&data->mr_rsc_table, rsc_table,
		      &data->physmap_rsc_table, rsc_table_size,
		      -1, 0, NULL);

	// Map shared memory (vrings + buffer)
	data->physmap_shm = SHM_START_ADDR;
	metal_io_init(&data->mr_shm, (void *)SHM_START_ADDR,
		      &data->physmap_shm, SHM_SIZE,
		      -1, 0, addr_translation_get_ops(data->physmap_shm));

	// Init semaphores
	for (s = 0; s < NUM_SEMAPHORES; s++) {
		ret = k_sem_init(&data->sem[s], 1, 1);
		if (ret) {
			LOG_ERR("Failed to init semaphore %u: %d", s, ret);
			return ret;
		}
	}

	// Init shared IPM
	if (!device_is_ready(data->ipm_handle)) {
		LOG_ERR("IPM device is not ready");
		return -1;
	}

	ipm_register_callback(data->ipm_handle, ipm_callback, data);

	ret = ipm_set_enabled(data->ipm_handle, 1);
	if (ret) {
		LOG_ERR("ipm_set_enabled failed");
		return ret;
	}

	/* Start threads */
	tid = k_thread_create(&data->rpmsg.thread, data->rpmsg.stack,
			      K_THREAD_STACK_SIZEOF(data->rpmsg.stack),
			      rpmsg_thread,
			      (void *)data, (void *)&data->sem[SEM_RPMSG], NULL,
			      CONFIG_MULTI_VDEV_RPMSG_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "rpmsg");

#ifdef CONFIG_MULTI_VDEV_ENTROPY
	tid = k_thread_create(&data->entropy.thread, data->entropy.stack,
			      K_THREAD_STACK_SIZEOF(data->entropy.stack),
			      entropy_thread,
			      (void *)data, (void *)&data->sem[SEM_ENTROPY], NULL,
			      VDEV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "entropy");
#endif

#ifdef CONFIG_MULTI_VDEV_GPIO
	tid = k_thread_create(&data->gpio.thread, data->gpio.stack,
			      K_THREAD_STACK_SIZEOF(data->gpio.stack),
			      gpio_thread,
			      (void *)data, (void *)&data->sem[SEM_GPIO], NULL,
			      VDEV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "gpio");
#endif

#ifdef CONFIG_MULTI_VDEV_I2C
	tid = k_thread_create(&data->i2c.thread, data->i2c.stack,
			      K_THREAD_STACK_SIZEOF(data->i2c.stack),
			      i2c_thread,
			      (void *)data, (void *)&data->sem[SEM_I2C], NULL,
			      VDEV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "i2c");
#endif

#ifdef CONFIG_MULTI_VDEV_SPI
	tid = k_thread_create(&data->spi.thread, data->spi.stack,
			      K_THREAD_STACK_SIZEOF(data->spi.stack),
			      spi_thread,
			      (void *)data, (void *)&data->sem[SEM_SPI], NULL,
			      VDEV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "spi");
#endif

#ifdef CONFIG_MULTI_VDEV_CAN
	tid = k_thread_create(&data->can.thread, data->can.stack,
			      K_THREAD_STACK_SIZEOF(data->can.stack),
			      can_thread,
			      (void *)data, (void *)&data->sem[SEM_CAN], NULL,
			      VDEV_THREAD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "can");
#endif

#ifdef CONFIG_MULTI_VDEV_NET
	tid = k_thread_create(&data->net.thread, data->net.stack,
			      K_THREAD_STACK_SIZEOF(data->net.stack),
			      net_thread,
			      (void *)data, (void *)&data->sem[SEM_NET], NULL,
			      CONFIG_MULTI_VDEV_NET_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(tid, "net");
#endif

	return 0;
}

/*
 * Print the position of each enabled device among the vdev entries of the
 * resource table, which the host's devicetree refers to (for example the
 * reg of a vdev node).
 */
static void log_vdev_indexes(void)
{
	unsigned int i;

	for (i = 0; i < RSC_TABLE_NUM_ENTRIES; i++) {
		const struct fw_rsc_vdev *rsc_vdev = resource_table_get_vdev(i);

		if (rsc_vdev) {
			LOG_INF("vdev%u: virtio device id %u, %u vrings", i,
				(unsigned int)rsc_vdev->id, rsc_vdev->num_of_vrings);
		}
	}
}

int main(void)
{
	struct metal_init_params metal_params = METAL_INIT_DEFAULTS;
	struct app_data *data = &data_inst;
	int ret;

	ret = metal_init(&metal_params);
	if (ret != 0) {
		LOG_INF("Failed to init metal");
		return ret;
	}

	resource_table_init();
	log_vdev_indexes();

	data->ipm_handle = DEVICE_DT_GET(DT_CHOSEN(zephyr_ipc));

	ret = init_vdevs(data);
	if (ret != 0) {
		LOG_INF("Failed to init virtio devices");
		return ret;
	}

#ifdef CONFIG_MULTI_VDEV_RPMSGFS
	rpmsgfs_run();
#endif

	return 0;
}
