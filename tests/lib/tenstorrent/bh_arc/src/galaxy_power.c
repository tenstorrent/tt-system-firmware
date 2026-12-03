/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/misc/bh_fwtable.h>
#include <zephyr/sys/crc.h>
#include <zephyr/ztest.h>
#include <tenstorrent/tt_smbus_regs.h>

#include "aiclk_ppm.h"
#include "chip_info.h"
#include "cm2dm_msg.h"
#include "galaxy_power.h"

#define ASIC_ADDR 0x0a

static const struct device *const i2c = DEVICE_DT_GET(DT_NODELABEL(i2c0));

/* Use the Galaxy command path with the existing native_sim flash fixture. */
uint32_t __wrap_tt_bh_fwtable_get_board_type(const struct device *dev)
{
	ARG_UNUSED(dev);
	return BOARDTYPE_UBB;
}

static void assert_register(const uint8_t expected[5])
{
	uint8_t cmd = CMFW_SMBUS_BMC_POWER_LIMIT_WRITE;
	uint8_t response[5];

	zassert_ok(i2c_write_read(i2c, ASIC_ADDR, &cmd, sizeof(cmd), response, sizeof(response)));
	zassert_mem_equal(response, expected, sizeof(response));
}

ZTEST(galaxy_power, test_bmc_register_and_aiclk)
{
	uint8_t sample[] = {CMFW_SMBUS_BMC_POWER_LIMIT_WRITE, 4, 0xBB, 0x00, 0x5D, 0x00};
	uint8_t changed[] = {CMFW_SMBUS_BMC_POWER_LIMIT_WRITE, 4, 0xBE, 0x01, 0x60, 0x01};
	uint8_t response[5];
	uint8_t board_power[] = {CMFW_SMBUS_POWER_INSTANT, 0x34, 0x12, 0};
	uint8_t pec_bytes[] = {ASIC_ADDR << 1, CMFW_SMBUS_POWER_INSTANT, 0x34, 0x12};

	zassert_true(bh_chip_info_is_ubb());
	assert_register((uint8_t[]){4, 0, 0, 0, 0});
	zassert_equal(galaxy_power_aiclk_limit(), UINT32_MAX);

	SetAiclkArbMin(aiclk_arb_min_busy, 1200);
	EnableArbMin(aiclk_arb_min_busy, true);
	CalculateTargAiclk();
	zassert_equal(GetAiclkTarg(), 1200);

	/* Decode 0x005D00BB as target 93 W and measured 187 W. */
	zassert_ok(i2c_write(i2c, sample, sizeof(sample), ASIC_ADDR));
	assert_register(sample + 1);
	zassert_equal(galaxy_power_aiclk_limit(), 1049);
	CalculateTargAiclk();
	zassert_equal(GetAiclkTarg(), 1049);

	SetAiclkArbMax(aiclk_arb_max_thm, 900);
	EnableArbMax(aiclk_arb_max_thm, true);
	CalculateTargAiclk();
	zassert_equal(GetAiclkTarg(), 900);
	EnableArbMin(aiclk_arb_min_busy, false);
	CalculateTargAiclk();
	zassert_equal(GetAiclkTarg(), GetAiclkFmin());

	/* A partial frame cannot publish either field. A complete frame changes both. */
	zassert_ok(i2c_write(i2c, changed, sizeof(changed) - 1, ASIC_ADDR));
	assert_register(sample + 1);
	zassert_equal(galaxy_power_aiclk_limit(), 1049);
	zassert_ok(i2c_write_read(i2c, ASIC_ADDR, changed, sizeof(changed), response,
				  sizeof(response)));
	zassert_mem_equal(response, changed + 1, sizeof(response));

	/* Both complete pairs have error -94 W. A mixed pair would hit a rail. */
	uint32_t cap = galaxy_power_aiclk_limit();

	zassert_between_inclusive(cap, 1040, 1049);
	k_sleep(K_MSEC(100));
	assert_register(changed + 1);
	zassert_equal(galaxy_power_aiclk_limit(), cap);
	zassert_ok(i2c_write(i2c, changed, sizeof(changed), ASIC_ADDR));
	uint32_t repeated_cap = galaxy_power_aiclk_limit();

	zassert_true(repeated_cap < cap);
	k_sleep(K_MSEC(200));
	zassert_ok(i2c_write(i2c, changed, sizeof(changed), ASIC_ADDR));
	uint32_t second_cap = galaxy_power_aiclk_limit();

	zassert_true(second_cap < repeated_cap);

	/* 0x25 still delivers board power and cannot update the Galaxy PI. */
	board_power[3] = crc8(pec_bytes, sizeof(pec_bytes), 0x07, 0, false);
	zassert_ok(i2c_write(i2c, board_power, sizeof(board_power), ASIC_ADDR));
	zassert_equal(GetInputPower(), 0x1234 + bh_chip_info_additional_board_power());
	zassert_equal(galaxy_power_aiclk_limit(), second_cap);
	assert_register(changed + 1);

	k_sleep(K_MSEC(CONFIG_TT_GALAXY_POWER_TIMEOUT_MS / 2));
	assert_register(changed + 1);
	zassert_equal(galaxy_power_aiclk_limit(), second_cap);
	k_sleep(K_MSEC(CONFIG_TT_GALAXY_POWER_TIMEOUT_MS / 2));
	assert_register(changed + 1);
	zassert_equal(galaxy_power_aiclk_limit(), 800);
	zassert_ok(i2c_write(i2c, sample, sizeof(sample), ASIC_ADDR));
	zassert_equal(galaxy_power_aiclk_limit(), 1049);

	/* Zero is a valid field value, and full uint16_t inputs saturate safely. */
	uint8_t min_cap[] = {CMFW_SMBUS_BMC_POWER_LIMIT_WRITE, 4, 0xFF, 0xFF, 0, 0};
	uint8_t max_cap[] = {CMFW_SMBUS_BMC_POWER_LIMIT_WRITE, 4, 0, 0, 0xFF, 0xFF};

	zassert_ok(i2c_write(i2c, min_cap, sizeof(min_cap), ASIC_ADDR));
	assert_register(min_cap + 1);
	zassert_equal(galaxy_power_aiclk_limit(), 800);
	zassert_ok(i2c_write(i2c, max_cap, sizeof(max_cap), ASIC_ADDR));
	assert_register(max_cap + 1);
	zassert_equal(galaxy_power_aiclk_limit(), 1350);
}

ZTEST_SUITE(galaxy_power, NULL, NULL, NULL, NULL, NULL);
