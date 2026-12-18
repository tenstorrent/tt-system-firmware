/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <tenstorrent/bh_arc.h>

#include "aiclk_ppm.h"
#include "asic_state.h"
#include "cm2dm_msg.h"
#include "throttler.h"

#define VR_HOT_LIMIT_MHZ  800U
#define VR_HOT_TIMEOUT_MS 4000

static const struct gpio_dt_spec vr_hot = GPIO_DT_SPEC_GET(DT_NODELABEL(vr_hot), gpios);

/* Drive the emulated pin. VR HOT is active low: asserted means the pin is at 0. */
static void set_vr_hot(bool asserted)
{
	zassert_ok(gpio_emul_input_set(vr_hot.port, vr_hot.pin, asserted ? 0 : 1));
}

static bool vr_hot_arb_enabled(void)
{
	return (get_enabled_arb_max_bitmask() & BIT(aiclk_arb_max_vr_hot)) != 0;
}

/* Play the DMC: read and acknowledge every pending CM2DM message.
 * Returns true if one of them was an ASIC reset request.
 */
static bool drain_cm2dm_reset_requested(void)
{
	bool reset_requested = false;

	for (int i = 0; i < kCm2DmMsgCount; i++) {
		cm2dmMessage msg = {0};
		uint8_t size = 0;

		zassert_ok(Cm2DmMsgReqSmbusHandler((uint8_t *)&msg, &size));
		if (msg.msg_id == kCm2DmMsgIdNull) {
			break;
		}

		if (msg.msg_id == kCm2DmMsgIdResetReq && msg.data == kCm2DmResetLevelAsic) {
			reset_requested = true;
		}

		cm2dmAck ack = {.msg_id = msg.msg_id, .seq_num = msg.seq_num};

		zassert_ok(Cm2DmMsgAckSmbusHandler((const uint8_t *)&ack, sizeof(ack)));
	}

	return reset_requested;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* The emulated pin only accepts input values once it is configured as an input */
	InitVrHot();
	set_vr_hot(false);
	UpdateVrHot();
	(void)drain_cm2dm_reset_requested();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	set_vr_hot(false);
	UpdateVrHot();
	(void)drain_cm2dm_reset_requested();
	/* A reset request locks the system down; undo that for the suites that follow */
	set_asic_state(A0State);
}

/**
 * @brief While VR HOT is deasserted, AICLK is not limited and no reset is requested.
 * @details Waits past the reset timeout with the pin deasserted. Checks the VR HOT arbiter stays
 * disabled and no ASIC reset request is sent.
 * @ingroup tests_bh_arc_throttler
 */
ZTEST(throttler, test_vr_hot_deasserted_does_not_limit)
{
	zassert_false(vr_hot_arb_enabled());

	k_msleep(VR_HOT_TIMEOUT_MS + 1000);
	UpdateVrHot();

	zassert_false(vr_hot_arb_enabled());
	zassert_false(drain_cm2dm_reset_requested());
}

/**
 * @brief Asserting VR HOT caps AICLK at 800 MHz until the pin deasserts.
 * @details Requests fmax through the busy arbiter, then asserts the pin. Checks the VR HOT arbiter
 * is the effective max and the target is 800 MHz, and that the target returns to fmax once the pin
 * deasserts.
 * @ingroup tests_bh_arc_throttler
 */
ZTEST(throttler, test_vr_hot_asserted_limits_aiclk)
{
	enum aiclk_arb_max effective_arb = aiclk_arb_max_count;

	/* Ask for full speed so that only a max arbiter can hold the clock back */
	EnableArbMin(aiclk_arb_min_busy, true);
	SetAiclkArbMin(aiclk_arb_min_busy, GetAiclkFmax());

	set_vr_hot(true);
	UpdateVrHot();

	zassert_true(vr_hot_arb_enabled());
	zassert_equal(get_aiclk_effective_arb_max(&effective_arb), VR_HOT_LIMIT_MHZ);
	zassert_equal(effective_arb, aiclk_arb_max_vr_hot);

	CalculateTargAiclk();
	zassert_equal(GetAiclkTarg(), VR_HOT_LIMIT_MHZ);

	/* The limit is lifted as soon as the pin deasserts */
	set_vr_hot(false);
	UpdateVrHot();

	zassert_false(vr_hot_arb_enabled());
	CalculateTargAiclk();
	zassert_equal(GetAiclkTarg(), GetAiclkFmax());

	SetAiclkArbMin(aiclk_arb_min_busy, GetAiclkFmin());
}

/**
 * @brief VR HOT asserted for the full timeout requests one ASIC reset.
 * @details Holds the pin asserted. Checks no reset request is sent just before the 4 second
 * timeout, one is sent just after, and it is not repeated on later passes.
 * @ingroup tests_bh_arc_throttler
 */
ZTEST(throttler, test_vr_hot_sustained_requests_reset)
{
	set_vr_hot(true);
	UpdateVrHot();

	k_msleep(VR_HOT_TIMEOUT_MS - 100);
	UpdateVrHot();
	zassert_false(drain_cm2dm_reset_requested(), "reset requested before the timeout");

	k_msleep(200);
	UpdateVrHot();
	zassert_true(drain_cm2dm_reset_requested(), "no reset request after the timeout");
	zassert_true(vr_hot_arb_enabled());

	/* The request is made once, not on every pass */
	k_msleep(100);
	UpdateVrHot();
	zassert_false(drain_cm2dm_reset_requested(), "reset requested more than once");
}

/**
 * @brief Deasserting VR HOT restarts the reset timeout.
 * @details Asserts the pin for two periods that together exceed the timeout, with a deassert in
 * between. Checks no reset request is sent.
 * @ingroup tests_bh_arc_throttler
 */
ZTEST(throttler, test_vr_hot_deassert_restarts_timeout)
{
	set_vr_hot(true);
	UpdateVrHot();
	k_msleep(VR_HOT_TIMEOUT_MS - 1000);
	UpdateVrHot();

	set_vr_hot(false);
	UpdateVrHot();

	/* Asserted for longer than the timeout in total, but never continuously */
	set_vr_hot(true);
	UpdateVrHot();
	k_msleep(VR_HOT_TIMEOUT_MS - 1000);
	UpdateVrHot();

	zassert_false(drain_cm2dm_reset_requested());
}

ZTEST_SUITE(throttler, NULL, NULL, before, after, NULL);
