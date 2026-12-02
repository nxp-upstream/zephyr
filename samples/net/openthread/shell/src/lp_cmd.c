/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * OpenThread low power CLI addon for Zephyr (RW612).
 *
 * This reproduces the FreeRTOS "lp" command behavior using the native Zephyr
 * Power Management policy API.
 *
 * FreeRTOS -> Zephyr mapping (from fwk_platform_lowpower.h):
 *   PLATFORM_WFI_STATE             = PM1 -> PM_STATE_RUNTIME_IDLE
 *   PLATFORM_SLEEP_STATE           = PM2 -> PM_STATE_SUSPEND_TO_IDLE
 *   PLATFORM_DEEP_SLEEP_STATE      = PM2 -> PM_STATE_SUSPEND_TO_IDLE (same as sleep)
 *   PLATFORM_POWER_DOWN_STATE      = PM3 -> PM_STATE_STANDBY        (warm resume)
 *   PLATFORM_DEEP_POWER_DOWN_STATE = PM4 -> PM_STATE_SOFT_OFF       (reset on wakeup)

 *   PWR_SetLowPowerModeConstraint()     -> pm_policy_state_lock_get()
 *   PWR_ReleaseLowPowerModeConstraint() -> pm_policy_state_lock_put()
 *   xTimerCreate (one-shot)             -> k_work_delayable
 *
 * PowerDown vs DeepPowerDown: they use different hardware modes. PowerDown
 * (PM_STATE_STANDBY, ~0.9 mA) is Power Mode 3, a power-down-with-context mode:
 * the CM33 context is saved/restored and the SRAM retained, so wakeup is a
 * WARM RESUME and the shell simply comes back WITHOUT a reset. DeepPowerDown
 * (PM_STATE_SOFT_OFF) is Power Mode 4: the AON upper-8KB is powered down and
 * the WLAN/BLE domains are powered off so the HAL applies the deeper pm422 LDO
 * profile (~2.8 uA). For PM4 the HAL does NOT save the CM33 context and the
 * core bucks are powered off, so wakeup is a full ROM boot: the part RESETS by
 * design. Those per-mode differences are handled in the SoC pm_state_set()
 * cases (see soc/nxp/rw/power.c), so no separate net-mgmt radio gating is
 * needed here.


 *
 * Semantic note: on FreeRTOS a constraint means "deepest mode allowed". On
 * Zephyr the device is by default allowed to enter every declared power state,
 * so we emulate the "WFI only" default by locking the deeper states at init.
 * The command temporarily releases (unlocks) states up to the requested mode
 * for a given duration, then a delayed work re-locks them so the shell/UART
 * becomes available again.
 */

#include <zephyr/kernel.h>

/*
 * The "lp" command relies on the Zephyr Power Management policy API
 * (pm_policy_state_lock_get/put), which is only available when CONFIG_PM is
 * enabled. On boards/configs without PM this file compiles to nothing so the
 * sample still builds (the equivalent of the FreeRTOS OT_APP_CLI_LOWPOWER_ADDON
 * guard).
 */
#ifdef CONFIG_PM

#include <zephyr/shell/shell.h>
#include <zephyr/pm/policy.h>
#include <stdlib.h>
#include <soc.h>
#include <fwk_platform_ble.h>
#include <fsl_power.h>

/* Default low power window duration, matches the FreeRTOS 10s default. */
#define LOWPOWER_DEFAULT_DURATION_MS 10000U

/*
 * SoC hook (soc/nxp/rw/power.c) that programs the RTC wake timer used to wake
 * the part from Deep Power Down (PM4). Weak so the sample still links on SoCs
 * that do not provide it; on those the deeppowerdown window falls back to the
 * SoC default.
 */
__weak void nxp_rw6xx_set_dpd_wakeup_ms(uint32_t ms)
{
	ARG_UNUSED(ms);
}


#pragma message "Low power mode compiled with default duration: " STRINGIFY(LOWPOWER_DEFAULT_DURATION_MS) " ms"

/* Low power modes selectable from the command line (FreeRTOS lp -m mapping). */
enum lp_mode {
	LP_MODE_WFI = 0,        /* PM1 - PM_STATE_RUNTIME_IDLE    (CLI available)   */
	LP_MODE_SLEEP,          /* PM2 - PM_STATE_SUSPEND_TO_IDLE (CLI available)   */
	LP_MODE_DEEPSLEEP,      /* PM2 - PM_STATE_SUSPEND_TO_IDLE (same as sleep)   */
	LP_MODE_POWERDOWN,      /* PM3 - PM_STATE_STANDBY         (warm resume)     */
	LP_MODE_DEEPPOWERDOWN,  /* PM4 - PM_STATE_SOFT_OFF        (reset on wakeup)   */

};

/*
 * The states deeper than WFI that we lock/unlock to gate low power.
 * Note: sleep and deepsleep both map to PM2 (SUSPEND_TO_IDLE); powerdown maps
 * to PM_STATE_STANDBY (PM3, warm resume: the CM33 context is retained and the
 * shell comes back WITHOUT a reset); deeppowerdown maps to PM_STATE_SOFT_OFF
 * (PM4: the AON upper-8KB is powered down and the WLAN/BLE domains are powered
 * off for the deepest LDO profile; the CM33 context is NOT saved so wakeup is
 * a full ROM boot, i.e. the part RESETS by design).
 */



static const enum pm_state lp_deep_states[] = {
	PM_STATE_SUSPEND_TO_IDLE,
	PM_STATE_STANDBY,
	PM_STATE_SOFT_OFF,
};

static enum lp_mode current_mode = LP_MODE_WFI;
static uint32_t lp_duration_ms = LOWPOWER_DEFAULT_DURATION_MS;

static void lp_timer_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(lp_timer_work, lp_timer_work_handler);

/*
 * Lock (forbid) all states deeper than WFI. This is the default state and the
 * state we return to when the low power window expires, so that the shell/UART
 * is available to the user.
 */
static void lp_lock_deep_states(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(lp_deep_states); i++) {
		pm_policy_state_lock_get(lp_deep_states[i], PM_ALL_SUBSTATES);
	}
}

/*
 * Return whether the given state is allowed for the requested low power mode.
 * Each mode unlocks its state and all shallower ones (up to WFI). This mirrors
 * the FreeRTOS state mapping: sleep/deepsleep -> PM2, powerdown -> PM3
 * (warm resume, no reset), deeppowerdown -> PM4 (AON off + radio off).
 */
static bool lp_state_allowed(enum pm_state state, enum lp_mode mode)
{
	switch (state) {
	case PM_STATE_SUSPEND_TO_IDLE:
		return mode >= LP_MODE_SLEEP;
	case PM_STATE_STANDBY:
		return mode >= LP_MODE_POWERDOWN;
	case PM_STATE_SOFT_OFF:
		return mode >= LP_MODE_DEEPPOWERDOWN;
	default:
		return false;
	}
}

/*
 * Apply the requested low power mode by unlocking the states allowed by that
 * mode and (re)locking the others. current_mode tracks what is currently
 * unlocked so we keep the policy lock reference count balanced.
 */
static void lp_configure_mode(enum lp_mode next_mode)
{
	for (size_t i = 0; i < ARRAY_SIZE(lp_deep_states); i++) {
		bool was_allowed = lp_state_allowed(lp_deep_states[i], current_mode);
		bool now_allowed = lp_state_allowed(lp_deep_states[i], next_mode);

		if (!was_allowed && now_allowed) {
			/* Release the default lock: allow entering this state. */
			pm_policy_state_lock_put(lp_deep_states[i], PM_ALL_SUBSTATES);
		} else if (was_allowed && !now_allowed) {
			/* Re-take the lock: forbid this state again. */
			pm_policy_state_lock_get(lp_deep_states[i], PM_ALL_SUBSTATES);
		}
	}

	current_mode = next_mode;
}

/*
 * Delayed work handler: the low power window expired, force WFI-only mode so
 * the serial interface becomes available again to the user.
 */
static void lp_timer_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	lp_configure_mode(LP_MODE_WFI);
}

static const char *lp_mode_str(enum lp_mode mode)
{
	switch (mode) {
	case LP_MODE_WFI:
		return "WFI";
	case LP_MODE_SLEEP:
		return "Sleep";
	case LP_MODE_DEEPSLEEP:
		return "DeepSleep";
	case LP_MODE_POWERDOWN:
		return "PowerDown";
	case LP_MODE_DEEPPOWERDOWN:
		return "DeepPowerDown";
	default:
		return "Unknown";
	}
}

static int lp_parse_mode(const char *arg, enum lp_mode *out)
{
	if (strcmp(arg, "wfi") == 0) {
		*out = LP_MODE_WFI;
	} else if (strcmp(arg, "sleep") == 0) {
		*out = LP_MODE_SLEEP;
	} else if (strcmp(arg, "deepsleep") == 0) {
		*out = LP_MODE_DEEPSLEEP;
	} else if (strcmp(arg, "powerdown") == 0) {
		*out = LP_MODE_POWERDOWN;
	} else if (strcmp(arg, "deeppowerdown") == 0) {
		*out = LP_MODE_DEEPPOWERDOWN;
	} else {
		return -EINVAL;
	}

	return 0;
}

static int cmd_lp(const struct shell *sh, size_t argc, char **argv)
{
	enum lp_mode next_mode = current_mode;
	bool have_mode = false;
	int i = 1;

	if (argc == 1) {
		shell_print(sh, "Usage: lp [-m <mode>] [-t <ms>]");
		shell_print(sh,
			    "  -m [wfi|sleep|deepsleep|powerdown|deeppowerdown] "
			    "Select maximum low power mode");
		shell_print(sh, "  -t <ms> Low power window duration (default: %u ms)",
			    LOWPOWER_DEFAULT_DURATION_MS);
		shell_print(sh, "The selected mode is used as much as possible during the");
		shell_print(sh, "window; after it expires the mode is forced back to WFI so");
		shell_print(sh, "that the shell becomes available again.");
		return 0;
	}

	while (i < argc) {
		if (strcmp(argv[i], "-m") == 0) {
			if (i + 1 >= argc) {
				shell_error(sh, "Missing mode argument");
				return -EINVAL;
			}

			if (lp_parse_mode(argv[i + 1], &next_mode) != 0) {
				shell_error(sh, "Invalid low power mode");
				return -EINVAL;
			}
			have_mode = true;
			i += 2;
		} else if (strcmp(argv[i], "-t") == 0) {
			if (i + 1 >= argc) {
				shell_error(sh, "Missing time argument");
				return -EINVAL;
			}
			lp_duration_ms = strtoul(argv[i + 1], NULL, 10);
			shell_print(sh, "Timer updated to %u ms", lp_duration_ms);
			i += 2;
		} else {
			shell_error(sh, "Invalid argument: %s", argv[i]);
			return -EINVAL;
		}
	}

	if (have_mode) {
		/* Do NOT unlock the deep states yet. lp_configure_mode() is
		 * deferred to the very end of this block: the moment
		 * PM_STATE_SOFT_OFF (PM4) is unlocked, the idle thread races to
		 * enter PM4 on the next idle tick and RESETS the part, which
		 * previously truncated the shell output ("De...") before the
		 * radio power-off and the before/after diagnostics could run or
		 * flush. Keeping every deep state locked here means all the
		 * setup below (BLE auto-sleep, radio power-off, prints, wakeup
		 * arming) runs safely in the shell context first; only the last
		 * statement unlocks the requested state.
		 */
		shell_print(sh, "%s mode selected", lp_mode_str(next_mode));

		if (next_mode >= LP_MODE_SLEEP && next_mode <= LP_MODE_POWERDOWN) {
			/* Sleep/DeepSleep (PM2) and PowerDown (PM3) all benefit from
			 * having the BLE controller (CPU2) parked in SLP: the HAL then
			 * applies a lower-power profile (PM3 drops from ~5.5 mA to
			 * ~0.9 mA; PM2 is expected to drop from ~7.6 mA toward the
			 * ~5.3 mA FreeRTOS reference). This build sets
			 * gPlatformDisableVendorSpecificInit=1U, so the boot-time
			 * auto-sleep HCI vendor command (SET_BT_SLEEP_MODE) is never
			 * sent and CPU2 stays powered ON (BLE_POWER_STATUS == 0).
			 *
			 * DeepPowerDown (PM4) is excluded: it powers the BLE domain off
			 * entirely (POWER_PowerOffBle() in the SoC code), so it does not
			 * need the auto-sleep command.
			 *
			 * We send it here, from the shell thread, because that is the
			 * only context where it can succeed: the HCI transaction relies
			 * on the UART/IMU interrupt to complete, and the SoC pm_state_set()
			 * (deep-state entry) runs from the idle thread with IRQs already
			 * locked. The auto-sleep mode is persistent: once enabled the
			 * controller self-parks in SLP whenever idle, so a single call
			 * here is enough for every subsequent low-power entry. Poll
			 * BLE_POWER_STATUS until it leaves the ON state (0 = ON, 2 = SLP,
			 * 3 = OFF), with a bounded timeout so we never hang the shell.
			 */
			int ret = PLATFORM_EnableBleLowPower();
			int retries = 100; /* up to ~1 s (100 x 10 ms) */

			while (((SOCCTRL->BLE_POWER_STATUS & 0x3U) == 0U) && (retries-- > 0)) {
				k_sleep(K_MSEC(10));
			}

			if ((SOCCTRL->BLE_POWER_STATUS & 0x3U) == 0U) {
				shell_warn(sh, "BLE controller still ON (ret=%d); low-power "
					   "mode may not reach its lowest current", ret);
			} else {
				shell_print(sh, "BLE controller parked (BLE_PWR=%u)",
					    (unsigned int)(SOCCTRL->BLE_POWER_STATUS & 0x3U));
			}
		}

		if (next_mode == LP_MODE_WFI) {
			/* WFI selected explicitly: cancel any pending window so the
			 * shell stays available. */
			k_work_cancel_delayable(&lp_timer_work);
		} else {
			/* Start (or restart) the one-shot window. When it expires,
			 * the delayed work forces WFI-only mode so the shell comes
			 * back and the deep states are locked again. */
			k_work_reschedule(&lp_timer_work, K_MSEC(lp_duration_ms));
			shell_print(sh, "Selected mode will be used for the next %u ms",
				    lp_duration_ms);

			if (next_mode == LP_MODE_DEEPPOWERDOWN) {
				/* Program the RTC wake timer so the part wakes
				 * (and resets) after the same window. The SoC
				 * uses this to arm the RTC-from-DPD wakeup
				 * before entering PM4.
				 */
				nxp_rw6xx_set_dpd_wakeup_ms(lp_duration_ms);

				/* Power off the WLAN/BLE radio domains here, from
				 * the shell thread, for the same reason as the
				 * BLE auto-sleep above: POWER_PowerOffBle()/
				 * POWER_PowerOffWlan() busy-wait on PSW_VD2_RDY
				 * and must run in a context where the UART/IMU
				 * interrupts are still active. Doing it from the
				 * idle thread (pm_state_set(), IRQs locked) left
				 * the domains still ON at POWER_PrePowerMode()
				 * time, so the HAL skipped the deep pm422 LDO
				 * profile (~2.8 uA) and PM4 stayed at ~15 uA.
				 *
				 * The HAL applies pm422 only when BOTH WLAN and
				 * BLE read OFF (state 3).
				 */
				POWER_PowerOffBle();
				POWER_PowerOffWlan();

				/* DeepPowerDown is PM4: it powers off the WLAN/BLE
				 * radio domains and powers down the AON upper-8KB

				 * for the deepest LDO profile. The HAL does NOT
				 * save the CM33 context and the core bucks are
				 * powered off, so any wakeup event triggers a full
				 * ROM boot: the part RESETS. The device stays in
				 * the low-power state until a wakeup pin is
				 * asserted, then it reboots.
				 */
				shell_print(sh, "NOTE: %s powers off the WLAN/BLE radio "
					    "domains and does not save the core context; "
					    "any wakeup event RESETS the part (full reboot)",
					    lp_mode_str(next_mode));
			}

		}

		/* Unlock the requested low power state LAST, only after all the
		 * shell-context setup above (BLE auto-sleep, radio power-off,
		 * RTC wake arming) has run and been flushed. Doing it here
		 * avoids the race where unlocking
		 * PM_STATE_SOFT_OFF (PM4) early lets the idle thread enter PM4
		 * and reset the part before the setup completes.
		 */
		lp_configure_mode(next_mode);
	}

	return 0;
}


SHELL_CMD_ARG_REGISTER(lp, NULL, "OpenThread low power control", cmd_lp, 1, 4);

/*
 * Establish the default policy as early as possible, before the kernel idle
 * thread can run and let the PM idle policy select a deep state.
 *
 * This MUST run early (PRE_KERNEL_1): the deep power-state nodes (PM3 STANDBY
 * and PM4 SOFT_OFF) are "okay" in the board overlays, so they are idle-policy
 * candidates. If we only locked them later, the idle thread could enter PM3 or
 * PM4 on its own during the boot window and power off the radio/AON before the
 * application is ready. Locking here guarantees every state deeper than WFI is
 * forbidden from the very first idle tick until the user opts in via the "lp"
 * command.

 *
 * pm_policy_state_lock_get() only manipulates atomic reference counters guarded
 * by a spinlock, so it is safe to call at PRE_KERNEL_1 (no kernel dependency).
 */
static int lp_lock_init(void)
{
	lp_lock_deep_states();
	current_mode = LP_MODE_WFI;

	return 0;
}

SYS_INIT(lp_lock_init, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

#endif /* CONFIG_PM */
