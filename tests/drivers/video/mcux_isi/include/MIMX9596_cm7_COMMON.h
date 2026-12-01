/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_MCUX_ISI_DEVICE_COMMON_H_
#define TEST_MCUX_ISI_DEVICE_COMMON_H_

/* Use the real peripheral layout without importing Arm core instructions on native_sim. */
#define __IO volatile
#define __I volatile const
#define __O volatile

#endif /* TEST_MCUX_ISI_DEVICE_COMMON_H_ */
