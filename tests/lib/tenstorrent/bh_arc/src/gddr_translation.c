/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "gddr.h"
#include "noc.h"
#include "noc_init.h"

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

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	ClearNocTranslation();
}

ZTEST_SUITE(gddr_translation, NULL, NULL, NULL, after, NULL);
