.. zephyr:code-sample:: multi-vdev
   :name: Multiple VirtIO devices with resource table
   :relevant-api: ipm_interface

   Provide multiple VirtIO devices through remoteproc using a resource table.

Overview
********

The sample serves several VirtIO devices to a remoteproc host (for example
Linux with the remoteproc virtio series): rpmsg as vdev0, then entropy, GPIO,
I2C, SPI and CAN, and optionally a network device as the last entry. Each
device runs in its own thread; one mailbox callback wakes every thread on any
notification.

Configuration
*************

Each device module has a Kconfig option (``CONFIG_MULTI_VDEV_ENTROPY``,
``_GPIO``, ``_I2C``, ``_SPI``, ``_CAN``, all enabled by default, and
``CONFIG_MULTI_VDEV_NET``). The vdev index of a device is its position among
the enabled entries, and must match what the host expects.

Optional behaviour, all off by default:

* ``CONFIG_MULTI_VDEV_DRIVER_RESET``: the entropy and network devices recover
  from a reset of the driver (status 0, zeroed rings) and rpmsg stops cleanly.
  ``CONFIG_MULTI_VDEV_POLL_PERIOD_MS`` polls the status, which the driver
  writes without a notification. ``CONFIG_MULTI_VDEV_NET_NO_NOTIFY`` serves
  the network queues by polling only.
* ``CONFIG_MULTI_VDEV_VRING_RANGE_CHECK``: refuse vrings outside the
  ``zephyr,ipc_shm`` region.
* ``CONFIG_MULTI_VDEV_RPMSG_CLIENT_MSG_COUNT``: number of messages the
  rpmsg-client-sample endpoint answers (100; 0 for no limit).
* ``CONFIG_MULTI_VDEV_SHELL``: ``vdev stats`` shell command.
* ``CONFIG_MULTI_VDEV_RPMSGFS``: mount ``/tmp`` of an rpmsgfs server on the
  host (for example ``rpmsgfs-server`` on Linux) at ``/rpmsgfs`` over vdev0.

``CONFIG_MULTI_VDEV_RPMSG_PRIORITY`` and ``CONFIG_MULTI_VDEV_NET_PRIORITY`` set
the priorities of the rpmsg thread and the network device thread (8 by
default, like the other device threads). A thread that waits for rpmsg
replies, such as a user of rpmsgfs, should run between the two; below the
network device thread it waits for every network burst.

An application thread that sends in a busy loop at a priority above the
network device thread can use up the transmit buffers before that thread
runs. On the MR-NAVQ95B with the link test configuration, ``zperf tcp
upload`` typed in the shell, which runs at priority 6, drops to 4.7 Mbit/s;
the same upload run in the background with ``-a``, in the zperf work queue
at 14, holds 33 Mbit/s. Run bulk senders below the network threads.

Network device
**************

With ``CONFIG_MULTI_VDEV_NET`` the sample serves a virtio network device
(``VIRTIO_ID_NET``, only ``VIRTIO_NET_F_MAC`` offered) as the last resource
table entry and registers it as a Zephyr Ethernet interface. The board overlay
needs a ``zephyr,multi-vdev-net`` node with the buffer pool region
(``memory-region``), the driver side MAC address and optionally the expected
vdev index, which the build checks. The host must provide
VIRTIO_F_VERSION_1 semantics (12-byte header) and place all buffers in the
pool region, for example with a restricted DMA pool attached to the vdev.
``overlay-net-test.conf`` adds zperf, larger buffer pools, the shell
counters, ``kernel reboot`` and the rpmsgfs mount with the ``fs`` shell
commands for link tests.

Boards
******

* ``frdm_imx93/mimx9352/m33``: rpmsg, entropy, GPIO, I2C, SPI and CAN.
* ``mr_navq95b/mimx9596/m7`` and ``mr_navq95b/mimx9596/m7/flash``: rpmsg
  (vdev0), entropy (vdev1) and network (vdev2, 192.168.250.2/24), matching
  the Linux devicetree of this board. The buffers of the entropy and network
  devices come from one restricted DMA pool at 0x88300000. Driver reset
  handling, the vring placement check and the non-blocking mailbox are
  enabled. The rpmsg thread runs at priority 5 and the network device thread
  at 7; the link test configuration runs the shell at 6.

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/ipc/multi_vdev
   :board: mr_navq95b/mimx9596/m7/flash
   :goals: build
