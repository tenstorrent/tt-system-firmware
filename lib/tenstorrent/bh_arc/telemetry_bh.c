/*
 * Copyright (c) 2024 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Blackhole telemetry table (tag N lives at offset N) and slot lookup are built
 * unconditionally so the common accessors work in SMC recovery.
 *
 * The collection of dynamic telemetry (clocks, GDDR, ETH, power, fan, ...) and
 * one-time population of the static values depend on the SPI firmware tables and
 * many mission-only subsystems, so that code is compiled only when
 * CONFIG_BH_FWTABLE is set (mission firmware, not recovery).
 */

#include "telemetry.h"
#include "telemetry_platform.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/logging/log.h>

#ifdef CONFIG_BH_FWTABLE
#include "aiclk_ppm.h"
#include "cat.h"
#include "cm2dm_msg.h"
#include "device_events.h"
#include "fan_ctrl.h"
#include "functional_efuse.h"
#include "harvesting.h"
#include "reg.h"
#include "regulator.h"
#include "status_reg.h"
#include "throttler.h"
#include "telemetry_internal.h"
#include "gddr.h"
#include "eth.h"

#include <string.h>

#include <tenstorrent/post_code.h>
#include <tenstorrent/smbus_target.h>
#include <zephyr/drivers/misc/bh_fwtable.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control/clock_control_tt_bh.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/init.h>
#endif

LOG_MODULE_DECLARE(telemetry, CONFIG_TT_APP_LOG_LEVEL);

/* Telemetry tags are at offset `tag` in the telemetry buffer */
#define TELEM_OFFSET(tag) (tag)

/**
 * @defgroup telemetry_table Telemetry Table
 * @ingroup telemetry
 * @brief Telemetry data structures and functions.
 * @{
 */

/**
 * @brief Represents an entry in the telemetry table.
 */
struct telemetry_entry {
	/**
	 * @brief The tag identifier for the telemetry entry.
	 */
	uint16_t tag;

	/**
	 * @brief The offset of the telemetry data in the table.
	 */
	uint16_t offset;
};

/**
 * @brief Represents the telemetry table containing telemetry data and metadata.
 */
struct telemetry_table {
	/**
	 * @brief The version of the telemetry table.
	 */
	uint32_t version;

	/**
	 * @brief The number of entries in the telemetry table.
	 */
	uint32_t entry_count;

	/**
	 * @brief The table mapping telemetry tags to their offsets.
	 */
	struct telemetry_entry tag_table[TAG_COUNT];

	/**
	 * @brief The telemetry data corresponding to the tags.
	 */
	uint32_t telemetry[TAG_COUNT];
};

/* clang-format off */
static struct telemetry_table telemetry_table = {
	.tag_table = {
		[0] = {TAG_BOARD_ID_HIGH, TELEM_OFFSET(TAG_BOARD_ID_HIGH)},
		[1] = {TAG_BOARD_ID_LOW, TELEM_OFFSET(TAG_BOARD_ID_LOW)},
		[3] = {TAG_HARVESTING_STATE, TELEM_OFFSET(TAG_HARVESTING_STATE)},
		[4] = {TAG_UPDATE_TELEM_SPEED, TELEM_OFFSET(TAG_UPDATE_TELEM_SPEED)},
		[5] = {TAG_VCORE, TELEM_OFFSET(TAG_VCORE)},
		[6] = {TAG_VCORE_POWER, TELEM_OFFSET(TAG_VCORE_POWER)},
		[7] = {TAG_TDC, TELEM_OFFSET(TAG_TDC)},
		[8] = {TAG_VDD_LIMITS, TELEM_OFFSET(TAG_VDD_LIMITS)},
		[9] = {TAG_THM_LIMIT_SHUTDOWN, TELEM_OFFSET(TAG_THM_LIMIT_SHUTDOWN)},
		[10] = {TAG_ASIC_TEMPERATURE, TELEM_OFFSET(TAG_ASIC_TEMPERATURE)},
		[11] = {TAG_VREG_TEMPERATURE, TELEM_OFFSET(TAG_VREG_TEMPERATURE)},
		[12] = {TAG_BOARD_TEMPERATURE, TELEM_OFFSET(TAG_BOARD_TEMPERATURE)},
		[13] = {TAG_AICLK, TELEM_OFFSET(TAG_AICLK)},
		[14] = {TAG_AXICLK, TELEM_OFFSET(TAG_AXICLK)},
		[15] = {TAG_ARCCLK, TELEM_OFFSET(TAG_ARCCLK)},
		[16] = {TAG_L2CPUCLK0, TELEM_OFFSET(TAG_L2CPUCLK0)},
		[17] = {TAG_L2CPUCLK1, TELEM_OFFSET(TAG_L2CPUCLK1)},
		[18] = {TAG_L2CPUCLK2, TELEM_OFFSET(TAG_L2CPUCLK2)},
		[19] = {TAG_L2CPUCLK3, TELEM_OFFSET(TAG_L2CPUCLK3)},
		[20] = {TAG_ETH_LIVE_STATUS, TELEM_OFFSET(TAG_ETH_LIVE_STATUS)},
		[21] = {TAG_GDDR_STATUS, TELEM_OFFSET(TAG_GDDR_STATUS)},
		[22] = {TAG_GDDR_SPEED, TELEM_OFFSET(TAG_GDDR_SPEED)},
		[23] = {TAG_ETH_FW_VERSION, TELEM_OFFSET(TAG_ETH_FW_VERSION)},
		[24] = {TAG_GDDR_FW_VERSION, TELEM_OFFSET(TAG_GDDR_FW_VERSION)},
		[25] = {TAG_DM_APP_FW_VERSION, TELEM_OFFSET(TAG_DM_APP_FW_VERSION)},
		[26] = {TAG_DM_BL_FW_VERSION, TELEM_OFFSET(TAG_DM_BL_FW_VERSION)},
		[27] = {TAG_FLASH_BUNDLE_VERSION, TELEM_OFFSET(TAG_FLASH_BUNDLE_VERSION)},
		[28] = {TAG_CM_FW_VERSION, TELEM_OFFSET(TAG_CM_FW_VERSION)},
		[29] = {TAG_L2CPU_FW_VERSION, TELEM_OFFSET(TAG_L2CPU_FW_VERSION)},
		[30] = {TAG_FAN_SPEED, TELEM_OFFSET(TAG_FAN_SPEED)},
		[31] = {TAG_TIMER_HEARTBEAT, TELEM_OFFSET(TAG_TIMER_HEARTBEAT)},
		[32] = {TAG_ENABLED_TENSIX_COL, TELEM_OFFSET(TAG_ENABLED_TENSIX_COL)},
		[33] = {TAG_ENABLED_ETH, TELEM_OFFSET(TAG_ENABLED_ETH)},
		[34] = {TAG_ENABLED_GDDR, TELEM_OFFSET(TAG_ENABLED_GDDR)},
		[35] = {TAG_ENABLED_L2CPU, TELEM_OFFSET(TAG_ENABLED_L2CPU)},
		[36] = {TAG_PCIE_USAGE, TELEM_OFFSET(TAG_PCIE_USAGE)},
		[37] = {TAG_NOC_TRANSLATION, TELEM_OFFSET(TAG_NOC_TRANSLATION)},
		[38] = {TAG_FAN_RPM, TELEM_OFFSET(TAG_FAN_RPM)},
		[39] = {TAG_GDDR_0_1_TEMP, TELEM_OFFSET(TAG_GDDR_0_1_TEMP)},
		[40] = {TAG_GDDR_2_3_TEMP, TELEM_OFFSET(TAG_GDDR_2_3_TEMP)},
		[41] = {TAG_GDDR_4_5_TEMP, TELEM_OFFSET(TAG_GDDR_4_5_TEMP)},
		[42] = {TAG_GDDR_6_7_TEMP, TELEM_OFFSET(TAG_GDDR_6_7_TEMP)},
		[43] = {TAG_GDDR_0_1_CORR_ERRS, TELEM_OFFSET(TAG_GDDR_0_1_CORR_ERRS)},
		[44] = {TAG_GDDR_2_3_CORR_ERRS, TELEM_OFFSET(TAG_GDDR_2_3_CORR_ERRS)},
		[45] = {TAG_GDDR_4_5_CORR_ERRS, TELEM_OFFSET(TAG_GDDR_4_5_CORR_ERRS)},
		[46] = {TAG_GDDR_6_7_CORR_ERRS, TELEM_OFFSET(TAG_GDDR_6_7_CORR_ERRS)},
		[47] = {TAG_GDDR_UNCORR_ERRS, TELEM_OFFSET(TAG_GDDR_UNCORR_ERRS)},
		[48] = {TAG_MAX_GDDR_TEMP, TELEM_OFFSET(TAG_MAX_GDDR_TEMP)},
		[49] = {TAG_ASIC_LOCATION, TELEM_OFFSET(TAG_ASIC_LOCATION)},
		[50] = {TAG_BOARD_POWER_LIMIT, TELEM_OFFSET(TAG_BOARD_POWER_LIMIT)},
		[51] = {TAG_INPUT_POWER, TELEM_OFFSET(TAG_INPUT_POWER)},
		[52] = {TAG_ASIC_ID_HIGH, TELEM_OFFSET(TAG_ASIC_ID_HIGH)},
		[53] = {TAG_ASIC_ID_LOW, TELEM_OFFSET(TAG_ASIC_ID_LOW)},
		[54] = {TAG_THERM_TRIP_COUNT, TELEM_OFFSET(TAG_THERM_TRIP_COUNT)},
		[55] = {TAG_TELEM_ENUM_COUNT, TELEM_OFFSET(TAG_TELEM_ENUM_COUNT)},
		[56] = {TAG_AICLK_LIMIT_MAX, TELEM_OFFSET(TAG_AICLK_LIMIT_MAX)},
		[57] = {TAG_TDC_LIMIT_MAX, TELEM_OFFSET(TAG_TDC_LIMIT_MAX)},
		[58] = {TAG_THM_LIMIT_THROTTLE, TELEM_OFFSET(TAG_THM_LIMIT_THROTTLE)},
		[59] = {TAG_VCORE_POWER_LIMIT_MAX, TELEM_OFFSET(TAG_VCORE_POWER_LIMIT_MAX)},
		[60] = {TAG_AICLK_ARB_MIN, TELEM_OFFSET(TAG_AICLK_ARB_MIN)},
		[61] = {TAG_AICLK_ARB_MAX, TELEM_OFFSET(TAG_AICLK_ARB_MAX)},
		[62] = {TAG_ENABLED_MIN_ARB, TELEM_OFFSET(TAG_ENABLED_MIN_ARB)},
		[63] = {TAG_ENABLED_MAX_ARB, TELEM_OFFSET(TAG_ENABLED_MAX_ARB)},
		[64] = {TAG_AICLK_PPM_INFO, TELEM_OFFSET(TAG_AICLK_PPM_INFO)},
		[65] = {TAG_HOST_AICLK_LIMIT, TELEM_OFFSET(TAG_HOST_AICLK_LIMIT)},
		[66] = {TAG_SMBUS_ERRORS, TELEM_OFFSET(TAG_SMBUS_ERRORS)},
		[67] = {TAG_GDDR_MRISC_NOC2AXI_PORT, TELEM_OFFSET(TAG_GDDR_MRISC_NOC2AXI_PORT)},
		[68] = {TAG_GDDR_WEST_IO_POWER, TELEM_OFFSET(TAG_GDDR_WEST_IO_POWER)},
		[69] = {TAG_GDDR_EAST_IO_POWER, TELEM_OFFSET(TAG_GDDR_EAST_IO_POWER)},
		[70] = {TAG_KERNEL_THROTTLER, TELEM_OFFSET(TAG_KERNEL_THROTTLER)},
		[71] = {TAG_NOP_START_COUNT, TELEM_OFFSET(TAG_NOP_START_COUNT)},
		[72] = {TAG_NOP_ON_DURATION, TELEM_OFFSET(TAG_NOP_ON_DURATION)},
		[73] = {TAG_FW_CAPABILITIES_0, TELEM_OFFSET(TAG_FW_CAPABILITIES_0)},
		[74] = {TAG_FW_ACTIVE_CONFIG_0, TELEM_OFFSET(TAG_FW_ACTIVE_CONFIG_0)},
		[75] = {TAG_FLASH_JEDEC_ID, TELEM_OFFSET(TAG_FLASH_JEDEC_ID)},
		[76] = {TAG_CCFGOVR_STATE, TELEM_OFFSET(TAG_CCFGOVR_STATE)},
		[77] = {TAG_CCFGOVR_SEQ, TELEM_OFFSET(TAG_CCFGOVR_SEQ)},
		[78] = {TAG_BOARD_ID_EXT_HIGH, TELEM_OFFSET(TAG_BOARD_ID_EXT_HIGH)},
		[79] = {TAG_BOARD_ID_EXT_MIDDLE, TELEM_OFFSET(TAG_BOARD_ID_EXT_MIDDLE)},
		[80] = {TAG_BOARD_ID_EXT_LOW, TELEM_OFFSET(TAG_BOARD_ID_EXT_LOW)},
		[81] = {TAG_EVENT_RING_ADDR, TELEM_OFFSET(TAG_EVENT_RING_ADDR)},
		[82] = {TAG_GDDR_MRISC_TRANSLATED_ROW,
			TELEM_OFFSET(TAG_GDDR_MRISC_TRANSLATED_ROW)},
		[83] = {TAG_EFUSE_HARVESTED_TENSIX_COL,
			TELEM_OFFSET(TAG_EFUSE_HARVESTED_TENSIX_COL)},
		[84] = {TAG_EFUSE_HARVESTED_GDDR, TELEM_OFFSET(TAG_EFUSE_HARVESTED_GDDR)},
		[85] = {TAG_EFUSE_HARVESTED_ETH, TELEM_OFFSET(TAG_EFUSE_HARVESTED_ETH)},
		[86] = {TAG_EFUSE_HARVESTED_L2CPU, TELEM_OFFSET(TAG_EFUSE_HARVESTED_L2CPU)},
		[87] = {TAG_GDDR_MRISC_UNRESPONSIVE, TELEM_OFFSET(TAG_GDDR_MRISC_UNRESPONSIVE)},
		[88] = {TAG_SUBSTRATE_VERSION, TELEM_OFFSET(TAG_SUBSTRATE_VERSION)},
		[89] = {TAG_GDDR_0_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_0_CA_EYE_AREA)},
		[90] = {TAG_GDDR_1_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_1_CA_EYE_AREA)},
		[91] = {TAG_GDDR_2_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_2_CA_EYE_AREA)},
		[92] = {TAG_GDDR_3_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_3_CA_EYE_AREA)},
		[93] = {TAG_GDDR_4_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_4_CA_EYE_AREA)},
		[94] = {TAG_GDDR_5_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_5_CA_EYE_AREA)},
		[95] = {TAG_GDDR_6_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_6_CA_EYE_AREA)},
		[96] = {TAG_GDDR_7_CA_EYE_AREA, TELEM_OFFSET(TAG_GDDR_7_CA_EYE_AREA)},
		[97] = {TAG_GDDR_CA_CENTER_STATUS, TELEM_OFFSET(TAG_GDDR_CA_CENTER_STATUS)},
		[98] = {TAG_GDDR_CA_CENTER_FLAGS, TELEM_OFFSET(TAG_GDDR_CA_CENTER_FLAGS)},
		[99] = {TAG_GDDR_CA_VREFC_CH0, TELEM_OFFSET(TAG_GDDR_CA_VREFC_CH0)},
		[100] = {TAG_GDDR_CA_VREFC_CH1, TELEM_OFFSET(TAG_GDDR_CA_VREFC_CH1)},
		[101] = {TAG_GDDR_0_1_CA_PHASE, TELEM_OFFSET(TAG_GDDR_0_1_CA_PHASE)},
		[102] = {TAG_GDDR_2_3_CA_PHASE, TELEM_OFFSET(TAG_GDDR_2_3_CA_PHASE)},
		[103] = {TAG_GDDR_4_5_CA_PHASE, TELEM_OFFSET(TAG_GDDR_4_5_CA_PHASE)},
		[104] = {TAG_GDDR_6_7_CA_PHASE, TELEM_OFFSET(TAG_GDDR_6_7_CA_PHASE)},
		[105] = {TAG_GDDR_0_1_CA_DRV_TERM, TELEM_OFFSET(TAG_GDDR_0_1_CA_DRV_TERM)},
		[106] = {TAG_GDDR_2_3_CA_DRV_TERM, TELEM_OFFSET(TAG_GDDR_2_3_CA_DRV_TERM)},
		[107] = {TAG_GDDR_4_5_CA_DRV_TERM, TELEM_OFFSET(TAG_GDDR_4_5_CA_DRV_TERM)},
		[108] = {TAG_GDDR_6_7_CA_DRV_TERM, TELEM_OFFSET(TAG_GDDR_6_7_CA_DRV_TERM)},
	},
};
/* clang-format on */

/**
 * @brief Pointer to the telemetry data buffer.
 *
 * This buffer contains dynamically updated telemetry values. The address of this buffer
 * is published in the @ref TELEMETRY_DATA_REG_ADDR register.
 */
static uint32_t *telemetry = &telemetry_table.telemetry[0];

int telemetry_platform_slot(uint16_t tag)
{
	return tag < TAG_COUNT ? (int)TELEM_OFFSET(tag) : -1;
}

uint32_t *telemetry_platform_data(void)
{
	return telemetry;
}

#ifdef CONFIG_BH_FWTABLE
static const struct device *const fwtable_dev = DEVICE_DT_GET(DT_NODELABEL(fwtable));
static const struct device *const pll_dev_0 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pll0));
static const struct device *const pll_dev_1 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pll1));
static const struct device *const pll_dev_4 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pll4));
static const struct device *const smbus_target_dev =
	DEVICE_DT_GET_OR_NULL(DT_NODELABEL(smbus_target0));

static void UpdateEthTelemetry(void)
{
	/* ETH live status lower 16 bits: heartbeat status,
	 * upper 16 bits: live link status (1 = link up, 0 = link down)
	 */
	uint32_t heartbeat_status = GetEthHeartbeatStatus(0);
	uint32_t link_status = GetEthLinkStatus(0);

	telemetry[TAG_ETH_LIVE_STATUS] = (link_status << 16) | (heartbeat_status & 0xFFFF);
}

static void UpdateGddrTelemetry(void)
{
	uint32_t corr_errs[NUM_GDDR / 2] = {0};
	uint32_t uncorr_errs = 0;
	uint32_t status = 0;
	uint32_t speed = telemetry[TAG_GDDR_SPEED];
	uint32_t ca_eye_area[NUM_GDDR] = {0};
	uint32_t ca_center_status = 0;
	uint32_t ca_center_flags = 0;
	uint32_t ca_vrefc[2] = {0};
	uint32_t ca_phase[NUM_GDDR / 2] = {0};
	uint32_t ca_drv_term[NUM_GDDR / 2] = {0};

	const uint32_t dram_mask = GetDramMask();

	for (int i = 0; i < NUM_GDDR; i++) {
		gddr_telemetry_table_t gddr_telemetry;
		/* Harvested or masked instances should read 0b00 for status. */
		if (IS_BIT_SET(dram_mask, i)) {
			if (read_gddr_telemetry_table(i, &gddr_telemetry) < 0) {
				LOG_WRN_ONCE("Failed to read GDDR telemetry table while "
					     "updating telemetry");
				continue;
			}
			status |= (gddr_telemetry.training_complete << (i * 2)) |
				  (gddr_telemetry.gddr_error << (i * 2 + 1));

			int shift_val = (i % 2) * 16;

			/* GDDR_x_y_CORR_ERRS:
			 * [31:24] GDDR y Corrected Write EDC errors
			 * [23:16] GDDR y Corrected Read EDC Errors
			 * [15:8]  GDDR x Corrected Write EDC errors
			 * [7:0]   GDDR y Corrected Read EDC Errors
			 */
			corr_errs[i / 2] |=
				((gddr_telemetry.corr_edc_wr_errors & 0xff) << (8 + shift_val)) |
				((gddr_telemetry.corr_edc_rd_errors & 0xff) << shift_val);

			/* GDDR_UNCORR_ERRS:
			 * [0]  GDDR 0 Uncorrected Read EDC error
			 * [1]  GDDR 0 Uncorrected Write EDC error
			 * [2]  GDDR 1 Uncorrected Read EDC error
			 * ...
			 * [15] GDDR 7 Uncorrected Write EDC error
			 */
			uncorr_errs |= (gddr_telemetry.uncorr_edc_rd_error << (i * 2)) |
				       (gddr_telemetry.uncorr_edc_wr_error << (i * 2 + 1));
			speed = gddr_telemetry.dram_speed;

			/* The CA centering fields only exist from table v4 and are only final once
			 * MRISC has finished training. read_gddr_telemetry_table() zeroes them for
			 * older tables and MRISC zeroes the table at boot, so every field below is
			 * only real when the center status is non-zero.
			 */
			const gddr_telemetry_table_t *t = &gddr_telemetry;

			if (t->training_complete && t->ca_center_status != 0) {
				const uint32_t nib = i * 4;
				const uint32_t area_b = t->ca_center_area_ch1;
				const uint32_t phase_b = (uint8_t)t->ca_phase_offset_ch1;
				const uint32_t term = t->ca_termination_offset & 0x3;

				ca_eye_area[i] = (area_b << 16) | t->ca_center_area_ch0;
				ca_center_status |= (uint32_t)(t->ca_center_status & 0xF) << nib;
				ca_center_flags |= (uint32_t)((t->ca_center_flags >> 3) & 0x3)
						   << nib;
				ca_vrefc[0] |= (uint32_t)(t->ca_vrefc_offset & 0xF) << nib;
				ca_vrefc[1] |= (uint32_t)(t->ca_vrefc_offset_ch1 & 0xF) << nib;
				ca_phase[i / 2] |=
					((phase_b << 8) | (uint8_t)t->ca_phase_offset_ch0)
					<< shift_val;
				ca_drv_term[i / 2] |= ((term << 8) | (t->ca_phy_drv_tx_ca & 0x3F))
						      << shift_val;
			}
		}
	}

	struct gddr_bist_info bist = get_gddr_bist_info();

	for (int i = 0; i < NUM_GDDR; i++) {
		status |= (uint32_t)IS_BIT_SET(bist.complete, i) << (16 + i * 2);
		status |= (uint32_t)IS_BIT_SET(bist.failed, i) << (17 + i * 2);
	}

	/* Update telemetry atomically after accumulation. */
	for (int i = 0; i < NUM_GDDR / 2; i++) {
		telemetry[TAG_GDDR_0_1_CORR_ERRS + i] = corr_errs[i];
	}
	telemetry[TAG_GDDR_UNCORR_ERRS] = uncorr_errs;
	for (int i = 0; i < NUM_GDDR; i++) {
		telemetry[TAG_GDDR_0_CA_EYE_AREA + i] = ca_eye_area[i];
	}
	for (int i = 0; i < NUM_GDDR / 2; i++) {
		telemetry[TAG_GDDR_0_1_CA_PHASE + i] = ca_phase[i];
		telemetry[TAG_GDDR_0_1_CA_DRV_TERM + i] = ca_drv_term[i];
	}
	telemetry[TAG_GDDR_CA_CENTER_STATUS] = ca_center_status;
	telemetry[TAG_GDDR_CA_CENTER_FLAGS] = ca_center_flags;
	telemetry[TAG_GDDR_CA_VREFC_CH0] = ca_vrefc[0];
	telemetry[TAG_GDDR_CA_VREFC_CH1] = ca_vrefc[1];
	telemetry[TAG_GDDR_STATUS] = status;
	telemetry[TAG_GDDR_SPEED] = speed;
	telemetry[TAG_GDDR_MRISC_UNRESPONSIVE] = get_mrisc_failed_mask();
}

/* Pack per-instance GDDR die temperatures into the host telemetry wire format. Each word holds
 * one GDDR pair, with each die temperature stored as an 8-bit value using the same bit layout as
 * TAG_GDDR_X_Y_TEMP.
 */
static void pack_gddr_temps(const struct gddr_temps *temps, uint32_t *packed)
{
	for (int i = 0; i < NUM_GDDR / 2; i++) {
		packed[i] = 0;
	}

	for (int i = 0; i < NUM_GDDR; i++) {
		int shift_val = (i % 2) * 16;

		packed[i / 2] |= ((uint32_t)temps->inst[i].top << (8 + shift_val)) |
				 ((uint32_t)temps->inst[i].bottom << shift_val);
	}
}

static uint32_t get_gddr_mrisc_endpoints(void)
{
	uint32_t packed = 0U;

	for (uint8_t i = 0; i < NUM_GDDR; i++) {
		uint8_t port = 0xF; /* Default to disabled/harvested */

		if (IS_BIT_SET(tile_enable.gddr_enabled, i)) {
			port = get_gddr_mrisc_noc2axi_port(i);
		}

		packed |= (uint32_t)port << (i * 4);
	}

	return packed;
}

#define LOT_ID_LEN 6

/* Substrate version telemetry encoding: ASCII 'A' in bits [15:8], version digit in [7:0] */
#define SUBSTRATE_VERSION_A3 (('A' << 8) | '3')

/*
 * Lots that were incorrectly fused with an older substrate version but are A3 parts.
 * Each entry is exactly LOT_ID_LEN characters, stored without a NUL terminator.
 */
static const char a3_lots[][LOT_ID_LEN] = {
	"T3U657", "T3W537", "T3W538", "T3Y378", "T4P644", "T4P659", "T4T166", "T4U303",
	"TAE261", "TAE388", "TAN725", "TAP330", "TAP331", "TAP642", "TAP644", "TBB589",
	"TBG886", "TBG929", "TBG935", "TBK270", "TFY323", "TFY324", "TFY793",
};

/*
 * Read the manufacturing lot ID (e.g. "T4P319") from functional efuse.
 * The lot ID is stored as ASCII in memory order: the first character is the least significant
 * byte of the first word. The fuse field is 72 bits, of which the first LOT_ID_LEN bytes are used.
 * Copying the words as bytes relies on the CPU being little-endian.
 * NOTE: the byte order and encoding are not yet verified on hardware.
 */
static void read_lot_id(char lot[LOT_ID_LEN + 1])
{
	uint32_t words[2] = {
		READ_FUNCTIONAL_EFUSE(LOT_ID_0),
		READ_FUNCTIONAL_EFUSE(LOT_ID_1),
	};

	memcpy(lot, words, LOT_ID_LEN);
	lot[LOT_ID_LEN] = '\0';
}

static bool lot_is_a3(void)
{
	char lot[LOT_ID_LEN + 1];

	read_lot_id(lot);

	for (size_t i = 0; i < ARRAY_SIZE(a3_lots); i++) {
		if (memcmp(lot, a3_lots[i], LOT_ID_LEN) == 0) {
			return true;
		}
	}

	return false;
}

/*
 * Fuse format, confirmed on an A1 chip:
 * read bytes = [MSB ... LSB] = ['1']['A'][0x00][0x00] for A1
 * Returns 0 if the fuse does not hold a substrate version, e.g. on parts fused before
 * substrate tracking, which hold a test program revision there instead. The two low bytes
 * must be zero so that a revision which happens to start with a version is not mistaken for
 * one.
 * Lots in a3_lots were incorrectly fused and are always reported as A3.
 */
static uint32_t GetTelemetrySubstrateVersion(void)
{
	if (lot_is_a3()) {
		return SUBSTRATE_VERSION_A3;
	}

	uint32_t word = READ_FUNCTIONAL_EFUSE(SUBSTRATE_VERSION);

	uint32_t c0 = (word >> 24) & 0xFF; /* version digit: '0','1','2','3' */
	uint32_t c1 = (word >> 16) & 0xFF; /* expected 'A' */

	if ((word & 0xFFFF) != 0 || c1 != 'A' || c0 < '0' || c0 > '3') {
		return 0;
	}

	return ((c1 << 8) | c0);
}

void telemetry_platform_write_static(uint32_t app_version)
{
	telemetry_feature_flags_0_t fw_capabilities = {0};
	telemetry_feature_flags_0_t active_config = {0};
	const ReadOnly *read_only = tt_bh_fwtable_get_read_only_table(fwtable_dev);
	uint64_t board_id = tt_bh_fwtable_get_legacy_board_id(fwtable_dev);

	telemetry_table.version = TELEMETRY_VERSION; /* v0.1.0 - Only update when redefining the
						      * meaning of an existing tag
						      */
	telemetry_table.entry_count = TAG_COUNT;     /* Runtime count of telemetry entries */
	telemetry[TAG_TELEM_ENUM_COUNT] = TAG_COUNT; /* Count of telemetry tags */

	const FwTable *fw_table = tt_bh_fwtable_get_fw_table(fwtable_dev);

	telemetry[TAG_AICLK_LIMIT_MAX] = fw_table->chip_limits.asic_fmax;
	telemetry[TAG_VDD_LIMITS] =
		((fw_table->chip_limits.vdd_max & 0xFFFF) << 16) | fw_table->chip_limits.vdd_min;
	telemetry[TAG_THM_LIMIT_SHUTDOWN] = T_J_SHUTDOWN;
	telemetry[TAG_THM_LIMIT_THROTTLE] = fw_table->chip_limits.thm_limit;
	telemetry[TAG_TDC_LIMIT_MAX] = fw_table->chip_limits.tdc_limit;
	telemetry[TAG_VCORE_POWER_LIMIT_MAX] = fw_table->chip_limits.vcore_power_limit;

	/* Get the static values */
	telemetry[TAG_BOARD_ID_HIGH] = board_id >> 32;
	telemetry[TAG_BOARD_ID_LOW] = board_id & 0xFFFFFFFF;
	telemetry[TAG_BOARD_ID_EXT_HIGH] =
		read_only->has_board_id_high ? read_only->board_id_high & 0xFFFF : 0;
	telemetry[TAG_BOARD_ID_EXT_MIDDLE] = read_only->board_id >> 32;
	telemetry[TAG_BOARD_ID_EXT_LOW] = read_only->board_id & 0xFFFFFFFF;
	telemetry[TAG_ASIC_ID_HIGH] = READ_FUNCTIONAL_EFUSE(ASIC_ID_HIGH);
	telemetry[TAG_ASIC_ID_LOW] = READ_FUNCTIONAL_EFUSE(ASIC_ID_LOW);
	telemetry[TAG_HARVESTING_STATE] = 0x00000000;
	telemetry[TAG_UPDATE_TELEM_SPEED] = telemetry_update_interval_ms(); /* Expected speed of
									     * update in ms
									     */

	/* Gather FW versions from FW themselves */
	telemetry[TAG_ETH_FW_VERSION] = GetEthFwVersion(0);
	if (GetDramMask() != 0) {
		gddr_telemetry_table_t gddr_telemetry;
		/* Use first available instance. */
		uint32_t gddr_inst = find_lsb_set(GetDramMask()) - 1;

		if (read_gddr_telemetry_table(gddr_inst, &gddr_telemetry) < 0) {
			LOG_WRN_ONCE("Failed to read GDDR telemetry table while "
				     "writing static telemetry");
		} else {
			telemetry[TAG_GDDR_FW_VERSION] =
				(gddr_telemetry.mrisc_fw_version_major << 16) |
				gddr_telemetry.mrisc_fw_version_minor;
		}
	}
	/* DM_APP_FW_VERSION and DM_BL_FW_VERSION assumes zero-init, it might be
	 * initialized by bh_chip_set_static_info in dmfw already, must not clear.
	 */
	telemetry[TAG_FLASH_BUNDLE_VERSION] =
		tt_bh_fwtable_get_fw_table(fwtable_dev)->fw_bundle_version;
	telemetry[TAG_CCFGOVR_STATE] = tt_bh_fwtable_get_ccfgovr_state(fwtable_dev);
	telemetry[TAG_CCFGOVR_SEQ] = tt_bh_fwtable_get_ccfgovr_seq(fwtable_dev);
	telemetry[TAG_CM_FW_VERSION] = app_version;
	telemetry[TAG_L2CPU_FW_VERSION] = 0x00000000;

	/* Tile enablement / harvesting information */
	telemetry[TAG_ENABLED_TENSIX_COL] = tile_enable.tensix_col_enabled;
	telemetry[TAG_EFUSE_HARVESTED_TENSIX_COL] = tile_enable.tensix_col_efuse_harvested;
	telemetry[TAG_ENABLED_ETH] = tile_enable.eth_enabled;
	telemetry[TAG_EFUSE_HARVESTED_ETH] = tile_enable.eth_efuse_harvested;
	telemetry[TAG_ENABLED_GDDR] = tile_enable.gddr_enabled;
	telemetry[TAG_EFUSE_HARVESTED_GDDR] = tile_enable.gddr_efuse_harvested;
	telemetry[TAG_ENABLED_L2CPU] = tile_enable.l2cpu_enabled;
	telemetry[TAG_EFUSE_HARVESTED_L2CPU] = tile_enable.l2cpu_efuse_harvested;
	telemetry[TAG_PCIE_USAGE] =
		((tile_enable.pcie_usage[1] & 0x3) << 2) | (tile_enable.pcie_usage[0] & 0x3);
	/* telemetry[TAG_NOC_TRANSLATION] assumes zero-init, see also
	 * UpdateTelemetryNocTranslation.
	 */

	telemetry[TAG_ASIC_LOCATION] = tt_bh_fwtable_get_asic_location(fwtable_dev);

	/* Get substrate version from efuse and store in telemetry. */
	telemetry[TAG_SUBSTRATE_VERSION] = GetTelemetrySubstrateVersion();

	telemetry[TAG_GDDR_MRISC_NOC2AXI_PORT] = get_gddr_mrisc_endpoints();
	telemetry[TAG_GDDR_MRISC_TRANSLATED_ROW] = get_gddr_mrisc_translated_rows();

	fw_capabilities.bits.kernel_nops_at_aiclk_fmin = 1U;
	fw_capabilities.bits.gddr_therm_trip = 1U;
	fw_capabilities.bits.extended_board_id = read_only->has_board_id_high ? 1U : 0U;
	fw_capabilities.bits.hdma_host_channel_1 = 1U;
	/* Recovery firmware does not build device events. */
	fw_capabilities.bits.device_events = IS_ENABLED(CONFIG_TT_SMC_RECOVERY) ? 0U : 1U;
	telemetry[TAG_FW_CAPABILITIES_0] = fw_capabilities.u32_all;

	active_config.bits.kernel_nops_at_aiclk_fmin =
		tt_bh_fwtable_get_fw_table(fwtable_dev)
			->feature_enable.kernel_throttler_at_floor_en;
	active_config.bits.gddr_therm_trip =
		tt_bh_fwtable_get_fw_table(fwtable_dev)->feature_enable.gddr_therm_trip_en;
	active_config.bits.hdma_host_channel_1 = 1U;
#ifndef CONFIG_TT_SMC_RECOVERY
	/* The same check that decides whether the event ring is published. */
	active_config.bits.device_events = DeviceEventsEnabled();
#endif
	telemetry[TAG_FW_ACTIVE_CONFIG_0] = active_config.u32_all;
}

void telemetry_platform_update(void)
{
	SetPostCode(POST_CODE_SRC_CMFW, POST_CODE_TELEMETRY_START);
	TelemetryInternalData telemetry_internal_data;

	ReadTelemetryInternal(telemetry_update_interval_ms(), &telemetry_internal_data);

	/* Get all dynamically updated values */
	telemetry[TAG_VCORE] =
		telemetry_internal_data
			.vcore_voltage; /* reported in mV, will be truncated to uint32_t */
	telemetry[TAG_VCORE_POWER] =
		telemetry_internal_data
			.vcore_power; /* reported in W, will be truncated to uint32_t */
	telemetry[TAG_TDC] =
		telemetry_internal_data
			.vcore_current; /* reported in A, will be truncated to uint32_t */
	telemetry[TAG_ASIC_TEMPERATURE] = ConvertFloatToTelemetry(
		telemetry_internal_data.asic_temperature); /* ASIC temperature - reported in
							    * signed int 16.16 format
							    */
	telemetry[TAG_VREG_TEMPERATURE] = 0x000000;        /* VREG temperature - need I2C line */
	telemetry[TAG_BOARD_TEMPERATURE] = 0x000000;       /* Board temperature - need I2C line */
	clock_control_get_rate(pll_dev_0, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_AICLK,
			       &telemetry[TAG_AICLK]);
	/* first 16 bits - MAX ASIC FREQ (Not Available yet), lower 16 bits - current AICLK */
	enum aiclk_arb_min effective_min_arb;
	enum aiclk_arb_max effective_max_arb;

	uint32_t arb_min_freq = get_aiclk_effective_arb_min(&effective_min_arb);
	uint32_t arb_max_freq = get_aiclk_effective_arb_max(&effective_max_arb);

	telemetry[TAG_AICLK_ARB_MIN] = arb_min_freq | (effective_min_arb << 16U);
	telemetry[TAG_AICLK_ARB_MAX] = arb_max_freq | (effective_max_arb << 16U);
	telemetry[TAG_ENABLED_MIN_ARB] = get_enabled_arb_min_bitmask();
	telemetry[TAG_ENABLED_MAX_ARB] = get_enabled_arb_max_bitmask();
	telemetry[TAG_AICLK_PPM_INFO] = get_targ_aiclk_info().u32_all;

	clock_control_get_rate(
		pll_dev_1, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_AXICLK,
		&telemetry[TAG_AXICLK]); /* first 16 bits - MAX AXI FREQ (Not Available yet),
					  * lower 16 bits - current AXICLK
					  */
	clock_control_get_rate(
		pll_dev_1, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_ARCCLK,
		&telemetry[TAG_ARCCLK]); /* first 16 bits - MAX ARC FREQ (Not Available yet),
					  * lower 16 bits - current ARCCLK
					  */
	clock_control_get_rate(
		pll_dev_4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_0,
		&telemetry[TAG_L2CPUCLK0]); /* first 16 bits - MAX L2CPUCLK0 FREQ (Not Available
					     * yet), lower 16 bits - current L2CPUCLK0
					     */
	clock_control_get_rate(
		pll_dev_4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_1,
		&telemetry[TAG_L2CPUCLK1]); /* first 16 bits - MAX L2CPUCLK1 FREQ (Not Available
					     * yet), lower 16 bits - current L2CPUCLK1
					     */
	clock_control_get_rate(
		pll_dev_4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_2,
		&telemetry[TAG_L2CPUCLK2]); /* first 16 bits - MAX L2CPUCLK2 FREQ (Not Available
					     * yet), lower 16 bits - current L2CPUCLK2
					     */
	clock_control_get_rate(
		pll_dev_4, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_L2CPUCLK_3,
		&telemetry[TAG_L2CPUCLK3]); /* first 16 bits - MAX L2CPUCLK3 FREQ (Not Available
					     * yet), lower 16 bits - current L2CPUCLK3
					     */

	bool fan_ctrl_en = tt_bh_fwtable_get_fw_table(fwtable_dev)->feature_enable.fan_ctrl_en;

	/*Target fan speed - reported in percentage */
	telemetry[TAG_FAN_SPEED] = fan_ctrl_en ? GetFanSpeed() : 0xFFFFFFFFU;

	/* Actual fan RPM */
	telemetry[TAG_FAN_RPM] = fan_ctrl_en ? GetFanRPM() : 0xFFFFFFFFU;
	UpdateEthTelemetry();
	UpdateGddrTelemetry();
	uint32_t gddr_packed[NUM_GDDR / 2];

	pack_gddr_temps(&telemetry_internal_data.gddr_temps, gddr_packed);
	for (int i = 0; i < NUM_GDDR / 2; i++) {
		telemetry[TAG_GDDR_0_1_TEMP + i] = gddr_packed[i];
	}
	telemetry[TAG_MAX_GDDR_TEMP] = telemetry_internal_data.gddr_temps.max_temp;
	telemetry[TAG_INPUT_POWER] = GetInputPower(); /* Input power - reported in W */
	telemetry[TAG_SMBUS_ERRORS] = smbus_target_get_error_count(smbus_target_dev);
	/* reported in W, truncated to uint32_t */
	telemetry[TAG_GDDR_WEST_IO_POWER] = telemetry_internal_data.gddr_io_power_west;
	/* reported in W, truncated to uint32_t */
	telemetry[TAG_GDDR_EAST_IO_POWER] = telemetry_internal_data.gddr_io_power_east;
	telemetry[TAG_NOP_START_COUNT] = GetStartNOPCount();
	telemetry[TAG_NOP_ON_DURATION] = GetNOPOnDuration(telemetry_update_interval_ms());
	telemetry[TAG_TIMER_HEARTBEAT]++; /* Incremented every time the timer is called */
	SetPostCode(POST_CODE_SRC_CMFW, POST_CODE_TELEMETRY_END);
}

void telemetry_platform_publish(void)
{
	/* Publish the telemetry data pointer for readers in Scratch RAM */
	WriteReg(TELEMETRY_DATA_REG_ADDR, (uint32_t)&telemetry[0]);
	WriteReg(TELEMETRY_TABLE_REG_ADDR, (uint32_t)&telemetry_table);
}
#endif /* CONFIG_BH_FWTABLE */
