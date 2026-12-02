/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/misc/bh_fwtable.h>
#include <zephyr/ztest.h>

#include "gddr.h"
#include "harvesting.h"
#include "noc.h"
#include "noc_init.h"
#include "telemetry.h"
#include "telemetry_platform.h"

#define GDDR_PER_COLUMN   (NUM_GDDR / 2)
#define UNIFORM_ROWS      0xF0200202
#define UNIFORM_ROWS_FULL 0x20200202 /* No GDDR harvested. */

static const struct device *const fwtable_dev = DEVICE_DT_GET(DT_NODELABEL(fwtable));

struct gddr_port {
	uint8_t inst; /* 0-7 */
	uint8_t port; /* 0-2 */
};

static const uint8_t kBadGddrCases[] = {NO_BAD_GDDR, 0, 1, 2, 3, 4, 5, 6, 7};

/* bank is 0-7, but interpreted in pre-translation space.
 * row is 0-2 in NOC0 order (not the HW port index)
 */
static struct gddr_port translated_gddr_port(uint8_t bank, uint8_t row)
{
	uint8_t logical_x = GDDR_LOGICAL_X + bank / GDDR_PER_COLUMN;
	uint8_t logical_y =
		GDDR_LOGICAL_Y + NUM_MRISC_NOC2AXI_PORT * (bank % GDDR_PER_COLUMN) + row;
	uint8_t x, y;

	NocLogicalToPhysical(logical_x, logical_y, &x, &y);

	for (uint8_t inst = 0; inst < NUM_GDDR; inst++) {
		for (uint8_t port = 0; port < NUM_MRISC_NOC2AXI_PORT; port++) {
			uint8_t gddr_x, gddr_y;

			GetGddrNocCoords(inst, port, 0, &gddr_x, &gddr_y);
			if (gddr_x == x && gddr_y == y) {
				return (struct gddr_port){inst, port};
			}
		}
	}

	zassert_unreachable("bank %u row %u translates to %u-%u, not a GDDR port", bank, row, x, y);
	return (struct gddr_port){0};
}

/* For each choice of GDDR harvesting case (kBadGddrCases[]), verify
 * that translation has put it in the place GetGddrTranslatedSlot says
 * it should go.
 */
ZTEST(gddr_translation, test_translated_slot)
{
	ARRAY_FOR_EACH_PTR(kBadGddrCases, bad_gddr) {
		InitNocTranslation(0, 0, *bad_gddr, 0);

		for (uint8_t inst = 0; inst < NUM_GDDR; inst++) {
			uint8_t col, slot;

			GetGddrTranslatedSlot(*bad_gddr, inst, &col, &slot);

			bool east = (inst >= GDDR_PER_COLUMN);
			uint8_t bank_x = GDDR_LOGICAL_X + col;
			uint8_t bank_y = GDDR_LOGICAL_Y + NUM_MRISC_NOC2AXI_PORT * slot;

			for (uint8_t port = 0; port < NUM_MRISC_NOC2AXI_PORT; port++) {
				uint8_t row = east ? NUM_MRISC_NOC2AXI_PORT - 1 - port : port;
				uint8_t x, y, gddr_x, gddr_y;

				NocLogicalToPhysical(bank_x, bank_y + row, &x, &y);
				GetGddrNocCoords(inst, port, 0, &gddr_x, &gddr_y);
				zassert_true(x == gddr_x && y == gddr_y, "bad %u gddr%u port %u",
					     *bad_gddr, inst, port);
			}
		}
	}
}

/* Expected MRISC telemetry for each harvested GDDR. */
struct mrisc_case {
	uint8_t bad_gddr;
	uint32_t legacy_ports;  /* TAG_GDDR_MRISC_NOC2AXI_PORT */
	uint32_t legacy_rows;   /* TAG_GDDR_MRISC_TRANSLATED_ROW */
	uint32_t uniform_ports; /* TAG_GDDR_MRISC_NOC2AXI_PORT with HARVEST_UNIFORM */
};

/* clang-format off */
static const struct mrisc_case kMriscCases[] = {
	{NO_BAD_GDDR, 0x00001110, 0x22221110, 0x02020202},
	{0,           0x0000111F, 0xF1112222, 0x0202020F},
	{1,           0x000011F0, 0xF1102222, 0x022002F0},
	{2,           0x00001F10, 0xF1102222, 0x02200F20},
	{3,           0x0000F110, 0xF1102222, 0x2020F020},
	{4,           0x000F1110, 0xF2220111, 0x202F2020},
	{5,           0x00F01110, 0xF2221110, 0x20F22002},
	{6,           0x0F001110, 0xF2221110, 0x2F022002},
	{7,           0xF0001110, 0xF2221110, 0xF2020202},
};
/* clang-format on */

static FwTable *fw_table(void)
{
	return (FwTable *)tt_bh_fwtable_get_fw_table(fwtable_dev);
}

/* Harvest bad_gddr the way boot does: MRISC ports, telemetry and translation all follow it. */
static void harvest_gddr(uint8_t bad_gddr)
{
	tile_enable.gddr_enabled = BIT_MASK(NUM_GDDR);
	if (bad_gddr != NO_BAD_GDDR) {
		tile_enable.gddr_enabled &= ~BIT(bad_gddr);
	}

	init_gddr_mrisc_noc2axi_ports();
	telemetry_platform_write_static(GetTelemetryTag(TAG_CM_FW_VERSION));
	InitNocTranslation(0, 0, GetBadGddr(), 0);
}

/* Check the MRISC ports and both telemetry tags. */
static void check_mrisc(uint8_t bad_gddr, uint32_t ports, uint32_t rows)
{
	uint32_t tag_ports = GetTelemetryTag(TAG_GDDR_MRISC_NOC2AXI_PORT);
	uint32_t tag_rows = GetTelemetryTag(TAG_GDDR_MRISC_TRANSLATED_ROW);

	zassert_equal(tag_ports, ports, "bad %u: ports %08x", bad_gddr, tag_ports);
	zassert_equal(tag_rows, rows, "bad %u: rows %08x", bad_gddr, tag_rows);

	for (uint8_t inst = 0; inst < NUM_GDDR; inst++) {
		if (inst != bad_gddr) {
			zassert_equal(get_gddr_mrisc_noc2axi_port(inst),
				      (ports >> (4 * inst)) & 0xF, "bad %u gddr%u", bad_gddr, inst);
		}
	}
}

/* Check the translation telemetry against the translation actually programmed, by looking up
 * every translated GDDR row with NocLogicalToPhysical:
 * - TAG_NOC_TRANSLATION is set.
 * - Each slot holds the 3 ports of one GDDR, in port order at X=17/18 for GDDR 0-3 and reverse
 *   port order for GDDR 4-7, and each GDDR is in exactly one slot.
 * - The disabled GDDR, if any, is in the last slot, (18, 21-23). With none disabled, GDDR 0 is
 *   in the first slot.
 * - TAG_GDDR_MRISC_TRANSLATED_ROW points at the port TAG_GDDR_MRISC_NOC2AXI_PORT reports for
 *   that GDDR, and is 0xF exactly for the slot of a GDDR that TAG_ENABLED_GDDR reports disabled.
 */
static void check_translation_telemetry(uint8_t bad_gddr)
{
	uint32_t enabled = GetTelemetryTag(TAG_ENABLED_GDDR);
	uint32_t tag_ports = GetTelemetryTag(TAG_GDDR_MRISC_NOC2AXI_PORT);
	uint32_t tag_rows = GetTelemetryTag(TAG_GDDR_MRISC_TRANSLATED_ROW);
	uint8_t seen_inst = 0;

	zassert_equal(GetTelemetryTag(TAG_NOC_TRANSLATION), 1, "bad %u", bad_gddr);

	for (uint8_t slot = 0; slot < NUM_GDDR; slot++) {
		uint8_t inst = translated_gddr_port(slot, 0).inst;
		bool east = (inst >= GDDR_PER_COLUMN);
		uint8_t mrisc_row = (tag_rows >> (4 * slot)) & 0xF;
		uint8_t mrisc_port = (tag_ports >> (4 * inst)) & 0xF;

		zassert_false(seen_inst & BIT(inst), "bad %u: gddr%u in two slots", bad_gddr, inst);
		seen_inst |= BIT(inst);

		for (uint8_t row = 0; row < NUM_MRISC_NOC2AXI_PORT; row++) {
			struct gddr_port p = translated_gddr_port(slot, row);

			zassert_equal(p.inst, inst, "bad %u slot %u", bad_gddr, slot);
			zassert_equal(p.port, east ? NUM_MRISC_NOC2AXI_PORT - 1 - row : row,
				      "bad %u slot %u row %u", bad_gddr, slot, row);
		}

		if (!IS_BIT_SET(enabled, inst)) {
			zassert_equal(inst, bad_gddr, "bad %u: gddr%u disabled", bad_gddr, inst);
			zassert_equal(slot, NUM_GDDR - 1, "bad %u: in slot %u", bad_gddr, slot);
			zassert_equal(mrisc_row, 0xF, "bad %u: rows %08x", bad_gddr, tag_rows);
			zassert_equal(mrisc_port, 0xF, "bad %u: ports %08x", bad_gddr, tag_ports);
			continue;
		}

		zassert_true(mrisc_row < NUM_MRISC_NOC2AXI_PORT, "bad %u slot %u: rows %08x",
			     bad_gddr, slot, tag_rows);
		zassert_equal(translated_gddr_port(slot, mrisc_row).port, mrisc_port,
			      "bad %u slot %u: rows %08x ports %08x", bad_gddr, slot, tag_rows,
			      tag_ports);
	}

	if (bad_gddr == NO_BAD_GDDR) {
		zassert_equal(enabled, BIT_MASK(NUM_GDDR));
		zassert_equal(translated_gddr_port(0, 0).inst, 0);
	} else {
		zassert_equal(enabled, BIT_MASK(NUM_GDDR) & ~BIT(bad_gddr), "bad %u", bad_gddr);
	}
}

ZTEST(gddr_translation, test_translation_telemetry)
{
	static const FwTable_DramTable_MriscPortLayout kLayouts[] = {
		FwTable_DramTable_MriscPortLayout_LEGACY,
		FwTable_DramTable_MriscPortLayout_HARVEST_UNIFORM,
	};

	ARRAY_FOR_EACH_PTR(kLayouts, layout) {
		fw_table()->dram_table.mrisc_port_layout = *layout;

		ARRAY_FOR_EACH_PTR(kBadGddrCases, bad_gddr) {
			harvest_gddr(*bad_gddr);
			check_translation_telemetry(*bad_gddr);
		}
	}
}

ZTEST(gddr_translation, test_mrisc_legacy)
{
	ARRAY_FOR_EACH_PTR(kMriscCases, c) {
		harvest_gddr(c->bad_gddr);
		check_mrisc(c->bad_gddr, c->legacy_ports, c->legacy_rows);
	}
}

ZTEST(gddr_translation, test_mrisc_uniform)
{
	fw_table()->dram_table.mrisc_port_layout =
		FwTable_DramTable_MriscPortLayout_HARVEST_UNIFORM;

	ARRAY_FOR_EACH_PTR(kMriscCases, c) {
		harvest_gddr(c->bad_gddr);
		check_mrisc(c->bad_gddr, c->uniform_ports,
			    c->bad_gddr == NO_BAD_GDDR ? UNIFORM_ROWS_FULL : UNIFORM_ROWS);
	}
}

ZTEST(gddr_translation, test_mrisc_uniform_fallback)
{
	fw_table()->dram_table.mrisc_port_layout =
		FwTable_DramTable_MriscPortLayout_HARVEST_UNIFORM;

	/* Two GDDR disabled. */
	harvest_gddr(1);
	tile_enable.gddr_enabled &= ~BIT(5);
	init_gddr_mrisc_noc2axi_ports();
	telemetry_platform_write_static(GetTelemetryTag(TAG_CM_FW_VERSION));
	zassert_equal(GetTelemetryTag(TAG_GDDR_MRISC_NOC2AXI_PORT), 0x00F011F0);

	/* No NOC translation on the board. */
	fw_table()->feature_enable.noc_translation_en = false;
	harvest_gddr(3);
	zassert_equal(GetTelemetryTag(TAG_GDDR_MRISC_NOC2AXI_PORT), 0x0000F110);

	/* Unknown layout. */
	fw_table()->feature_enable.noc_translation_en = true;
	fw_table()->dram_table.mrisc_port_layout =
		FwTable_DramTable_MriscPortLayout_HARVEST_UNIFORM + 1;
	harvest_gddr(3);
	zassert_equal(GetTelemetryTag(TAG_GDDR_MRISC_NOC2AXI_PORT), 0x0000F110);
}

ZTEST(gddr_translation, test_mrisc_rows_without_translation)
{
	harvest_gddr(3);
	ClearNocTranslation();
	zassert_equal(GetTelemetryTag(TAG_GDDR_MRISC_TRANSLATED_ROW), UINT32_MAX);

	/* As when the board has translation disabled. */
	telemetry_platform_write_static(GetTelemetryTag(TAG_CM_FW_VERSION));
	zassert_equal(GetTelemetryTag(TAG_GDDR_MRISC_TRANSLATED_ROW), UINT32_MAX);
	zassert_equal(GetTelemetryTag(TAG_GDDR_MRISC_NOC2AXI_PORT), 0x0000F110);
}

static uint8_t boot_gddr_enabled;
static FwTable boot_fw_table;

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	boot_gddr_enabled = tile_enable.gddr_enabled;
	boot_fw_table = *fw_table();
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	tile_enable.gddr_enabled = boot_gddr_enabled;
	*fw_table() = boot_fw_table;
	init_gddr_mrisc_noc2axi_ports();
	telemetry_platform_write_static(GetTelemetryTag(TAG_CM_FW_VERSION));
	ClearNocTranslation();
}

ZTEST_SUITE(gddr_translation, NULL, NULL, before, after, NULL);
