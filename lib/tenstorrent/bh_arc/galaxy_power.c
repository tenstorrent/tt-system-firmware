/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "galaxy_power.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#define GALAXY_MIN_MHZ 800U
#define GALAXY_MAX_MHZ 1350U
#define KHZ_PER_MHZ 1000
#define MIN_KHZ ((int64_t)GALAXY_MIN_MHZ * KHZ_PER_MHZ)
#define MAX_KHZ ((int64_t)GALAXY_MAX_MHZ * KHZ_PER_MHZ)

static struct k_spinlock power_lock;
static struct {
	bool have_sample;
	int64_t received_ms;
	int64_t integral;
	uint32_t cap_mhz;
} power;

void galaxy_power_receive(uint16_t target_power_w, uint16_t measured_power_w)
{
	k_spinlock_key_t key = k_spin_lock(&power_lock);
	int64_t received_ms = k_uptime_get();
	int64_t elapsed_ms = received_ms - power.received_ms;

	if (!power.have_sample || elapsed_ms >= CONFIG_TT_GALAXY_POWER_TIMEOUT_MS) {
		/* Start a fresh PI window after provisioning or loss of telemetry. */
		elapsed_ms = 0;
		power.integral = 0;
	}

	int32_t error_w = (int32_t)target_power_w - measured_power_w;
	int64_t base = MAX_KHZ + (int64_t)CONFIG_TT_GALAXY_POWER_KP * error_w;
	int64_t leaked = power.integral * CONFIG_TT_GALAXY_POWER_LEAK_MS /
			 (CONFIG_TT_GALAXY_POWER_LEAK_MS + elapsed_ms);
	int64_t step = (int64_t)CONFIG_TT_GALAXY_POWER_KI * error_w * elapsed_ms / MSEC_PER_SEC;

	/* Allow integral action up to the relevant rail, and always allow
	 * an increment that moves the output back toward the control range.
	 */
	if (step < 0) {
		step = MAX(step, MIN(0, MIN_KHZ - base - leaked));
	} else {
		step = MIN(step, MAX(0, MAX_KHZ - base - leaked));
	}

	power.integral = CLAMP(leaked + step, MIN_KHZ - MAX_KHZ, 0);
	power.cap_mhz = (uint32_t)(CLAMP(base + power.integral, MIN_KHZ, MAX_KHZ) / KHZ_PER_MHZ);
	power.received_ms = received_ms;
	power.have_sample = true;

	k_spin_unlock(&power_lock, key);
}

uint32_t galaxy_power_aiclk_limit(void)
{
	k_spinlock_key_t key = k_spin_lock(&power_lock);
	uint32_t cap_mhz = UINT32_MAX;

	if (power.have_sample) {
		cap_mhz = GALAXY_MIN_MHZ;
		if (k_uptime_get() - power.received_ms < CONFIG_TT_GALAXY_POWER_TIMEOUT_MS) {
			cap_mhz = power.cap_mhz;
		}
	}

	k_spin_unlock(&power_lock, key);
	return cap_mhz;
}
