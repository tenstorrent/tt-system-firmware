/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include "board_power.h"

#include <errno.h>

#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/ina2xx.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

/* The INA228's POWER register holds only its latest conversion (~100 us), so reading it once per
 * 1 ms tick aliases any load that varies faster than the tick. Its ENERGY register instead sums
 * every conversion, so the growth between two reads divided by the time between them is the
 * average power over the whole interval.
 */
int ina228_read_average_power(const struct device *sensor, struct ina228_energy_state *state,
			      uint16_t *power)
{
	const enum sensor_channel chan = (enum sensor_channel)SENSOR_CHAN_INA2XX_ENERGY;
	struct sensor_value sensor_val;
	uint32_t cycles = k_cycle_get_32();

	if (sensor_sample_fetch_chan(sensor, chan) != 0 ||
	    sensor_channel_get(sensor, chan, &sensor_val) != 0) {
		/* The gap to the next good read is unknown, so start over from it */
		state->valid = false;
		return -EIO;
	}

	int64_t energy_uj = sensor_value_to_micro(&sensor_val);
	bool had_prev = state->valid;
	int64_t delta_uj = 0;
	uint32_t delta_us = 0;

	if (had_prev) {
		delta_uj = energy_uj - state->energy_uj;
		/* Unsigned subtraction stays correct across the 32-bit cycle counter wrap */
		delta_us = k_cyc_to_us_floor32(cycles - state->cycles);
	}

	state->energy_uj = energy_uj;
	state->cycles = cycles;
	state->valid = true;

	/* Energy only ever grows, so a negative delta means the accumulated total wrapped (the
	 * 40-bit register, or the 32-bit joule count the driver converts it to). Skip this one
	 * interval; the next is measured against the reading just stored.
	 */
	if (!had_prev || delta_us == 0 || delta_uj < 0) {
		return -EAGAIN;
	}

	/* uJ / us = W, rounded to nearest */
	*power = (uint16_t)MIN((delta_uj + delta_us / 2) / delta_us, UINT16_MAX);

	return 0;
}
