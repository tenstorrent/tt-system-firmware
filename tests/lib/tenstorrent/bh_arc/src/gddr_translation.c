/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "gddr.h"
#include "harvesting.h"
#include "noc.h"
#include "noc_init.h"
#include "telemetry.h"
#include "telemetry_platform.h"

#define GDDR_PER_COLUMN (NUM_GDDR / 2)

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

/* For each choice of GDDR harvesting case (kBadGddrCases[]):
 * - Verify that each GDDR bank is placed once in pre-translation coords.
 * - Verify that the NOC2AXI ports are placed in the expected order.
 */
ZTEST(gddr_translation, test_bank_layout)
{
	ARRAY_FOR_EACH_PTR(kBadGddrCases, bad_gddr) {
		uint8_t seen_inst = 0;

		InitNocTranslation(0, 0, *bad_gddr, 0);

		for (uint8_t bank = 0; bank < NUM_GDDR; bank++) {
			uint8_t inst = translated_gddr_port(bank, 0).inst;
			bool east = (inst >= GDDR_PER_COLUMN);

			zassert_false(seen_inst & BIT(inst), "bad %u: gddr%u in two banks",
				      *bad_gddr, inst);
			seen_inst |= BIT(inst);

			/* Rows are in west port order; east numbers its ports the other way. */
			for (uint8_t row = 0; row < NUM_MRISC_NOC2AXI_PORT; row++) {
				struct gddr_port p = translated_gddr_port(bank, row);

				zassert_equal(p.inst, inst, "bad %u bank %u", *bad_gddr, bank);
				zassert_equal(p.port, east ? NUM_MRISC_NOC2AXI_PORT - 1 - row : row,
					      "bad %u bank %u row %u", *bad_gddr, bank, row);
			}
		}

		if (*bad_gddr == NO_BAD_GDDR) {
			/* West column first. */
			zassert_equal(translated_gddr_port(0, 0).inst, 0);
		} else {
			/* The bad GDDR is the last bank. */
			zassert_equal(translated_gddr_port(NUM_GDDR - 1, 0).inst, *bad_gddr);
		}
	}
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
	uint32_t legacy_ports; /* TAG_GDDR_MRISC_NOC2AXI_PORT */
	uint32_t legacy_rows;  /* TAG_GDDR_MRISC_TRANSLATED_ROW */
};

/* clang-format off */
static const struct mrisc_case kMriscCases[] = {
	{NO_BAD_GDDR, 0x00001110, 0x22221110},
	{0,           0x0000111F, 0xF1112222},
	{1,           0x000011F0, 0xF1102222},
	{2,           0x00001F10, 0xF1102222},
	{3,           0x0000F110, 0xF1102222},
	{4,           0x000F1110, 0xF2220111},
	{5,           0x00F01110, 0xF2221110},
	{6,           0x0F001110, 0xF2221110},
	{7,           0xF0001110, 0xF2221110},
};
/* clang-format on */

/* Harvest bad_gddr the way boot does: MRISC ports, telemetry and translation all follow it. */
static void harvest_gddr(uint8_t bad_gddr)
{
	tile_enable.gddr_enabled = BIT_MASK(NUM_GDDR);
	if (bad_gddr != NO_BAD_GDDR) {
		tile_enable.gddr_enabled &= ~BIT(bad_gddr);
	}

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

ZTEST(gddr_translation, test_mrisc_legacy)
{
	ARRAY_FOR_EACH_PTR(kMriscCases, c) {
		harvest_gddr(c->bad_gddr);
		check_mrisc(c->bad_gddr, c->legacy_ports, c->legacy_rows);
	}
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

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	boot_gddr_enabled = tile_enable.gddr_enabled;
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	tile_enable.gddr_enabled = boot_gddr_enabled;
	telemetry_platform_write_static(GetTelemetryTag(TAG_CM_FW_VERSION));
	ClearNocTranslation();
}

ZTEST_SUITE(gddr_translation, NULL, NULL, before, after, NULL);
