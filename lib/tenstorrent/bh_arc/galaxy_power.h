/*
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GALAXY_POWER_H
#define GALAXY_POWER_H

#include <stdint.h>

/* Each complete BMC write supplies one pair in watts per ASIC. */
void galaxy_power_receive(uint16_t target_power_w, uint16_t measured_power_w);
uint32_t galaxy_power_aiclk_limit(void);

#endif /* GALAXY_POWER_H */
