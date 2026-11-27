/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/devicetree/wuc.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/toolchain.h>
#include <fsl_clock.h>
#include <fsl_power.h>
#include <fsl_wkpu.h>

#define RTC_NODE DT_NODELABEL(rtc)
#define RTC_IS_SYSTEM_TIMER							\
	COND_CODE_1(DT_HAS_CHOSEN(zephyr_system_timer),				\
		    (DT_SAME_NODE(RTC_NODE, DT_CHOSEN(zephyr_system_timer))), (0))
#define RTC_WAKE_MANAGED_BY_WUC							\
	(IS_ENABLED(CONFIG_COUNTER_MCUX_RTC_JDP) && !RTC_IS_SYSTEM_TIMER &&	\
	 DT_NODE_HAS_STATUS_OKAY(RTC_NODE) && DT_PROP_OR(RTC_NODE, wakeup_source, 0) &&	\
	 IS_ENABLED(CONFIG_WUC_NXP_S32_WKPU) &&					\
	 DT_NODE_HAS_STATUS_OKAY(DT_WUC_BY_IDX(RTC_NODE, 0)))

void z_sys_poweroff(void)
{
	CLOCK_EnableSircInStandbyMode();
	CLOCK_EnableClock(kCLOCK_Wkup);

	/* Do not override the counter driver's wake-up policy. */
	if (!RTC_WAKE_MANAGED_BY_WUC) {
		wkpu_external_wakeup_source_config_t wkpu_config;

		WKPU_GetDefaultExternalWakeUpSourceConfig(&wkpu_config);
		WKPU_SetExternalWakeUpSourceConfig(WKPU, kWKPU_Source1, &wkpu_config);
	}

	DCM_GPR->DCMRWF1 &= ~((uint32_t)DCM_GPR_DCMRWF1_STANDBY_IO_CONFIG_MASK);

	POWER_EnableAutoTurnOverLastMileRegulator();
	POWER_DisableLastMileRegulator();
	POWER_DisableLPMV25Regulator();

	POWER_EnterStandbyMode();

	CODE_UNREACHABLE;
}
