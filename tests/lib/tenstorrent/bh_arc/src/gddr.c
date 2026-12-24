/*
 * Copyright (c) 2024 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/fff.h>

#include <zephyr/drivers/i2c.h>

#include "gddr.h"
#include "noc2axi.h"
#include "reg_mock.h"
static const uint32_t mrisc_tlb = 13U;
static const uint32_t mrisc_msg_reg = ARC_NOC0_BASE_ADDR + (mrisc_tlb << NOC_TLB_LOG_SIZE) +
				      (MRISC_MSG_REGISTER & NOC_TLB_WINDOW_ADDR_MASK);

static uint32_t num_mrisc_msgs;
static uint32_t mrisc_msgs[NUM_GDDR];
uint32_t read_reg_fake_mrisc_busy(uint32_t addr)
{
	if (addr == mrisc_msg_reg) {
		return MRISC_MSG_TYPE_PHY_POWERDOWN;
	}

	return 0;
}

uint32_t read_reg_fake_mrisc_timed_out(uint32_t addr)
{
	if (addr == mrisc_msg_reg) {
		static uint32_t mrisc_msg_read_call_count;

		if (mrisc_msg_read_call_count < NUM_GDDR) {
			mrisc_msg_read_call_count++;
		} else {
			z_impl_sys_clock_tick_set(
				sys_clock_tick_get() +
				k_ms_to_ticks_ceil64(MRISC_POWER_SETTING_TIMEOUT_MS) + 1);
			return MRISC_MSG_TYPE_PHY_POWERDOWN;
		}
	}

	return 0;
}

void write_reg_fake_count_mrisc_msgs(uint32_t addr, uint32_t value)
{
	if (addr == mrisc_msg_reg) {
		if (num_mrisc_msgs < NUM_GDDR) {
			mrisc_msgs[num_mrisc_msgs] = value;
		}
		num_mrisc_msgs++;
	}
}

static uint32_t mrisc_msg_read_count;
static const uint8_t dead_gddr_inst = 2U;

/* mrisc_message() reads each mailbox once, in instance order, before posting. Report a
 * pending message only on the read that belongs to dead_gddr_inst.
 */
uint32_t read_reg_fake_one_mrisc_busy(uint32_t addr)
{
	if (addr == mrisc_msg_reg) {
		if (mrisc_msg_read_count++ == dead_gddr_inst) {
			return MRISC_MSG_TYPE_PHY_POWERDOWN;
		}
	}

	return 0;
}

/**
 * @brief Power setting fails with EBUSY when the MRISC register is busy.
 * @details Makes the message register read as busy and checks set_mrisc_power_setting(true)
 * returns -EBUSY.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_busy_failed)
{
	ReadReg_fake.custom_fake = read_reg_fake_mrisc_busy;
	int32_t ret = set_mrisc_power_setting(true);

	zassert_equal(ret, -EBUSY);
}

/**
 * @brief One unresponsive MRISC does not stop the others getting the message.
 * @details Makes one instance's mailbox read as busy. Checks set_mrisc_power_setting(true) returns
 * -EBUSY, the other instances are still messaged and only the busy one is in the failed mask.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_one_busy_others_messaged)
{
	mrisc_msg_read_count = 0U;
	num_mrisc_msgs = 0U;
	ReadReg_fake.custom_fake = read_reg_fake_one_mrisc_busy;
	WriteReg_fake.custom_fake = write_reg_fake_count_mrisc_msgs;

	int32_t ret = set_mrisc_power_setting(true);

	zexpect_equal(ret, -EBUSY);
	zexpect_equal(num_mrisc_msgs, NUM_GDDR - 1);
	zexpect_equal(get_mrisc_failed_mask(), BIT(dead_gddr_inst));
	num_mrisc_msgs = 0U;
}

/**
 * @brief A known unresponsive MRISC fails only the message it stops responding on.
 * @details Fails the first power setting with -EBUSY. Checks the next one returns 0 while the
 * instance stays in the failed mask and the others are still messaged.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_known_unresponsive_does_not_fail_again)
{
	ReadReg_fake.custom_fake = read_reg_fake_one_mrisc_busy;
	WriteReg_fake.custom_fake = write_reg_fake_count_mrisc_msgs;

	mrisc_msg_read_count = 0U;
	num_mrisc_msgs = 0U;
	zexpect_equal(set_mrisc_power_setting(true), -EBUSY);

	mrisc_msg_read_count = 0U;
	num_mrisc_msgs = 0U;
	zexpect_equal(set_mrisc_power_setting(true), 0);
	/* It is still reported, and the others are still messaged. */
	zexpect_equal(get_mrisc_failed_mask(), BIT(dead_gddr_inst));
	zexpect_equal(num_mrisc_msgs, NUM_GDDR - 1);
	num_mrisc_msgs = 0U;
}

/**
 * @brief Each instance's PHY power state follows what that instance did.
 * @details Powers down with one instance busy so it stays on, then powers every PHY down and back
 * up. Checks the PHY-off mask after each step.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_phy_power_tracked_per_instance)
{
	zexpect_equal(get_mrisc_phy_off_mask(), 0U);

	/* One MRISC misses the powerdown: it stays on, the others go off. */
	mrisc_msg_read_count = 0U;
	ReadReg_fake.custom_fake = read_reg_fake_one_mrisc_busy;
	zexpect_equal(set_mrisc_power_setting(false), -EBUSY);
	zexpect_equal(get_mrisc_phy_off_mask(), GetDramMask() & ~BIT(dead_gddr_inst));

	/* All respond: every PHY is off, then every PHY is on. */
	RESET_FAKE(ReadReg);
	zexpect_equal(set_mrisc_power_setting(false), 0);
	zexpect_equal(get_mrisc_phy_off_mask(), GetDramMask());
	zexpect_equal(set_mrisc_power_setting(true), 0);
	zexpect_equal(get_mrisc_phy_off_mask(), 0U);
}

/**
 * @brief Power setting fails with ETIMEDOUT when MRISC never responds.
 * @details Keeps the message register busy past the timeout and checks
 * set_mrisc_power_setting(true) returns -ETIMEDOUT.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_timed_out)
{
	ReadReg_fake.custom_fake = read_reg_fake_mrisc_timed_out;
	int32_t ret = set_mrisc_power_setting(true);

	zassert_equal(ret, -ETIMEDOUT);
}

/**
 * @brief Powering on sends a PHY wakeup message to every GDDR.
 * @details Checks set_mrisc_power_setting(true) succeeds and writes one wakeup message per GDDR.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_power_on)
{
	WriteReg_fake.custom_fake = write_reg_fake_count_mrisc_msgs;
	int32_t ret = set_mrisc_power_setting(true);

	zexpect_equal(ret, 0);
	zexpect_equal(num_mrisc_msgs, NUM_GDDR);
	zexpect_equal(get_mrisc_failed_mask(), 0U);

	for (uint8_t i = 0U; i < NUM_GDDR; i++) {
		zexpect_equal(mrisc_msgs[i], MRISC_MSG_TYPE_PHY_WAKEUP);
	}
	num_mrisc_msgs = 0U;
}

/**
 * @brief Powering off sends a PHY powerdown message to every GDDR.
 * @details Checks set_mrisc_power_setting(false) succeeds and writes one powerdown message per
 * GDDR.
 * @ingroup tests_bh_arc_gddr
 */
ZTEST(gddr, test_mrisc_power_off)
{
	WriteReg_fake.custom_fake = write_reg_fake_count_mrisc_msgs;
	int32_t ret = set_mrisc_power_setting(false);

	zexpect_equal(ret, 0);
	zexpect_equal(num_mrisc_msgs, NUM_GDDR);

	for (uint8_t i = 0U; i < NUM_GDDR; i++) {
		zexpect_equal(mrisc_msgs[i], MRISC_MSG_TYPE_PHY_POWERDOWN);
	}
	num_mrisc_msgs = 0U;
}

/* gddr.c remembers which MRISCs stopped responding, and one that is already known to be
 * unresponsive no longer fails a message. Run each test from, and leave behind, the state where
 * every MRISC responds, so no test depends on the ones around it.
 */
static void all_mriscs_responding(void *fixture)
{
	ARG_UNUSED(fixture);

	RESET_FAKE(ReadReg);
	RESET_FAKE(WriteReg);
	(void)set_mrisc_power_setting(true);
	RESET_FAKE(ReadReg);
	RESET_FAKE(WriteReg);
}

ZTEST_SUITE(gddr, NULL, NULL, all_mriscs_responding, all_mriscs_responding, NULL);
