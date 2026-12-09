/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "functional_efuse.h"
#include "telemetry.h"

#define SUBSTRATE_A1 (('A' << 8) | '1')
#define SUBSTRATE_A3 (('A' << 8) | '3')

/* First 4 characters of lot "T3U657", which is in the incorrectly fused A3 lot list */
#define A3_LOT_WORD0 0x36553354

/*
 * The simulated efuse always holds an A1 substrate version. A lot from the incorrectly fused
 * list (efuse_a3_lot.overlay scenario) must be reported as A3, any other lot as A1.
 */
ZTEST(telemetry, test_substrate_version)
{
	bool a3_lot = READ_FUNCTIONAL_EFUSE(LOT_ID_0) == A3_LOT_WORD0;

	zassert_true(GetTelemetryTagValid(TAG_SUBSTRATE_VERSION));
	zassert_equal(GetTelemetryTag(TAG_SUBSTRATE_VERSION), a3_lot ? SUBSTRATE_A3 : SUBSTRATE_A1);
}

ZTEST_SUITE(telemetry, NULL, NULL, NULL, NULL, NULL);
