/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef BOARD_POWER_H
#define BOARD_POWER_H

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>

/* The previous energy reading, which each call to ina228_read_average_power() measures against.
 * Zero-initialize it before the first call.
 */
struct ina228_energy_state {
	int64_t energy_uj; /* Accumulated energy at the previous read */
	uint32_t cycles;   /* Hardware cycle counter at the previous read */
	bool valid;        /* False until one read has succeeded */
};

/**
 * @brief Read the average board input power since the previous call
 *
 * @param sensor The INA228 device
 * @param state The previous reading, updated by this call
 * @param power Average power in watts, written only on success
 *
 * @retval 0 on success
 * @retval -EIO if the sensor could not be read
 * @retval -EAGAIN if there is no usable previous reading to measure against
 */
int ina228_read_average_power(const struct device *sensor, struct ina228_energy_state *state,
			      uint16_t *power);

#endif
