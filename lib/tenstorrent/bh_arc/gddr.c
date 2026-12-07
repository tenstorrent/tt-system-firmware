/*
 * Copyright (c) 2024 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bh_reset.h"
#include "chip_info.h"
#include "gddr.h"
#include "gddr_cal.h"
#include "harvesting.h"
#include "init.h"
#include "noc.h"
#include "noc_init.h"
#include "noc2axi.h"
#include "reg.h"
#include "status_reg.h"

#include <stddef.h>
#include <string.h>

#include <tenstorrent/bh_power.h>
#include <tenstorrent/msgqueue.h>
#include <tenstorrent/post_code.h>
#include <tenstorrent/smc_msg.h>
#include <tenstorrent/spi_flash_buf.h>
#include <tenstorrent/sys_init_defines.h>
#include <tenstorrent/tt_boot_fs.h>
#include <zephyr/drivers/misc/bh_fwtable.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control/clock_control_tt_bh.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/dma/dma_tt_bh_noc.h>
#include <zephyr/drivers/dma/dma_arc_hs.h>
#include <zephyr/sys/util.h>

static const struct device *const pll_dev_3 = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pll3));
static const struct device *flash = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(spi_flash));
#ifdef CONFIG_DMA_ARC_HS
static const struct device *const arc_dma_dev = DEVICE_DT_GET_OR_NULL(DT_NODELABEL(dma0));
#endif
static const struct device *dma_noc = DEVICE_DT_GET(DT_NODELABEL(dma1));

/*
 * noc2axi port used to load MRISC FW for each GDDR instance in the LEGACY layout.
 * Maps to NoC 0 coordinates:
 *   gddr0: port 0 (0-0),  gddr1: port 1 (0-10),
 *   gddr2: port 1 (0-4),  gddr3: port 1 (0-7),
 *   gddr4: port 0 (9-11), gddr5: port 0 (9-3),
 *   gddr6: port 0 (9-8),  gddr7: port 0 (9-6)
 */
static const uint8_t kMriscFwNoc2AxiPort[] = {0, 1, 1, 1, 0, 0, 0, 0};
BUILD_ASSERT(ARRAY_SIZE(kMriscFwNoc2AxiPort) == NUM_GDDR);

static uint8_t GetLegacyMriscNoc2AxiPort(uint8_t gddr_inst)
{
	return kMriscFwNoc2AxiPort[gddr_inst];
}

#define MRISC_SETUP_TLB     13
#define MRISC_L1_ADDR       (1ULL << 37)
#define MRISC_REG_ADDR      (1ULL << 40)
#define MRISC_FW_CFG_OFFSET 0x3C00
#define ARC_NOC0_X          8
#define ARC_NOC0_Y          0
#define MRISC_L1_SIZE       (128 * 1024)

#define MRISC_FW_TAG     "memfw"
#define MRISC_FW_CFG_TAG "memfwcfg"

LOG_MODULE_REGISTER(gddr, CONFIG_TT_APP_LOG_LEVEL);

static const struct device *const fwtable_dev = DEVICE_DT_GET(DT_NODELABEL(fwtable));

/*
 * MRISC row within each translated GDDR slot for the HARVEST_UNIFORM layout, indexed
 * [col][slot] as in GetGddrTranslatedSlot. The last slot at X=18 is the harvested GDDR, or GDDR 7
 * if none is harvested, so the other slots are the same in both cases. With 0 or 1 GDDR harvested
 * this puts at most one NOC 0 and one NOC 1 endpoint on each physical row and none on the
 * Ethernet row. tt-metal's DRAM view must describe the same layout.
 */
static const uint8_t kUniformMriscRow[2][NUM_GDDR / 2] = {{2, 0, 2, 0}, {0, 2, 0, 2}};

static bool UseUniformMriscPorts(void)
{
	FwTable_DramTable_MriscPortLayout layout =
		tt_bh_fwtable_get_fw_table(fwtable_dev)->dram_table.mrisc_port_layout;

	if (layout != FwTable_DramTable_MriscPortLayout_HARVEST_UNIFORM) {
		if (layout != FwTable_DramTable_MriscPortLayout_LEGACY) {
			LOG_WRN_ONCE("Unknown mrisc_port_layout %d, using LEGACY", layout);
		}
		return false;
	}

	if (!bh_chip_info_feature_noc_translation_en()) {
		LOG_WRN_ONCE("HARVEST_UNIFORM MRISC ports need NOC translation");
		return false;
	}

	uint8_t disabled = NUM_GDDR - POPCOUNT(tile_enable.gddr_enabled & BIT_MASK(NUM_GDDR));

	if (disabled > 1) {
		LOG_WRN_ONCE("HARVEST_UNIFORM MRISC ports allow 1 GDDR disabled, not %u", disabled);
		return false;
	}

	return true;
}

uint8_t get_gddr_mrisc_noc2axi_port(uint8_t gddr_inst)
{
	if (!UseUniformMriscPorts()) {
		return GetLegacyMriscNoc2AxiPort(gddr_inst);
	}

	uint8_t col, slot;

	GetGddrTranslatedSlot(GetBadGddr(), gddr_inst, &col, &slot);

	uint8_t row = kUniformMriscRow[col][slot];

	/* Rows are in port order for GDDR 0-3 and reverse port order for GDDR 4-7. */
	return (gddr_inst < NUM_GDDR / 2) ? row : NUM_MRISC_NOC2AXI_PORT - 1 - row;
}

static struct gddr_bist_info gddr_bist;
static uint8_t gddr_telemetry_version_ok;

BUILD_ASSERT(GDDR_CAL_NUM_CONTROLLERS == NUM_GDDR, "gddrcal table entry count mismatch");

/* Flash-backed per-ASIC, per-controller CA calibration table. Zero (all entries invalid)
 * when the gddrcal partitions are empty or corrupt; entries get populated by the latch path.
 */
static gddr_cal_table_t gddr_cal_table;
/* This ASIC's row of gddr_cal_table, or NULL if the ASIC location is out of range. */
static gddr_cal_entry_t *gddr_asic_cal;

/* Row of the gddrcal table belonging to this ASIC: 0 on single-ASIC boards, 0/1 on P300,
 * SPI-provisioned UBB-local ASIC location on Galaxy. Allows one provisioned table image to
 * be broadcast to every ASIC's flash.
 *
 * @return the row index, or -EINVAL if the ASIC location does not fit the table. Aliasing
 * an out-of-range location onto another ASIC's row would silently apply the wrong CA
 * settings, so CA seeding and latching are skipped instead.
 */
static int GddrCalAsicIndex(void)
{
	uint32_t asic_location = tt_bh_fwtable_get_asic_location(fwtable_dev);

	if (asic_location >= GDDR_CAL_NUM_ASICS) {
		LOG_WRN_ONCE("asic_location %u outside gddrcal table (%u rows); CA seed/latch "
			     "disabled",
			     asic_location, GDDR_CAL_NUM_ASICS);
		return -EINVAL;
	}

	return asic_location;
}

struct gddr_bist_info get_gddr_bist_info(void)
{
	return gddr_bist;
}

static uint32_t GetGddrSpeedFromCfg(uint8_t *fw_cfg_image)
{
	/* GDDR speed is the second DWORD of the MRISC FW Config table */
	uint32_t *fw_cfg_dw = (uint32_t *)fw_cfg_image;
	return fw_cfg_dw[1];
}

static void GetGddrMriscNocCoords(uint8_t gddr_inst, uint8_t noc_id, uint8_t *x, uint8_t *y)
{
	GetGddrNocCoords(gddr_inst, get_gddr_mrisc_noc2axi_port(gddr_inst), noc_id, x, y);
}

/* Whether these NOC 0 coordinates are the MRISC port of an enabled GDDR. Like
 * TAG_GDDR_MRISC_NOC2AXI_PORT, this includes GDDR excluded by dram_mask.
 */
static bool IsGddrMriscNocCoords(uint8_t x, uint8_t y)
{
	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		uint8_t mrisc_x, mrisc_y;

		GetGddrMriscNocCoords(gddr_inst, 0, &mrisc_x, &mrisc_y);
		if (IS_BIT_SET(tile_enable.gddr_enabled, gddr_inst) && x == mrisc_x &&
		    y == mrisc_y) {
			return true;
		}
	}

	return false;
}

uint32_t get_gddr_mrisc_translated_rows(void)
{
	uint32_t packed = UINT32_MAX;

	if (!IsNocTranslationEnabled()) {
		return packed;
	}

	for (uint8_t slot = 0; slot < NUM_GDDR; slot++) {
		uint8_t logical_x = GDDR_LOGICAL_X + slot / (NUM_GDDR / 2);
		uint8_t logical_y =
			GDDR_LOGICAL_Y + NUM_MRISC_NOC2AXI_PORT * (slot % (NUM_GDDR / 2));

		for (uint8_t row = 0; row < NUM_MRISC_NOC2AXI_PORT; row++) {
			uint8_t x, y;

			NocLogicalToPhysical(logical_x, logical_y + row, &x, &y);
			if (IsGddrMriscNocCoords(x, y)) {
				packed &= ~(0xFU << (slot * 4));
				packed |= (uint32_t)row << (slot * 4);
			}
		}
	}

	return packed;
}

static volatile void *SetupMriscL1Tlb(uint8_t gddr_inst)
{
	uint8_t x, y;

	GetGddrMriscNocCoords(gddr_inst, 0, &x, &y);
	NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, MRISC_L1_ADDR);
	return GetTlbWindowAddr(0, MRISC_SETUP_TLB, MRISC_L1_ADDR);
}

static uint32_t MriscL1Read32(uint8_t gddr_inst, uint32_t addr)
{
	uint8_t x, y;

	GetGddrMriscNocCoords(gddr_inst, 0, &x, &y);
	NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, MRISC_L1_ADDR);
	return NOC2AXIRead32(0, MRISC_SETUP_TLB, MRISC_L1_ADDR + addr);
}

static void MriscL1Write32(uint8_t gddr_inst, uint32_t addr, uint32_t val)
{
	uint8_t x, y;

	GetGddrMriscNocCoords(gddr_inst, 0, &x, &y);
	NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, MRISC_L1_ADDR);
	NOC2AXIWrite32(0, MRISC_SETUP_TLB, MRISC_L1_ADDR + addr, val);
}

static uint32_t MriscRegRead32(uint8_t gddr_inst, uint32_t addr)
{
	uint8_t x, y;

	GetGddrMriscNocCoords(gddr_inst, 0, &x, &y);
	NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, MRISC_REG_ADDR + addr);
	return NOC2AXIRead32(0, MRISC_SETUP_TLB, MRISC_REG_ADDR + addr);
}

static void MriscRegWrite32(uint8_t gddr_inst, uint32_t addr, uint32_t val)
{
	uint8_t x, y;

	GetGddrMriscNocCoords(gddr_inst, 0, &x, &y);
	NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, MRISC_REG_ADDR + addr);
	NOC2AXIWrite32(0, MRISC_SETUP_TLB, MRISC_REG_ADDR + addr, val);
}

int read_gddr_telemetry_table(uint8_t gddr_inst, gddr_telemetry_table_t *gddr_telemetry)
{
	bool dma_ok = false;

#ifdef CONFIG_DMA_ARC_HS
	volatile uint8_t *mrisc_l1 = SetupMriscL1Tlb(gddr_inst);

	dma_ok = dma_arc_hs_transfer(arc_dma_dev, 0,
				     (const void *)(mrisc_l1 + GDDR_TELEMETRY_TABLE_ADDR),
				     gddr_telemetry, sizeof(*gddr_telemetry), K_MSEC(500)) >= 0;
#endif
	/* Fall back to word-at-a-time reads when DMA is unavailable or failed.
	 * MriscL1Read32() sets up its own TLB, so this needs no prior SetupMriscL1Tlb().
	 */
	if (!dma_ok) {
		for (int i = 0; i < sizeof(*gddr_telemetry) / 4; i++) {
			((uint32_t *)gddr_telemetry)[i] =
				MriscL1Read32(gddr_inst, GDDR_TELEMETRY_TABLE_ADDR + i * 4);
		}
	}
	/* Check that version is within the supported range. */
	if (!IN_RANGE(gddr_telemetry->telemetry_table_version, GDDR_TELEMETRY_TABLE_T_VERSION_MIN,
		      GDDR_TELEMETRY_TABLE_T_VERSION)) {
		LOG_WRN_ONCE("GDDR telemetry table version mismatch: %d (expected %d-%d)",
			     gddr_telemetry->telemetry_table_version,
			     GDDR_TELEMETRY_TABLE_T_VERSION_MIN, GDDR_TELEMETRY_TABLE_T_VERSION);
		return -ENOTSUP;
	}

	/* A v2 MRISC only publishes up to uncorr_edc_wr_error, so the read above pulled
	 * unrelated L1 contents into the v3 CA fields. Zero them so callers can rely on
	 * absent fields reading as zero.
	 */
	if (gddr_telemetry->telemetry_table_version < 3) {
		const size_t v3_start = offsetof(gddr_telemetry_table_t, ca_vrefc_offset);

		memset((uint8_t *)gddr_telemetry + v3_start, 0, sizeof(*gddr_telemetry) - v3_start);
	}

	return 0;
}

static void ReleaseMriscReset(uint8_t gddr_inst)
{
	const uint32_t kSoftReset0Addr = 0xFFB121B0;
	uint8_t x, y;

	GetGddrMriscNocCoords(gddr_inst, 0, &x, &y);
	NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, kSoftReset0Addr);

	volatile uint32_t *soft_reset_0 = GetTlbWindowAddr(0, MRISC_SETUP_TLB, kSoftReset0Addr);
	*soft_reset_0 &= ~(1 << 11); /* Clear bit corresponding to MRISC reset */
}

static void SetAxiEnable(uint8_t gddr_inst, uint8_t noc2axi_port, bool axi_enable)
{
	const uint32_t kNiuCfg0Addr[NUM_NOCS] = {0xFFB20100, 0xFFB30100};
	uint8_t x, y;
	volatile uint32_t *niu_cfg_0[NUM_NOCS];

	for (uint8_t i = 0; i < NUM_NOCS; i++) {
		GetGddrNocCoords(gddr_inst, noc2axi_port, i, &x, &y);
		/* Note this actually sets up two TLBs (one for each NOC) */
		NOC2AXITlbSetup(i, MRISC_SETUP_TLB, x, y, kNiuCfg0Addr[i]);
		niu_cfg_0[i] = GetTlbWindowAddr(i, MRISC_SETUP_TLB, kNiuCfg0Addr[i]);
	}

	if (axi_enable) {
		for (uint8_t i = 0; i < NUM_NOCS; i++) {
			*niu_cfg_0[i] |= (1 << NIU_CFG_0_AXI_SLAVE_ENABLE);
		}
	} else {
		for (uint8_t i = 0; i < NUM_NOCS; i++) {
			*niu_cfg_0[i] &= ~(1 << NIU_CFG_0_AXI_SLAVE_ENABLE);
		}
	}
}

static int LoadMriscFw(uint8_t gddr_inst, uint8_t *buf, size_t buf_size, size_t spi_address,
		       size_t image_size)
{
	volatile uint32_t *mrisc_l1 = SetupMriscL1Tlb(gddr_inst);
	int rc = spi_arc_dma_transfer_to_tile(flash, spi_address, image_size, buf, buf_size,
					      (uint8_t *)mrisc_l1);

	return rc;
}
static int LoadMriscFwCfg(uint8_t gddr_inst, uint8_t *buf, size_t buf_size, size_t spi_address,
			  size_t image_size)
{
	volatile uint32_t *mrisc_l1 = SetupMriscL1Tlb(gddr_inst);
	int rc = spi_arc_dma_transfer_to_tile(flash, spi_address, image_size, buf, buf_size,
					      (uint8_t *)mrisc_l1 + MRISC_FW_CFG_OFFSET);

	if (rc == 0) {
		/* Set the controller_id field to the GDDR instance */
		volatile gddr_params_table_t *params_table =
			(volatile gddr_params_table_t *)((uint8_t *)mrisc_l1 + MRISC_FW_CFG_OFFSET);
		if (params_table->params_table_version >= 6) {
			params_table->controller_id = gddr_inst;
		} else {
			LOG_WRN_ONCE("MRISC params table version %d does not support controller_id "
				     "field (>= 6 required)",
				     params_table->params_table_version);
		}
		if (IS_ENABLED(CONFIG_TT_BH_ARC_GDDR_CA_LATCH) &&
		    params_table->params_table_version >= 7) {
			uint32_t feature_bits = params_table->feature_bits;
			const gddr_cal_entry_t *entry =
				gddr_asic_cal ? &gddr_asic_cal[gddr_inst] : NULL;

			feature_bits |= GDDR_FEATURE_ENABLE_CA_MARGIN_CHECK |
					GDDR_FEATURE_ENABLE_CA_SWEEP_FALLBACK;
			if (entry != NULL && entry->valid) {
				params_table->ca_vrefc_offset = entry->ca_vrefc_offset;
				params_table->ca_termination_offset = entry->ca_termination_offset;
				if (params_table->params_table_version >= 8) {
					/* 0xFF = "not seeded", MRISC keeps its board default */
					params_table->ca_ocd_pulldown_offset =
						entry->ca_ocd_pulldown_offset;
				}
				feature_bits |= GDDR_FEATURE_CA_SETTINGS_VALID;
			}
			params_table->feature_bits = feature_bits;
		}
	}

	return rc;
}

uint32_t GetDramMask(void)
{
	uint32_t dram_mask = tile_enable.gddr_enabled; /* bit mask */

	if (tt_bh_fwtable_get_fw_table(fwtable_dev)->has_dram_table &&
	    tt_bh_fwtable_get_fw_table(fwtable_dev)->dram_table.dram_mask_en) {
		dram_mask &= tt_bh_fwtable_get_fw_table(fwtable_dev)->dram_table.dram_mask;
	}
	return dram_mask;
}

/* Read the top and bottom DRAM die temperatures (degrees Celsius) for a single GDDR instance. */
static int read_gddr_temperature(uint8_t gddr_inst, struct gddr_inst_temp *temp)
{
	if (gddr_inst >= NUM_GDDR || temp == NULL) {
		return -EINVAL;
	}
	if (!IS_BIT_SET(gddr_telemetry_version_ok, gddr_inst)) {
		return -ENOTSUP;
	}
	/* dram_temperature_top and dram_temperature_bottom are adjacent uint16_t fields that */
	/* share a single 32-bit word: [15:0] = top, [31:16] = bottom */
	uint32_t temps = MriscL1Read32(
		gddr_inst,
		GDDR_TELEMETRY_TABLE_ADDR + offsetof(gddr_telemetry_table_t, dram_temperature_top));
	temp->top = temps & 0xff;
	temp->bottom = (temps >> 16) & 0xff;
	return 0;
}

int get_gddr_temps(struct gddr_temps *temps)
{
	if (temps == NULL) {
		return -EINVAL;
	}

	*temps = (struct gddr_temps){0};
	uint32_t dram_mask = GetDramMask();

	int ret = 0;

	for (int i = 0; i < NUM_GDDR; i++) {
		if (!IS_BIT_SET(dram_mask, i)) {
			continue;
		}

		int rc = read_gddr_temperature(i, &temps->inst[i]);

		if (rc < 0) {
			LOG_WRN_ONCE("Failed to read GDDR %d temperature while updating telemetry",
				     i);
			ret = rc;
			continue;
		}

		temps->max_temp =
			MAX(temps->max_temp, MAX(temps->inst[i].top, temps->inst[i].bottom));
	}

	return ret;
}

static int check_mrisc_busy(uint8_t gddr_inst)
{
	uint32_t status = MriscRegRead32(gddr_inst, MRISC_MSG_REGISTER);

	if (status != MRISC_MSG_TYPE_NONE) {
		LOG_WRN("GDDR %d message buffer is not free. Current value: 0x%x", gddr_inst,
			status);
		return -EBUSY;
	}
	return 0;
}

static int wait_mrisc_not_busy(uint8_t gddr_inst, k_timepoint_t timeout, const char *op_desc)
{
	while (MriscRegRead32(gddr_inst, MRISC_MSG_REGISTER) != 0) {
		/* Wait for the message to be processed */
		if (sys_timepoint_expired(timeout)) {
			LOG_ERR("Timeout after %d ms waiting for GDDR instance %d to run %s",
				MRISC_MEMTEST_TIMEOUT, gddr_inst, op_desc);
			return -ETIMEDOUT;
		}
	}
	return 0;
}

static int StartHwMemtest(uint8_t gddr_inst, uint32_t addr_bits, uint32_t start_addr, uint32_t mask)
{
	uint32_t msg_args[3] = {addr_bits, start_addr, mask};

	/* Only run if MRISC FW support it. Must be > 2.6 */
	gddr_telemetry_table_t gddr_telemetry;

	if (read_gddr_telemetry_table(gddr_inst, &gddr_telemetry) < 0) {
		LOG_WRN("Failed to read GDDR telemetry table while starting memtest");
		return -ENOTSUP;
	}
	if (gddr_telemetry.mrisc_fw_version_major < 2 ||
	    (gddr_telemetry.mrisc_fw_version_major == 2 &&
	     gddr_telemetry.mrisc_fw_version_minor < 7)) {
		LOG_WRN("GDDR %d MRISC FW version %d.%d does not support memtest", gddr_inst,
			gddr_telemetry.mrisc_fw_version_major,
			gddr_telemetry.mrisc_fw_version_minor);
		return -ENOTSUP;
	}

	/*
	 * Messaging should not be done concurrently to the same GDDR instance, but still do sanity
	 * check if the message buffer is free.
	 */
	int32_t ret = check_mrisc_busy(gddr_inst);

	if (ret != 0) {
		return ret;
	}

	if (addr_bits > 26) {
		LOG_WRN("Invalid number of address bits for memory test. Expected <= 26, got %d",
			addr_bits);
		return -EINVAL;
	}
	for (int i = 0; i < 3; i++) {
		MriscL1Write32(gddr_inst, GDDR_MSG_STRUCT_ADDR + i * 4, msg_args[i]);
	}
	MriscRegWrite32(gddr_inst, MRISC_MSG_REGISTER, MRISC_MSG_TYPE_RUN_MEMTEST);
	return 0;
}

static int CheckHwMemtestResult(uint8_t gddr_inst, k_timepoint_t timeout)
{
	/* This should only be called after StartHwMemtest() has already been called. */
	int32_t ret = wait_mrisc_not_busy(gddr_inst, timeout, "memtest");

	if (ret != 0) {
		gddr_bist.failed |= BIT(gddr_inst);
		return ret;
	}

	uint32_t pass = MriscL1Read32(gddr_inst, GDDR_MSG_STRUCT_ADDR + 8 * 4);

	gddr_bist.complete |= BIT(gddr_inst);
	if (pass != 0) {
		gddr_bist.failed |= BIT(gddr_inst);
		LOG_ERR("GDDR %d memory test failed", gddr_inst);
		return -EIO;
	}
	gddr_bist.failed &= ~BIT(gddr_inst);
	LOG_DBG("GDDR %d memory test passed", gddr_inst);
	return 0;
}

/* This function assumes that tensix L1s have already been cleared */
static void wipe_l1(void)
{
	uint8_t noc_id = 0;
	uint64_t addr = 0;
	uint32_t dram_mask = GetDramMask();
	uint8_t tensix_x, tensix_y;

	GetEnabledTensix(&tensix_x, &tensix_y);

	struct dma_block_config block = {
		.source_address = addr,
		.dest_address = addr,
		.block_size = MRISC_L1_SIZE,
	};

	struct dma_config config = {.channel_direction = PERIPHERAL_TO_MEMORY,
				    .source_data_size = 1,
				    .dest_data_size = 1,
				    .source_burst_length = 1,
				    .dest_burst_length = 1,
				    .block_count = 1,
				    .head_block = &block};

	struct tt_bh_dma_noc_coords coords = {.source_x = tensix_x, .source_y = tensix_y};

	for (uint32_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(dram_mask, gddr_inst)) {
			for (uint32_t noc2axi_port = 0; noc2axi_port < NUM_MRISC_NOC2AXI_PORT;
			     noc2axi_port++) {
				GetGddrNocCoords(gddr_inst, noc2axi_port, noc_id, &coords.dest_x,
						 &coords.dest_y);

				/* AXI enable must not be set, using MRISC address 0 */
				tt_dma_config(dma_noc, 1, &config, &coords);
				dma_start(dma_noc, 1);
			}
		}
	}
}

static int InitMrisc(void)
{
	SetPostCode(POST_CODE_SRC_CMFW, POST_CODE_ARC_INIT_STEP9);

	if (IS_ENABLED(CONFIG_TT_SMC_RECOVERY) || !IS_ENABLED(CONFIG_ARC)) {
		return 0;
	}

	/* In cable fault mode, GDDR tiles are clock-gated - skip MRISC init
	 * since tiles are not active.
	 */
	if (is_cable_fault_mode()) {
		return 0;
	}

	wipe_l1();

	/* Load MRISC (DRAM RISC) FW to all DRAMs, see get_gddr_mrisc_noc2axi_port(). */

	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		for (uint8_t noc2axi_port = 0; noc2axi_port < NUM_MRISC_NOC2AXI_PORT;
		     noc2axi_port++) {
			SetAxiEnable(gddr_inst, noc2axi_port, true);
		}
	}

	uint32_t dram_mask = GetDramMask();

	int rc;
	tt_boot_fs_fd tag_fd;
	size_t image_size;
	size_t spi_address;

	uint8_t buf[SCRATCHPAD_SIZE] __aligned(4);

	rc = tt_boot_fs_find_fd_by_tag(flash, MRISC_FW_TAG, &tag_fd);
	if (rc < 0) {
		LOG_ERR("%s (%s) failed: %d", "tt_boot_fs_find_fd_by_tag", MRISC_FW_TAG, rc);
		record_init_failure(INIT_STAGE_MRISC_LOAD);
		return rc;
	}
	image_size = tag_fd.flags.f.image_size;
	spi_address = tag_fd.spi_addr;

	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(dram_mask, gddr_inst)) {
			if (LoadMriscFw(gddr_inst, buf, SCRATCHPAD_SIZE, spi_address, image_size)) {
				LOG_ERR("%s(%d) failed: %d", "LoadMriscFw", gddr_inst, -EIO);
				record_init_failure(INIT_STAGE_MRISC_LOAD);
				return -EIO;
			}
		}
	}

	if (IS_ENABLED(CONFIG_TT_BH_ARC_GDDR_CA_LATCH)) {
		/* Resolve this ASIC's row up front. Done independently of the flash read so
		 * that the latch path can still populate an initially empty table.
		 */
		int asic_row = GddrCalAsicIndex();

		if (asic_row >= 0) {
			gddr_asic_cal = gddr_cal_table.entries[asic_row];
			rc = gddr_cal_read(&gddr_cal_table);
			if (rc < 0) {
				LOG_INF("No valid gddrcal table (%d); MRISC will use default CA "
					"settings",
					rc);
			}
		}
	}

	rc = tt_boot_fs_find_fd_by_tag(flash, MRISC_FW_CFG_TAG, &tag_fd);
	if (rc < 0) {
		LOG_ERR("%s (%s) failed: %d", "tt_boot_fs_find_fd_by_tag", MRISC_FW_CFG_TAG, rc);
		record_init_failure(INIT_STAGE_MRISC_LOAD);
		return rc;
	}
	image_size = tag_fd.flags.f.image_size;
	spi_address = tag_fd.spi_addr;

	/* Loading ETH FW configuration data requires the whole data to be loaded into buffer */
	__ASSERT(SCRATCHPAD_SIZE >= image_size,
		 "spi buffer size %zu must be larger than image size %zu", SCRATCHPAD_SIZE,
		 image_size);

	rc = flash_read(flash, spi_address, buf, image_size);
	if (rc < 0) {
		LOG_ERR("%s() failed: %d", "flash_read", rc);
		record_init_failure(INIT_STAGE_MRISC_LOAD);
		return rc;
	}

	uint32_t gddr_speed = GetGddrSpeedFromCfg(buf);

	if (!IN_RANGE(gddr_speed, MIN_GDDR_SPEED, MAX_GDDR_SPEED)) {
		LOG_WRN("%s() failed: %d", "GetGddrSpeedFromCfg", gddr_speed);
		gddr_speed = MIN_GDDR_SPEED;
	}

	if (clock_control_set_rate(
		    pll_dev_3, (clock_control_subsys_t)CLOCK_CONTROL_TT_BH_CLOCK_GDDRMEMCLK,
		    (clock_control_subsys_rate_t)(gddr_speed / GDDR_SPEED_TO_MEMCLK_RATIO))) {
		LOG_ERR("%s(%d) failed: %d", "SetGddrMemClk", gddr_speed, -EIO);
		record_init_failure(INIT_STAGE_MRISC_LOAD);
		return -EIO;
	}

	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(dram_mask, gddr_inst)) {
			if (LoadMriscFwCfg(gddr_inst, buf, SCRATCHPAD_SIZE, spi_address,
					   image_size)) {
				LOG_ERR("%s(%d) failed: %d", "LoadMriscFwCfg", gddr_inst, -EIO);
				record_init_failure(INIT_STAGE_MRISC_LOAD);
				return -EIO;
			}
			MriscRegWrite32(gddr_inst, MRISC_INIT_STATUS, MRISC_INIT_BEFORE);
			ReleaseMriscReset(gddr_inst);
		}
	}

	return 0;
}
SYS_INIT_APP(InitMrisc);

static int CheckGddrTraining(uint8_t gddr_inst, k_timepoint_t timeout)
{
	gddr_telemetry_version_ok &= ~BIT(gddr_inst);

	do {
		uint32_t poll_val = MriscRegRead32(gddr_inst, MRISC_INIT_STATUS);

		if (poll_val == MRISC_INIT_FINISHED) {
			uint32_t version =
				MriscL1Read32(gddr_inst, GDDR_TELEMETRY_TABLE_ADDR +
								 offsetof(gddr_telemetry_table_t,
									  telemetry_table_version));

			if (!IN_RANGE(version, GDDR_TELEMETRY_TABLE_T_VERSION_MIN,
				      GDDR_TELEMETRY_TABLE_T_VERSION)) {
				LOG_ERR("%s[%d]: version mismatch: %d (expected %d-%d)",
					"GDDR telemetry table", gddr_inst, version,
					GDDR_TELEMETRY_TABLE_T_VERSION_MIN,
					GDDR_TELEMETRY_TABLE_T_VERSION);
				return -ENOTSUP;
			}
			gddr_telemetry_version_ok |= BIT(gddr_inst);
			return 0;
		}
		if (poll_val == MRISC_INIT_FAILED) {
			LOG_ERR("%s[%d]: 0x%x", "MRISC_INIT_STATUS", gddr_inst, poll_val);
			return -EIO;
		}
		k_msleep(1);
	} while (!sys_timepoint_expired(timeout));

	LOG_ERR("%s[%d]: 0x%x", "MRISC_POST_CODE", gddr_inst,
		MriscRegRead32(gddr_inst, MRISC_POST_CODE));

	return -ETIMEDOUT;
}

static int CheckGddrHwTest(void)
{
	/* First kick off all tests in parallel, then check their results. Test will take
	 * approximately 300-400 ms.
	 */
	uint8_t test_started = 0; /* Bitmask of tests started */
	int any_error = 0;
	uint32_t dram_mask = GetDramMask();

	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(dram_mask, gddr_inst)) {
			int error = StartHwMemtest(gddr_inst, 26, 0, 0);

			if (error == -ENOTSUP) {
				/* Shouldn't be considered a test failure if MRISC FW is too old. */
				LOG_DBG("%s(%d) %s: %d", "StartHwMemtest", gddr_inst, "skipped",
					error);
			} else if (error < 0) {
				LOG_ERR("%s(%d) %s: %d", "StartHwMemtest", gddr_inst, "failed",
					error);
				any_error = -EIO;
			} else {
				test_started |= BIT(gddr_inst);
			}
		}
	}
	k_timepoint_t timeout = sys_timepoint_calc(K_MSEC(MRISC_MEMTEST_TIMEOUT));

	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(test_started, gddr_inst)) {
			int error = CheckHwMemtestResult(gddr_inst, timeout);

			if (error < 0) {
				any_error = -EIO;
				LOG_ERR("%s(%d) %s: %d", "CheckHwMemtestResult", gddr_inst,
					"failed", error);
			} else {
				LOG_DBG("%s(%d) %s: %d", "CheckHwMemtestResult", gddr_inst,
					"succeeded", error);
			}
		}
	}
	return any_error;
}

#ifdef CONFIG_TT_BH_ARC_GDDR_CA_LATCH
/**
 * @brief Pull the applied CA settings out of MRISC telemetry into the cal table cache.
 *
 * Reads the CA result fields the MRISC FW published after training. If MRISC reports that
 * the applied settings differ from the seeded/default ones (i.e. the runtime CA sweep
 * picked a new best setting), the cached gddrcal entry is updated.
 *
 * @return true if the cached table changed and needs to be written back to flash.
 */
static bool LatchGddrCaSettings(uint8_t gddr_inst)
{
	if (gddr_asic_cal == NULL) {
		return false;
	}

	uint32_t version = MriscL1Read32(
		gddr_inst, GDDR_TELEMETRY_TABLE_ADDR +
				   offsetof(gddr_telemetry_table_t, telemetry_table_version));

	/* CA result fields only exist in telemetry table v3+ */
	if (version < 3) {
		return false;
	}

	/* ca_vrefc_offset, ca_termination_offset, ca_settings_source and ca_settings_changed
	 * are adjacent uint8_t fields sharing one 32-bit word.
	 */
	uint32_t ca_word =
		MriscL1Read32(gddr_inst, GDDR_TELEMETRY_TABLE_ADDR +
						 offsetof(gddr_telemetry_table_t, ca_vrefc_offset));
	uint8_t vrefc_offset = FIELD_GET(GENMASK(7, 0), ca_word);
	uint8_t termination_offset = FIELD_GET(GENMASK(15, 8), ca_word);
	uint8_t settings_changed = FIELD_GET(GENMASK(31, 24), ca_word);

	if (settings_changed == 0) {
		return false;
	}

	/* Applied CA driver strength. MRISC reports 0xFF when it did not pick a value;
	 * seeding that back through the params table makes MRISC keep its default.
	 */
	uint32_t ca_word2 = MriscL1Read32(
		gddr_inst, GDDR_TELEMETRY_TABLE_ADDR +
				   offsetof(gddr_telemetry_table_t, ca_ocd_pulldown_offset));
	uint8_t ocd_pulldown_offset = FIELD_GET(GENMASK(7, 0), ca_word2);

	/* Anything persisted here is seeded back into MRISC on every later boot, so refuse
	 * values the encodings cannot represent rather than making a bad read permanent.
	 */
	if (vrefc_offset > GDDR_CA_VREFC_OFFSET_MAX ||
	    termination_offset > GDDR_CA_TERMINATION_OFFSET_MAX ||
	    (ocd_pulldown_offset > GDDR_CA_OCD_PULLDOWN_OFFSET_MAX &&
	     ocd_pulldown_offset != GDDR_CA_OCD_PULLDOWN_UNSET)) {
		LOG_WRN("GDDR %d reported out-of-range CA settings: vrefc_offset=0x%x "
			"termination_offset=%d ocd_pulldown_offset=0x%x; not latching",
			gddr_inst, vrefc_offset, termination_offset, ocd_pulldown_offset);
		return false;
	}

	gddr_cal_entry_t *entry = &gddr_asic_cal[gddr_inst];

	if (entry->valid && entry->ca_vrefc_offset == vrefc_offset &&
	    entry->ca_termination_offset == termination_offset &&
	    entry->ca_ocd_pulldown_offset == ocd_pulldown_offset) {
		return false;
	}

	*entry = (gddr_cal_entry_t){
		.ca_vrefc_offset = vrefc_offset,
		.ca_termination_offset = termination_offset,
		.ca_ocd_pulldown_offset = ocd_pulldown_offset,
		.valid = 1,
	};
	LOG_INF("GDDR %d CA settings changed: vrefc_offset=0x%x termination_offset=%d "
		"ocd_pulldown_offset=0x%x",
		gddr_inst, vrefc_offset, termination_offset, ocd_pulldown_offset);
	return true;
}

/* Write the cached cal table to the gddrcal flash partition. */
static void WriteGddrCaSettings(void)
{
	int rc = gddr_cal_write(&gddr_cal_table);

	if (rc < 0) {
		LOG_WRN("%s() failed: %d", "gddr_cal_write", rc);
	} else {
		LOG_INF("Latched updated GDDR CA settings to flash");
	}
}
#endif /* CONFIG_TT_BH_ARC_GDDR_CA_LATCH */

static int gddr_training(void)
{
	SetPostCode(POST_CODE_SRC_CMFW, POST_CODE_ARC_INIT_STEPE);

	/* Check GDDR training status. */
	if (IS_ENABLED(CONFIG_TT_SMC_RECOVERY) || !IS_ENABLED(CONFIG_ARC)) {
		return 0;
	}

	/* In cable fault mode, GDDR tiles are clock-gated - skip training
	 * since tiles are not active.
	 */
	if (is_cable_fault_mode()) {
		return 0;
	}

	bool init_errors = false;
#ifdef CONFIG_TT_BH_ARC_GDDR_CA_LATCH
	bool cal_dirty = false;
#endif
	k_timepoint_t timeout = sys_timepoint_calc(K_MSEC(MRISC_INIT_TIMEOUT));

	for (uint8_t gddr_inst = 0; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(GetDramMask(), gddr_inst)) {
			int error = CheckGddrTraining(gddr_inst, timeout);

			if (error == -ETIMEDOUT) {
				LOG_ERR("GDDR instance %d timed out during training", gddr_inst);
				init_errors = true;
			} else if (error) {
				LOG_ERR("GDDR instance %d failed training", gddr_inst);
				init_errors = true;
			} else {
#ifdef CONFIG_TT_BH_ARC_GDDR_CA_LATCH
				cal_dirty |= LatchGddrCaSettings(gddr_inst);
#endif
			}
		}
	}

	if (!init_errors) {
		/* this is needed to securely wipe DRAM */
		if (CheckGddrHwTest() < 0) {
			LOG_ERR("GDDR HW test failed");
			record_init_failure(INIT_STAGE_GDDR_TRAIN);
			return -EIO;
		}

#ifdef CONFIG_TT_BH_ARC_GDDR_CA_LATCH
		/* Only now are the new settings known to survive a memory test. Persisting
		 * them earlier would let a CA choice that trains but cannot hold data be
		 * seeded back on every subsequent boot.
		 */
		if (cal_dirty) {
			WriteGddrCaSettings();
		}
#endif
	} else {
		record_init_failure(INIT_STAGE_GDDR_TRAIN);
	}

	return 0;
}

static int32_t mrisc_message(uint32_t op_code, uint32_t instance_mask, uint32_t timeout_ms,
			     const char *op_desc)
{
	for (uint8_t gddr_inst = 0U; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(instance_mask, gddr_inst)) {

			int ret = check_mrisc_busy(gddr_inst);

			if (ret != 0) {
				return ret;
			}
			MriscRegWrite32(gddr_inst, MRISC_MSG_REGISTER, op_code);
		}
	}
	k_timepoint_t timeout = sys_timepoint_calc(K_MSEC(timeout_ms));

	for (uint8_t gddr_inst = 0U; gddr_inst < NUM_GDDR; gddr_inst++) {
		if (IS_BIT_SET(instance_mask, gddr_inst)) {

			int ret = wait_mrisc_not_busy(gddr_inst, timeout, op_desc);

			if (ret != 0) {
				return ret;
			}
		}
	}

	return 0;
}

int32_t set_mrisc_power_setting(bool on)
{
	/*
	 * Galaxy/UBB stays out of GDDR PHY powerdown (self-refresh).
	 */
	if (!on && bh_chip_info_is_ubb()) {
		LOG_WRN_ONCE("Skipping GDDR PHY powerdown on Galaxy");
		return 0;
	}

	uint32_t op_code = on ? MRISC_MSG_TYPE_PHY_WAKEUP : MRISC_MSG_TYPE_PHY_POWERDOWN;

	return mrisc_message(op_code, GetDramMask(), MRISC_POWER_SETTING_TIMEOUT_MS,
			     "power_setting");
}

SYS_INIT_APP(gddr_training);

static void assert_mrisc_soft_reset(uint8_t gddr_inst)
{
	const uint32_t kSoftReset0Addr = 0xFFB121B0;
	const uint32_t kAllRiscSoftReset = 0x47800;

	for (uint8_t noc_node = 0; noc_node < NUM_MRISC_NOC2AXI_PORT; noc_node++) {
		uint8_t x, y;

		GetGddrNocCoords(gddr_inst, noc_node, 0, &x, &y);
		NOC2AXITlbSetup(0, MRISC_SETUP_TLB, x, y, kSoftReset0Addr);
		NOC2AXIWrite32(0, MRISC_SETUP_TLB, kSoftReset0Addr, kAllRiscSoftReset);
	}
}

/**
 * @brief Toggle GDDR MRISC reset, re-train, and re-run BIST
 *
 * Sequence:
 *   1) Assert MRISC soft reset
 *   2) Release MRISC reset
 *   3) Wait for GDDR training completion
 *   4) Re-run BIST
 *   5) If PHY was powered down, issue PHY wakeup
 */
static uint8_t toggle_gddr_reset(const union request *req, struct response *rsp)
{
	uint32_t gddr_inst = req->gddr_reset.gddr_inst;
	bool original_mrisc_state;
	int rc;

	bh_power_state_get(BH_POWER_DOMAIN_MRISC, &original_mrisc_state);

	if (gddr_inst >= NUM_GDDR) {
		rsp->data[1] = GDDR_RESET_ERR_INVALID_INST;
		return 1;
	}

	if (!IS_BIT_SET(tile_enable.gddr_enabled, gddr_inst)) {
		rsp->data[1] = GDDR_RESET_ERR_HARVESTED;
		return 1;
	}

	if (!IS_BIT_SET(GetDramMask(), gddr_inst)) {
		rsp->data[1] = GDDR_RESET_ERR_MASKED;
		return 1;
	}

	gddr_bist.complete &= ~BIT(gddr_inst);
	gddr_bist.failed &= ~BIT(gddr_inst);

	if (!original_mrisc_state) {
		rc = set_mrisc_power_setting(true);
		if (rc < 0) {
			rsp->data[1] = GDDR_RESET_ERR_POWERDOWN;
			return 1;
		}
	}

	assert_mrisc_soft_reset(gddr_inst);

	MriscRegWrite32(gddr_inst, MRISC_INIT_STATUS, MRISC_INIT_BEFORE);
	ReleaseMriscReset(gddr_inst);

	k_timepoint_t timeout = sys_timepoint_calc(K_MSEC(MRISC_INIT_TIMEOUT));

	rc = CheckGddrTraining(gddr_inst, timeout);
	if (rc < 0) {
		rsp->data[1] = GDDR_RESET_ERR_TRAINING;
		return 1;
	}

	rc = StartHwMemtest(gddr_inst, 26, 0, 0);
	if (rc < 0) {
		rsp->data[1] = GDDR_RESET_ERR_BIST;
		return 1;
	}

	timeout = sys_timepoint_calc(K_MSEC(MRISC_MEMTEST_TIMEOUT));
	rc = CheckHwMemtestResult(gddr_inst, timeout);
	if (rc < 0) {
		rsp->data[1] = GDDR_RESET_ERR_BIST;
		return 1;
	}

	if (!original_mrisc_state) {
		rc = set_mrisc_power_setting(false);
		if (rc < 0) {
			rsp->data[1] = GDDR_RESET_ERR_POWERDOWN;
			return 1;
		}
	}

	rsp->data[1] = 0;
	return 0;
}

#ifndef CONFIG_TT_SMC_RECOVERY
REGISTER_MESSAGE(TT_SMC_MSG_TOGGLE_GDDR_RESET, toggle_gddr_reset);
#endif
