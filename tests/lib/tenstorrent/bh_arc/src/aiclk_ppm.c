/*
 * Copyright (c) 2025 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "aiclk_ppm.h"
#include "vf_curve.h"
#include <tenstorrent/msgqueue.h>
#include <tenstorrent/smc_msg.h>
static uint32_t fmax;
static uint32_t fmin;

static void *aiclk_ppm_setup(void)
{
	fmax = GetAiclkFmax();
	fmin = GetAiclkFmin();

	zassert_not_equal(fmin, fmax, "Fmin and Fmax values should not be equal");

	return NULL;
}

static void reset_arb(void *fixture)
{
	(void)fixture;

	/* Reset all arbiter values and disable */
	for (int i = 0; i < aiclk_arb_max_count; i++) {
		SetAiclkArbMax(i, fmax);
		EnableArbMax(i, false);
	}
	for (int i = 0; i < aiclk_arb_min_count; i++) {
		SetAiclkArbMin(i, fmin);
		EnableArbMin(i, false);
	}
}

static void set_busy(bool busy)
{
	union request req = {0};
	struct response rsp = {0};

	req.aiclk_set_speed.command_code =
		busy ? TT_SMC_MSG_AICLK_GO_BUSY : TT_SMC_MSG_AICLK_GO_LONG_IDLE;
	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);
	zexpect_equal(rsp.data[0], 0);
}

static void reinit_arb(void *fixture)
{
	(void)fixture;
	for (int i = 0; i < aiclk_arb_max_count; i++) {
		SetAiclkArbMax(i, fmax);
		EnableArbMax(i, true);
	}
	for (int i = 0; i < aiclk_arb_min_count; i++) {
		SetAiclkArbMin(i, fmin);
		EnableArbMin(i, true);
	}

	set_busy(false);
}

ZTEST(aiclk_ppm, test_no_arb_enabled)
{
	uint32_t targ_freq;

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zassert_equal(
		targ_freq, fmin,
		"Target frequency (%d) should be equal to Fmin (%d) when no arbiters are enabled",
		targ_freq, fmin);
}

ZTEST(aiclk_ppm, test_arb_min_disable_enable)
{
	uint32_t mod_fmin = fmin + 100;
	uint32_t targ_freq;

	/* Increase fmin arbiter */
	/* This should limit target aiclk to modified fmin when arbiter is enabled */
	SetAiclkArbMin(aiclk_arb_min_fmin, mod_fmin);

	EnableArbMin(aiclk_arb_min_fmin, false);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_equal(targ_freq, fmin,
		      "Target frequency (%d) should be equal to Fmin (%d) when "
		      "Fmin arbiter is disabled",
		      targ_freq, fmin);

	EnableArbMin(aiclk_arb_min_fmin, true);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zassert_equal(targ_freq, mod_fmin,
		      "Target frequency (%d) should be equal to modified Fmin (%d) when "
		      "arbiter enabled",
		      targ_freq, mod_fmin);
}

ZTEST(aiclk_ppm, test_arb_max_disable_enable)
{
	uint32_t mod_fmax = (fmin + fmax) / 2;
	uint32_t targ_freq;

	/* Set busy arbiter (aiclk_arb_min_busy = fmax [1400]) */
	/* Set fmax arbiter to value in between fmin and fmax [800] */
	/* This should limit target aiclk to modified fmax when both arbiters are enabled */
	set_busy(true);
	SetAiclkArbMax(aiclk_arb_max_fmax, mod_fmax);

	EnableArbMin(aiclk_arb_min_busy, false);
	EnableArbMax(aiclk_arb_max_fmax, false);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_equal(targ_freq, fmin,
		      "Target frequency (%d) should be equal to Fmin (%d) when "
		      "Fmax arbiter and Busy arbiter is disabled",
		      targ_freq, fmin);

	EnableArbMin(aiclk_arb_min_busy, true);
	EnableArbMax(aiclk_arb_max_fmax, true);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zassert_equal(targ_freq, mod_fmax,
		      "Target frequency (%d) should be equal to modified Fmax (%d) when "
		      "arbiter enabled",
		      targ_freq, mod_fmax);
}

ZTEST(aiclk_ppm, test_arb_freq_clamping)
{
	uint32_t targ_freq;

	/* Try setting min arbiter above fmax */
	SetAiclkArbMin(aiclk_arb_min_fmin, fmax + 100);
	EnableArbMin(aiclk_arb_min_fmin, true);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_true(targ_freq >= fmin && targ_freq <= fmax,
		     "Target frequency (%d) should be clamped within [%d, %d]", targ_freq, fmin,
		     fmax);

	EnableArbMin(aiclk_arb_min_fmin, false);

	/* Try setting max arbiter below fmin */
	SetAiclkArbMax(aiclk_arb_max_fmax, fmin - 100);
	EnableArbMax(aiclk_arb_max_fmax, true);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zassert_true(targ_freq >= fmin && targ_freq <= fmax,
		     "Target frequency (%d) should be clamped within [%d, %d]", targ_freq, fmin,
		     fmax);
}

ZTEST(aiclk_ppm, test_arb_lowest_max)
{
	uint32_t targ_freq;
	uint32_t expected_max;
	enum aiclk_arb_max effective_max_arb;

	/* Set a high min arbiter */

	set_busy(true);
	EnableArbMin(aiclk_arb_min_busy, true);

	/* Set multiple max arbiters to different values */
	SetAiclkArbMax(aiclk_arb_max_fmax, fmax - 100);
	EnableArbMax(aiclk_arb_max_fmax, true);

	SetAiclkArbMax(aiclk_arb_max_vcore_power, fmax - 200);
	EnableArbMax(aiclk_arb_max_vcore_power, true);

	SetAiclkArbMax(aiclk_arb_max_thm, fmax - 150);
	EnableArbMax(aiclk_arb_max_thm, true);

	expected_max = fmax - 200;

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_equal(expected_max, get_aiclk_effective_arb_max(&effective_max_arb));
	zexpect_equal(aiclk_arb_max_vcore_power, effective_max_arb,
		      "Expected VCORE power arbiter (200 MHz reduction) to be effective max");
	zassert_equal(targ_freq, expected_max,
		      "Target frequency (%d) should be equal to lowest max arbiter (%d)", targ_freq,
		      expected_max);
}

ZTEST(aiclk_ppm, test_arb_lowest_max_fractional)
{
	uint32_t targ_freq;
	uint32_t expected_max;
	enum aiclk_arb_max effective_max_arb;

	/* Set a high min arbiter */

	set_busy(true);
	EnableArbMin(aiclk_arb_min_busy, true);

	/* Set multiple max arbiters to different values */
	SetAiclkArbMax(aiclk_arb_max_fmax, fmax - 100);
	EnableArbMax(aiclk_arb_max_fmax, true);

	SetAiclkArbMax(aiclk_arb_max_vcore_power, fmax - 200.1F);
	EnableArbMax(aiclk_arb_max_vcore_power, true);

	SetAiclkArbMax(aiclk_arb_max_thm, fmax - 150);
	EnableArbMax(aiclk_arb_max_thm, true);

	expected_max = (uint32_t)((float)fmax - 200.1F);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_equal(expected_max, get_aiclk_effective_arb_max(&effective_max_arb));
	zexpect_equal(aiclk_arb_max_vcore_power, effective_max_arb,
		      "Expected VCORE power arbiter (200 MHz reduction) to be effective max");
	zassert_equal(targ_freq, expected_max,
		      "Target frequency (%d) should be equal to lowest max arbiter (%d)", targ_freq,
		      expected_max);
}

ZTEST(aiclk_ppm, test_arb_highest_min)
{
	uint32_t targ_freq;
	uint32_t expected_min;
	enum aiclk_arb_min effective_min_arb;

	/* Set multiple min arbiters to different values */
	SetAiclkArbMin(aiclk_arb_min_fmin, fmin + 100);
	EnableArbMin(aiclk_arb_min_fmin, true);

	SetAiclkArbMin(aiclk_arb_min_busy, fmin + 200);
	EnableArbMin(aiclk_arb_min_busy, true);

	expected_min = fmin + 200;

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_equal(expected_min, get_aiclk_effective_arb_min(&effective_min_arb));
	zexpect_equal(aiclk_arb_min_busy, effective_min_arb,
		      "Expected busy arbiter (200 MHz increase) to be effective min");
	zassert_equal(targ_freq, expected_min,
		      "Target frequency (%d) should be equal to highest min arbiter (%d)",
		      targ_freq, expected_min);
}

ZTEST(aiclk_ppm, test_arb_highest_min_fractional)
{
	uint32_t targ_freq;
	uint32_t expected_min;
	enum aiclk_arb_min effective_min_arb;

	/* Set multiple min arbiters to different values */
	SetAiclkArbMin(aiclk_arb_min_fmin, fmin + 100);
	EnableArbMin(aiclk_arb_min_fmin, true);

	SetAiclkArbMin(aiclk_arb_min_busy, fmin + 200.1F);
	EnableArbMin(aiclk_arb_min_busy, true);

	expected_min = (uint32_t)((float)fmin + 200.1F);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zexpect_equal(expected_min, get_aiclk_effective_arb_min(&effective_min_arb));
	zexpect_equal(aiclk_arb_min_busy, effective_min_arb,
		      "Expected busy arbiter (200 MHz increase) to be effective min");
	zassert_equal(targ_freq, expected_min,
		      "Target frequency (%d) should be equal to highest min arbiter (%d)",
		      targ_freq, expected_min);
}
ZTEST(aiclk_ppm, test_max_arb_less_than_fmin)
{
	uint32_t targ_freq;

	/* Set fmax arbiter below fmin */
	SetAiclkArbMax(aiclk_arb_max_fmax, fmin - 100);
	EnableArbMax(aiclk_arb_max_fmax, true);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zassert_equal(
		targ_freq, fmin,
		"Target frequency (%d) should be equal to Fmin (%d) when max arbiter is below Fmin",
		targ_freq, fmin);
}

ZTEST(aiclk_ppm, test_min_arb_greater_than_max_arb)
{
	uint32_t targ_freq;
	uint32_t min_arb_value = fmax - 100;
	uint32_t max_arb_value = fmin + 100;

	/* Set fmin arbiter above fmax arbiter */
	SetAiclkArbMin(aiclk_arb_min_fmin, min_arb_value);
	EnableArbMin(aiclk_arb_min_fmin, true);

	SetAiclkArbMax(aiclk_arb_max_fmax, max_arb_value);
	EnableArbMax(aiclk_arb_max_fmax, true);

	CalculateTargAiclk();
	targ_freq = GetAiclkTarg();

	zassert_equal(targ_freq, max_arb_value,
		      "Target frequency (%d) should be equal to max arbiter value (%d) when min "
		      "arbiter is above max arbiter",
		      targ_freq, fmin);
}

ZTEST(aiclk_ppm, test_enabled_arb_min_bitmask)
{
	uint32_t bitmask;

	/* Initially all arbiters should be disabled (reset_arb) */
	bitmask = get_enabled_arb_min_bitmask();
	zassert_equal(bitmask, 0, "Bitmask should be 0 when all min arbiters are disabled");

	/* Enable aiclk_arb_min_fmin (bit 0) */
	EnableArbMin(aiclk_arb_min_fmin, true);
	bitmask = get_enabled_arb_min_bitmask();
	zassert_equal(bitmask, (1 << aiclk_arb_min_fmin),
		      "Bitmask should have bit %d set when aiclk_arb_min_fmin is enabled",
		      aiclk_arb_min_fmin);

	/* Enable aiclk_arb_min_busy (bit 1) as well */
	EnableArbMin(aiclk_arb_min_busy, true);
	bitmask = get_enabled_arb_min_bitmask();
	zassert_equal(bitmask, (1 << aiclk_arb_min_fmin) | (1 << aiclk_arb_min_busy),
		      "Bitmask should have bits %d and %d set when both arbiters are enabled",
		      aiclk_arb_min_fmin, aiclk_arb_min_busy);

	/* Disable aiclk_arb_min_fmin, only aiclk_arb_min_busy should be set */
	EnableArbMin(aiclk_arb_min_fmin, false);
	bitmask = get_enabled_arb_min_bitmask();
	zassert_equal(bitmask, (1 << aiclk_arb_min_busy),
		      "Bitmask should have only bit %d set when only aiclk_arb_min_busy is enabled",
		      aiclk_arb_min_busy);

	/* Enable all min arbiters */
	for (int i = 0; i < aiclk_arb_min_count; i++) {
		EnableArbMin(i, true);
	}
	bitmask = get_enabled_arb_min_bitmask();
	uint32_t expected_all = (1 << aiclk_arb_min_count) - 1;

	zassert_equal(
		bitmask, expected_all,
		"Bitmask (0x%x) should have all %d bits set (0x%x) when all arbiters are enabled",
		bitmask, aiclk_arb_min_count, expected_all);
}

ZTEST(aiclk_ppm, test_enabled_arb_max_bitmask)
{
	uint32_t bitmask;

	/* Initially all arbiters should be disabled (reset_arb) */
	bitmask = get_enabled_arb_max_bitmask();
	zassert_equal(bitmask, 0, "Bitmask should be 0 when all max arbiters are disabled");

	/* Enable aiclk_arb_max_fmax (bit 0) */
	EnableArbMax(aiclk_arb_max_fmax, true);
	bitmask = get_enabled_arb_max_bitmask();
	zassert_equal(bitmask, (1 << aiclk_arb_max_fmax),
		      "Bitmask should have bit %d set when aiclk_arb_max_fmax is enabled",
		      aiclk_arb_max_fmax);

	/* Enable aiclk_arb_max_vcore_power and aiclk_arb_max_thm as well */
	EnableArbMax(aiclk_arb_max_vcore_power, true);
	EnableArbMax(aiclk_arb_max_thm, true);
	bitmask = get_enabled_arb_max_bitmask();
	uint32_t expected = (1 << aiclk_arb_max_fmax) | (1 << aiclk_arb_max_vcore_power) |
			    (1 << aiclk_arb_max_thm);
	zassert_equal(bitmask, expected,
		      "Bitmask (0x%x) should have bits %d, %d, and %d set (0x%x)", bitmask,
		      aiclk_arb_max_fmax, aiclk_arb_max_vcore_power, aiclk_arb_max_thm, expected);

	/* Disable aiclk_arb_max_vcore_power */
	EnableArbMax(aiclk_arb_max_vcore_power, false);
	bitmask = get_enabled_arb_max_bitmask();
	expected = (1 << aiclk_arb_max_fmax) | (1 << aiclk_arb_max_thm);
	zassert_equal(bitmask, expected,
		      "Bitmask (0x%x) should have only bits %d and %d set (0x%x) after disabling "
		      "VCORE power",
		      bitmask, aiclk_arb_max_fmax, aiclk_arb_max_thm, expected);

	/* Enable all max arbiters */
	for (int i = 0; i < aiclk_arb_max_count; i++) {
		EnableArbMax(i, true);
	}
	bitmask = get_enabled_arb_max_bitmask();
	uint32_t expected_all = (1 << aiclk_arb_max_count) - 1;

	zassert_equal(
		bitmask, expected_all,
		"Bitmask (0x%x) should have all %d bits set (0x%x) when all arbiters are enabled",
		bitmask, aiclk_arb_max_count, expected_all);
}

ZTEST(aiclk_ppm, test_arb_bitmask_independent)
{
	uint32_t min_bitmask, max_bitmask;

	/* Enable some min and max arbiters independently and verify they don't interfere */
	EnableArbMin(aiclk_arb_min_fmin, true);
	EnableArbMax(aiclk_arb_max_vcore_power, true);
	EnableArbMax(aiclk_arb_max_thm, true);

	min_bitmask = get_enabled_arb_min_bitmask();
	max_bitmask = get_enabled_arb_max_bitmask();

	zassert_equal(min_bitmask, (1 << aiclk_arb_min_fmin),
		      "Min bitmask should only reflect min arbiters");
	zassert_equal(max_bitmask, (1 << aiclk_arb_max_vcore_power) | (1 << aiclk_arb_max_thm),
		      "Max bitmask should only reflect max arbiters");
}

static void send_set_host_fmax(uint32_t freq, uint8_t restore_default, uint8_t *status_out)
{
	union request req = {0};
	struct response rsp = {0};

	req.set_asic_host_fmax.command_code = TT_SMC_MSG_SET_ASIC_HOST_FMAX;
	req.set_asic_host_fmax.asic_fmax = freq;
	req.set_asic_host_fmax.restore_default = restore_default;
	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);
	if (status_out != NULL) {
		*status_out = rsp.data[0];
	}
}

ZTEST(aiclk_ppm, test_set_host_fmax_valid)
{
	uint8_t status;
	uint32_t new_fmax = 1000; /* MHz, within [AICLK_FMAX_MIN, AICLK_FMAX_MAX] */
	enum aiclk_arb_max effective_arb;
	uint32_t effective_max;

	send_set_host_fmax(new_fmax, 0, &status);
	zassert_equal(status, 0, "Expected success for valid fmax");

	effective_max = get_aiclk_effective_arb_max(&effective_arb);
	zassert_equal(effective_max, new_fmax,
		      "Effective arb max (%d) should reflect new host fmax (%d)", effective_max,
		      new_fmax);
	zassert_equal(effective_arb, aiclk_arb_max_host_fmax,
		      "Effective arbiter should be aiclk_arb_max_host_fmax");
}

ZTEST(aiclk_ppm, test_set_host_fmax_restore_default)
{
	uint8_t status;
	uint32_t bitmask;

	/* First set a host fmax limit */
	send_set_host_fmax(1000, 0, &status);
	zassert_equal(status, 0);

	/* Then restore to default */
	send_set_host_fmax(0, 1, &status);
	zassert_equal(status, 0, "Expected success for restore_default");

	/* Verify the host fmax arbiter is disabled */
	bitmask = get_enabled_arb_max_bitmask();
	zassert_equal(bitmask & (1 << aiclk_arb_max_host_fmax), 0,
		      "host fmax arbiter should be disabled after restore_default");
}

ZTEST(aiclk_ppm, test_set_host_fmax_out_of_range_high)
{
	uint8_t status;

	send_set_host_fmax(9999, 0, &status);
	zassert_not_equal(status, 0, "Expected error for out-of-range fmax (too high)");
}

ZTEST(aiclk_ppm, test_set_host_fmax_out_of_range_low)
{
	uint8_t status;

	send_set_host_fmax(100, 0, &status);
	zassert_not_equal(status, 0, "Expected error for out-of-range fmax (too low)");
}

/* Smallest integer voltage (mV) that is >= the VF curve voltage at the given frequency */
static uint32_t vf_voltage_ceil(uint32_t freq)
{
	float v = VFCurve(freq);
	uint32_t mv = (uint32_t)v;

	return ((float)mv < v) ? mv + 1 : mv;
}

/*
 * GetMaxAiclkForVoltage() returns the highest frequency in [fmin, fmax] whose VF curve voltage
 * does not exceed the given voltage.
 */
static void check_max_aiclk_for_voltage(uint32_t voltage)
{
	uint32_t freq = GetMaxAiclkForVoltage(voltage);

	zassert_true(freq >= fmin - 1 && freq <= fmax, "Freq (%u) out of range for %u mV", freq,
		     voltage);

	if (freq >= fmin) {
		zassert_true(VFCurve(freq) <= voltage, "VFCurve(%u)=%f exceeds %u mV", freq,
			     (double)VFCurve(freq), voltage);
	}
	if (freq < fmax) {
		zassert_true(VFCurve(freq + 1) > voltage,
			     "Freq (%u) is not the max for %u mV: VFCurve(%u)=%f", freq, voltage,
			     freq + 1, (double)VFCurve(freq + 1));
	}
}

/**
 * @brief Checks that GetMaxAiclkForVoltage() returns fmax when the voltage allows it.
 * @details Asserts that a voltage equal to, above, and far above VFCurve(fmax) all return fmax.
 * @ingroup tests_bh_arc
 */
ZTEST(aiclk_ppm, test_max_aiclk_for_voltage_at_fmax)
{
	/* A voltage at or above the VF curve at fmax should return fmax */
	uint32_t v_fmax = vf_voltage_ceil(fmax);

	zassert_equal(GetMaxAiclkForVoltage(v_fmax), fmax);
	zassert_equal(GetMaxAiclkForVoltage(v_fmax + 100), fmax);
	zassert_equal(GetMaxAiclkForVoltage(UINT16_MAX), fmax);
}

/**
 * @brief Checks GetMaxAiclkForVoltage() at the voltage of the fmin VF curve point.
 * @details Asserts that the result is within [fmin, fmax] and is the highest frequency not
 * exceeding the voltage.
 * @ingroup tests_bh_arc
 */
ZTEST(aiclk_ppm, test_max_aiclk_for_voltage_at_fmin)
{
	/* A voltage exactly at the VF curve at fmin should return fmin or slightly above */
	uint32_t v_fmin = vf_voltage_ceil(fmin);
	uint32_t freq = GetMaxAiclkForVoltage(v_fmin);

	zassert_true(freq >= fmin && freq <= fmax, "Freq (%u) out of range", freq);
	check_max_aiclk_for_voltage(v_fmin);
}

/**
 * @brief Checks GetMaxAiclkForVoltage() for mid-range voltages.
 * @details For voltages derived from VFCurve() at frequencies between fmin and fmax, asserts that
 * the result is at least the source frequency and is the highest frequency whose VF curve
 * voltage does not exceed the voltage.
 * @ingroup tests_bh_arc
 */
ZTEST(aiclk_ppm, test_max_aiclk_for_voltage_midrange)
{
	uint32_t step = (fmax - fmin) / 8;

	for (uint32_t f = fmin + step; f < fmax; f += step) {
		uint32_t voltage = vf_voltage_ceil(f);

		check_max_aiclk_for_voltage(voltage);
		/* The returned frequency must be at least the one the voltage was derived from */
		zassert_true(GetMaxAiclkForVoltage(voltage) >= f,
			     "Max freq for %u mV should be >= %u", voltage, f);
	}
}

/**
 * @brief Checks that GetMaxAiclkForVoltage() never decreases as voltage increases.
 * @details Sweeps voltage from VFCurve(fmin) to VFCurve(fmax) in 5 mV steps and asserts that the
 * returned frequency is non-decreasing.
 * @ingroup tests_bh_arc
 */
ZTEST(aiclk_ppm, test_max_aiclk_for_voltage_monotonic)
{
	uint32_t v_lo = (uint32_t)VFCurve(fmin);
	uint32_t v_hi = vf_voltage_ceil(fmax);
	uint32_t prev = 0;

	for (uint32_t v = v_lo; v <= v_hi; v += 5) {
		uint32_t freq = GetMaxAiclkForVoltage(v);

		zassert_true(freq >= prev, "Freq (%u) for %u mV decreased from %u", freq, v, prev);
		prev = freq;
	}
}

/**
 * @brief Checks the documented below-fmin limitation of GetMaxAiclkForVoltage().
 * @details Asserts that a voltage too low for fmin returns fmin - 1.
 * @ingroup tests_bh_arc
 */
ZTEST(aiclk_ppm, test_max_aiclk_for_voltage_below_fmin)
{
	/* Documented limitation: if the voltage is below VFCurve(fmin), result is fmin - 1 */
	zassert_equal(GetMaxAiclkForVoltage(0), fmin - 1);
}

ZTEST(aiclk_ppm, test_msg_type_force_aiclk)
{
	union request req = {0};
	struct response rsp = {0};

	req.force_aiclk.command_code = TT_SMC_MSG_FORCE_AICLK;
	req.force_aiclk.forced_freq = 1000;

	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);

	zassert_equal(rsp.data[0], 0);

	/* Disable forcing */
	req = (union request){0};
	rsp = (struct response){0};

	req.force_aiclk.command_code = TT_SMC_MSG_FORCE_AICLK;
	req.force_aiclk.forced_freq = 0;

	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);

	zassert_equal(rsp.data[0], 0);
}

ZTEST(aiclk_ppm, test_msg_type_get_aiclk)
{
	union request req = {0};
	struct response rsp = {0};

	req.get_aiclk.command_code = TT_SMC_MSG_GET_AICLK;

	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);

	zassert_equal(rsp.data[0], 0);
	/* data[1] = current AICLK, data[2] = clock mode; just verify non-failure */
	zassert_true(rsp.data[2] >= 1 && rsp.data[2] <= 3, "Clock mode (%d) should be 1, 2, or 3",
		     rsp.data[2]);
}

ZTEST(aiclk_ppm, test_msg_type_aisweep_start_stop)
{
	union request req = {0};
	struct response rsp = {0};

	/* Start sweep with valid range */
	req.aisweep.command_code = TT_SMC_MSG_AISWEEP_START;
	req.aisweep.sweep_low = fmin;
	req.aisweep.sweep_high = fmax;

	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);

	zassert_equal(rsp.data[0], 0);

	/* Stop sweep */
	req = (union request){0};
	rsp = (struct response){0};

	req.aisweep.command_code = TT_SMC_MSG_AISWEEP_STOP;

	msgqueue_request_push(0, &req);
	process_message_queues();
	msgqueue_response_pop(0, &rsp);

	zassert_equal(rsp.data[0], 0);
}

ZTEST_SUITE(aiclk_ppm, NULL, aiclk_ppm_setup, reset_arb, NULL, reinit_arb);
