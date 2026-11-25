/*
 * Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * IEEE 802.15.4 RCP start sequence for the NXP M.2 IW612/IW610 modules.
 *
 * The IW61x firmware, which also runs the IEEE 802.15.4 radio, is uploaded
 * by the NXP HCI driver during bt_enable(). Once the controller is ready,
 * route the RCP SPI lines (optional), run the HDLC RCP deferred init and
 * bring the OpenThread interface up, so that OpenThread applications need
 * no board-specific code.
 */

#include <errno.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/hdlc_rcp_if/hdlc_rcp_if.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/openthread.h>

LOG_MODULE_REGISTER(nxp_m2_ieee802154, CONFIG_LOG_DEFAULT_LEVEL);

#define ZEPHYR_USER_NODE DT_PATH(zephyr_user)

#define BT_READY_POLL_MS 100U

#if DT_NODE_HAS_PROP(ZEPHYR_USER_NODE, nxp_m2_spi_enable_gpios)
static int m2_spi_enable(void)
{
	const struct gpio_dt_spec spi_enable =
		GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, nxp_m2_spi_enable_gpios);
	int err;

	if (!gpio_is_ready_dt(&spi_enable)) {
		LOG_ERR("spi-enable gpio not ready");
		return -ENODEV;
	}

	/* Route the IEEE 802.15.4 SPI lines only once the firmware runs */
	err = gpio_pin_configure_dt(&spi_enable, GPIO_OUTPUT_ACTIVE);
	if (err != 0) {
		LOG_ERR("Failed to set spi-enable gpio: %d", err);
	}

	return err;
}
#else
static int m2_spi_enable(void)
{
	return 0;
}
#endif /* DT_NODE_HAS_PROP(ZEPHYR_USER_NODE, nxp_m2_spi_enable_gpios) */

static int m2_wait_controller(void)
{
	if (!IS_ENABLED(CONFIG_NXP_M2_IEEE802154_APP_CALLS_BT_ENABLE)) {
		int err = bt_enable(NULL);

		/* -EALREADY: the application enabled Bluetooth first */
		if ((err != 0) && (err != -EALREADY)) {
			LOG_ERR("bt_enable failed: %d", err);
			return err;
		}
	}

	/* The firmware is running once the Bluetooth stack is ready */
	while (!bt_is_ready()) {
		k_sleep(K_MSEC(BT_READY_POLL_MS));
	}

	return 0;
}

static K_THREAD_STACK_DEFINE(m2_rcp_start_stack, CONFIG_NXP_M2_IEEE802154_RCP_START_STACK_SIZE);
static struct k_thread m2_rcp_start_thread_data;

/*
 * The HDLC RCP SPI driver processes RX from the system work queue, and
 * deferred_init() blocks until the RCP answers. Run the start sequence from
 * a dedicated thread so that the system work queue stays free.
 */
static void m2_rcp_start_thread(void *p1, void *p2, void *p3)
{
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(OPENTHREAD));
	const struct hdlc_driver_api *api;
	int err;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (iface == NULL) {
		LOG_ERR("OpenThread interface not found");
		return;
	}

	err = m2_wait_controller();
	if (err != 0) {
		return;
	}

	k_sleep(K_MSEC(CONFIG_NXP_M2_IEEE802154_RCP_START_DELAY));

	err = m2_spi_enable();
	if (err != 0) {
		return;
	}

	api = net_if_get_device(iface)->api;
	if ((api != NULL) && (api->deferred_init != NULL)) {
		err = api->deferred_init();
		if (err != 0) {
			LOG_ERR("HDLC RCP deferred init failed: %d", err);
			return;
		}
	}

	err = net_if_up(iface);
	if ((err != 0) && (err != -EALREADY)) {
		LOG_ERR("Failed to bring OpenThread interface up: %d", err);
	}
}

/*
 * The thread is created at run time rather than with K_THREAD_DEFINE():
 * static threads only start once every SYS_INIT level has completed, which
 * can be delayed by other APPLICATION level hooks (e.g. net_config waiting
 * for DHCP).
 */
static int m2_rcp_start_init(void)
{
	(void)k_thread_create(&m2_rcp_start_thread_data, m2_rcp_start_stack,
			      K_THREAD_STACK_SIZEOF(m2_rcp_start_stack), m2_rcp_start_thread,
			      NULL, NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	(void)k_thread_name_set(&m2_rcp_start_thread_data, "m2_rcp_start");

	return 0;
}

SYS_INIT(m2_rcp_start_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
