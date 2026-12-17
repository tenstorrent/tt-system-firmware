/*
 * Copyright (c) 2024 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef THROTTLER_H
#define THROTTLER_H

#include <stdint.h>
#include <stdbool.h>

void InitThrottlers(void);
void CalculateThrottlers(void);
int32_t Dm2CmSetBoardPowerLimit(const uint8_t *data, uint8_t size);
/* Set up the VR HOT arbiter and input pin. Called by InitThrottlers(); exposed for tests. */
void InitVrHot(void);
/* Sample VR HOT: cap AICLK while asserted, request an ASIC reset if it stays asserted.
 * Called by CalculateThrottlers(); exposed for tests.
 */
void UpdateVrHot(void);
uint8_t ThrottlerSetKernelThrottlerEnabled(uint32_t enabled);
uint8_t ThrottlerSetKernelThrottlerStopFreq(uint32_t frequency);
uint32_t GetStartNOPCount(void);
uint32_t GetNOPOnAccumulatedTime(void);
/* ms NOP was on during the last telemetry update window, clamped to window_ms */
uint32_t GetNOPOnDuration(uint32_t window_ms);

#endif
