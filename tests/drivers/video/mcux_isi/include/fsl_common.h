/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_MCUX_ISI_FSL_COMMON_H_
#define TEST_MCUX_ISI_FSL_COMMON_H_

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define __NOP() do { } while (false)
#define MAKE_VERSION(major, minor, patch) (((major) << 16) | ((minor) << 8) | (patch))
#define FSL_SDK_DISABLE_DRIVER_CLOCK_CONTROL 1

#include <PERI_ISI.h>

#endif /* TEST_MCUX_ISI_FSL_COMMON_H_ */
