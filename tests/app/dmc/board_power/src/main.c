/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/ina2xx.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "board_power.h"

/* Value left in the output before each call, to show that a failed call does not write to it */
#define POWER_UNTOUCHED 0xBEEF

/* A stand-in INA228 whose accumulated energy and read result the tests set directly */
static struct {
	int64_t energy_uj;
	int fetch_ret;
} fake;

static int fake_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	ARG_UNUSED(dev);

	if (chan != (enum sensor_channel)SENSOR_CHAN_INA2XX_ENERGY) {
		return -ENOTSUP;
	}

	return fake.fetch_ret;
}

static int fake_channel_get(const struct device *dev, enum sensor_channel chan,
			    struct sensor_value *val)
{
	ARG_UNUSED(dev);

	if (chan != (enum sensor_channel)SENSOR_CHAN_INA2XX_ENERGY) {
		return -ENOTSUP;
	}

	return sensor_value_from_micro(val, fake.energy_uj);
}

static DEVICE_API(sensor, fake_api) = {
	.sample_fetch = fake_sample_fetch,
	.channel_get = fake_channel_get,
};

DEVICE_DEFINE(fake_ina228, "fake_ina228", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_SENSOR_INIT_PRIORITY, &fake_api);

static const struct device *const sensor = DEVICE_GET(fake_ina228);

static struct ina228_energy_state state;
static uint16_t power;

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	fake.energy_uj = 0;
	fake.fetch_ret = 0;
	state = (struct ina228_energy_state){0};
}

static int read_power(void)
{
	power = POWER_UNTOUCHED;

	return ina228_read_average_power(sensor, &state, &power);
}

/* Let 1 ms pass during which the board draws the given power */
static void run_for_1ms_at(uint16_t watts)
{
	/* On native_sim, time advances only while waiting, and by exactly the time asked for */
	k_busy_wait(USEC_PER_MSEC);
	fake.energy_uj += (int64_t)watts * USEC_PER_MSEC;
}

/* Take the first reading, which only establishes what later calls measure against */
static void prime(void)
{
	zassert_equal(read_power(), -EAGAIN);
}

ZTEST(board_power, test_average_power)
{
	prime();

	run_for_1ms_at(150);
	zassert_ok(read_power());
	zassert_equal(power, 150);
}

ZTEST(board_power, test_first_read)
{
	fake.energy_uj = 5000000;

	zassert_equal(read_power(), -EAGAIN);
	zassert_equal(power, POWER_UNTOUCHED);

	/* The first reading was stored, so the next call has something to measure against */
	run_for_1ms_at(150);
	zassert_ok(read_power());
	zassert_equal(power, 150);
}

ZTEST(board_power, test_read_failure)
{
	prime();

	run_for_1ms_at(150);
	fake.fetch_ret = -EIO;
	zassert_equal(read_power(), -EIO);
	zassert_equal(power, POWER_UNTOUCHED);

	/* The reading before the failure is discarded, so the first good read starts over */
	run_for_1ms_at(150);
	fake.fetch_ret = 0;
	zassert_equal(read_power(), -EAGAIN);
	zassert_equal(power, POWER_UNTOUCHED);

	run_for_1ms_at(150);
	zassert_ok(read_power());
	zassert_equal(power, 150);
}

ZTEST(board_power, test_energy_wrapped)
{
	fake.energy_uj = 5000000;
	prime();

	/* The accumulated total wrapped, so it reads lower than before */
	k_busy_wait(USEC_PER_MSEC);
	fake.energy_uj = 1000;
	zassert_equal(read_power(), -EAGAIN);
	zassert_equal(power, POWER_UNTOUCHED);

	/* The post-wrap reading was stored, so the next interval is measured normally */
	run_for_1ms_at(150);
	zassert_ok(read_power());
	zassert_equal(power, 150);
}

ZTEST(board_power, test_no_time_elapsed)
{
	prime();

	/* No wait, so the cycle counter has not moved since the previous read */
	fake.energy_uj += 1000;
	zassert_equal(read_power(), -EAGAIN);
	zassert_equal(power, POWER_UNTOUCHED);
}

ZTEST_SUITE(board_power, NULL, NULL, before, NULL, NULL);
