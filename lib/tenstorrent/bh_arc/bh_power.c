/*
 * Copyright (c) 2025 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <tenstorrent/bh_power.h>
#include <tenstorrent/smc_msg.h>
#include <tenstorrent/msgqueue.h>

#include <zephyr/logging/log.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/clock_control_tt_bh.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>

#include "noc_init.h"
#include "aiclk_ppm.h"
#include "gddr.h"
#include "bh_reset.h"

LOG_MODULE_REGISTER(power, CONFIG_TT_APP_LOG_LEVEL);
static const struct device *pll4 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pll4));

static bool power_state[BH_POWER_DOMAIN_COUNT] = {
	[BH_POWER_DOMAIN_AICLK] = false,
	[BH_POWER_DOMAIN_MRISC] = true,
	[BH_POWER_DOMAIN_TENSIX] = true,
	[BH_POWER_DOMAIN_L2CPU] = true,
};

int32_t bh_set_l2cpu_enable(bool enable)
{
	int32_t ret = 0;

	if (enable) {
		ret = clock_control_on(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_0);
		ret = clock_control_on(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_1);
		ret = clock_control_on(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_2);
		ret = clock_control_on(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_3);
	} else {
		ret = clock_control_off(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_0);
		ret = clock_control_off(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_1);
		ret = clock_control_off(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_2);
		ret = clock_control_off(
			pll4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_3);
	}

	return ret;
}

int bh_power_state_get(enum bh_power_domain domain, bool *state)
{
	if (domain >= BH_POWER_DOMAIN_COUNT) {
		return -EINVAL;
	}

	*state = power_state[domain];
	return 0;
}

int bh_power_state_set(enum bh_power_domain domain, bool state)
{
	int32_t rc;

	switch (domain) {
	case BH_POWER_DOMAIN_AICLK:
		power_state[BH_POWER_DOMAIN_AICLK] = state;
		aiclk_update_busy();
		return 0;

	case BH_POWER_DOMAIN_TENSIX:
		if (state == power_state[BH_POWER_DOMAIN_TENSIX]) {
			return 0;
		}

		/* We track whether or not the tensix is already clock gated because
		 * we can't send the reset message with the clocks gated. So, only reset the tensix
		 * cores if the tensix is not clock gated.
		 */
		if (!state) {
			bh_soft_reset_all_tensix();
			k_usleep(100);
		}

		rc = set_tensix_enable(state);
		if (rc == 0) {
			power_state[BH_POWER_DOMAIN_TENSIX] = state;
		} else {
			LOG_ERR("Failed to set Tensix enable to %u: %d", state, rc);
		}

		/* Note, if we're turning on the tensixes, we don't take them out of reset,
		 * we just lift the clock gating.
		 */
		return rc;

	case BH_POWER_DOMAIN_L2CPU:
		if (state == power_state[BH_POWER_DOMAIN_L2CPU]) {
			return 0;
		}

		rc = bh_set_l2cpu_enable(state);
		if (rc == 0) {
			power_state[BH_POWER_DOMAIN_L2CPU] = state;
		} else {
			LOG_ERR("Failed to set L2CPU enable to %u: %d", state, rc);
		}
		return rc;

	case BH_POWER_DOMAIN_MRISC: {
		uint32_t target_off_mask = state ? 0U : GetDramMask();

		if (get_mrisc_phy_off_mask() == target_off_mask) {
			return 0;
		}

		rc = set_mrisc_power_setting(state);
		/* This entry is a summary for all GDDR instances: it follows a request
		 * unless an MRISC stopped responding on it. gddr.c tracks the state each
		 * instance reached.
		 */
		if (rc == 0) {
			power_state[BH_POWER_DOMAIN_MRISC] = state;
		}
		/* Failure is not logged here: gddr.c reports an unresponsive MRISC once. */
		return rc;
	}

	default:
		return -EINVAL;
	}
}

/* Apply each valid power flag whose requested state differs from the current state. A domain's
 * entry in power_state[] is only updated when that domain actually changed, so a failed domain
 * keeps reporting its previous state.
 *
 * Returns 0 if every requested domain is at the requested state (already matching or changed
 * successfully), otherwise the first error encountered. The remaining domains are still applied.
 */
static int32_t apply_power_settings(const struct power_setting_rqst *power_setting)
{
	int32_t ret = 0;
	int32_t rc;

	if (power_setting->power_flags_valid > BH_POWER_DOMAIN_AICLK) {
		(void)bh_power_state_set(BH_POWER_DOMAIN_AICLK,
					 power_setting->power_flags_bitfield.max_ai_clk);
	}

	if (power_setting->power_flags_valid > BH_POWER_DOMAIN_TENSIX) {
		rc = bh_power_state_set(BH_POWER_DOMAIN_TENSIX,
					power_setting->power_flags_bitfield.tensix_enable);
		if (rc != 0) {
			ret = (ret != 0) ? ret : rc;
		}
	}

	if (power_setting->power_flags_valid > BH_POWER_DOMAIN_L2CPU) {
		rc = bh_power_state_set(BH_POWER_DOMAIN_L2CPU,
					power_setting->power_flags_bitfield.l2cpu_enable);
		if (rc != 0) {
			ret = (ret != 0) ? ret : rc;
		}
	}

	if (power_setting->power_flags_valid > BH_POWER_DOMAIN_MRISC) {
		rc = bh_power_state_set(BH_POWER_DOMAIN_MRISC,
					power_setting->power_flags_bitfield.mrisc_phy_power);
		if (rc != 0) {
			ret = (ret != 0) ? ret : rc;
		}
	}

	return ret;
}

/** @brief Handles the request to set the power settings
 * @param[in] request The request, of type @ref power_setting_rqst, with command code
 *	@ref TT_SMC_MSG_POWER_SETTING
 * @param[out] response The response to the host. On failure, data[1] holds the bitmask of
 *	GDDR instances whose MRISC is not responding (see @ref get_mrisc_failed_mask).
 * @return 0 for success. 1 for Failure. An MRISC fails the request only when it stops
 *	responding on it; later requests succeed if every other domain and MRISC does, and the
 *	instance stays reported in telemetry.
 */
static uint8_t power_setting_msg_handler(const union request *request, struct response *response)
{
	const struct power_setting_rqst *power_setting = &request->power_setting;
	int32_t ret = apply_power_settings(power_setting);

	LOG_DBG("Power State: GDDR-%u Tensix-%u AICLK-%u, L2CPU-%u",
		power_state[BH_POWER_DOMAIN_MRISC], power_state[BH_POWER_DOMAIN_TENSIX],
		power_state[BH_POWER_DOMAIN_AICLK], power_state[BH_POWER_DOMAIN_L2CPU]);

	if (ret != 0) {
		if (power_setting->power_flags_valid > BH_POWER_DOMAIN_MRISC) {
			response->data[1] = get_mrisc_failed_mask();
		}
		return 1;
	}

	return 0;
}

REGISTER_MESSAGE(TT_SMC_MSG_POWER_SETTING, power_setting_msg_handler);
