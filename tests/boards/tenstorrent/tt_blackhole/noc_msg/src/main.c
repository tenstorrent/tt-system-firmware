/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <tenstorrent/msgqueue.h>
#include <tenstorrent/smc_msg.h>

#include "noc_init.h"

/*
 * Tensix L1 address for the test pattern. Must not overlap firmware-used
 * locations: TRISC code starts at 0x6000, the sync counter is at 0x110000.
 * Matches the address the noc2axi_broadcast test uses for the same reason.
 */
#define TEST_L1_ADDR 0x100ull
#define TEST_PATTERN 0xC0FFEE00u

/*
 * Every case here drives NOC ring 0 only. Ring 1 is deliberately left alone:
 * the handler takes pre-translation coordinates, GetEnabledTensix() hands back
 * ring 0 ones, and getting a ring 1 coordinate wrong would not fail the
 * assertion -- it would issue a read to a tile that never responds, which
 * stalls ARC with no bus timeout and takes the test harness down with it.
 */
#define TEST_NOC_ID 0

static void noc_msg_exchange(uint8_t op, uint8_t noc_id, uint8_t x, uint8_t y, uint64_t addr,
			     uint32_t write_data, uint32_t count, struct response *rsp)
{
	union request req = {0};

	req.noc_transaction.command_code = TT_SMC_MSG_NOC_TRANSACTION;
	req.noc_transaction.op = op;
	req.noc_transaction.noc_id = noc_id;
	req.noc_transaction.x = x;
	req.noc_transaction.y = y;
	req.noc_transaction.addr_lo = (uint32_t)addr;
	req.noc_transaction.addr_hi = (uint32_t)(addr >> 32);
	req.noc_transaction.write_data = write_data;
	req.noc_transaction.count = count;

	zassert_ok(msgqueue_request_push(0, &req), "failed to queue request");
	process_message_queues();
	zassert_ok(msgqueue_response_pop(0, rsp), "failed to read response");
}

/*
 * The point of the whole message: ARC originates a NOC write and a NOC read to
 * a tile it chooses. If this passes, the ARC tile's NIU master half has moved
 * traffic, which is the one thing it never does during normal operation.
 */
ZTEST(noc_msg, test_write_then_read_roundtrip)
{
	struct response rsp = {0};
	uint8_t x;
	uint8_t y;

	GetEnabledTensix(&x, &y);

	noc_msg_exchange(NOC_TRANSACTION_OP_WRITE32, TEST_NOC_ID, x, y, TEST_L1_ADDR, TEST_PATTERN,
			 1, &rsp);
	zassert_equal(rsp.data[0], 0, "write to NOC(%u,%u) failed with status 0x%x", x, y,
		      rsp.data[0]);

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, TEST_NOC_ID, x, y, TEST_L1_ADDR, 0, 1, &rsp);
	zassert_equal(rsp.data[0], 0, "read from NOC(%u,%u) failed with status 0x%x", x, y,
		      rsp.data[0]);
	zassert_equal(rsp.data[1], TEST_PATTERN, "NOC(%u,%u): read back 0x%08x, expected 0x%08x", x,
		      y, rsp.data[1], TEST_PATTERN);
}

/* count == 0 must behave as count == 1 rather than skipping the transaction. */
ZTEST(noc_msg, test_zero_count_performs_one_transaction)
{
	struct response rsp = {0};
	uint8_t x;
	uint8_t y;

	GetEnabledTensix(&x, &y);

	noc_msg_exchange(NOC_TRANSACTION_OP_WRITE32, TEST_NOC_ID, x, y, TEST_L1_ADDR,
			 TEST_PATTERN + 1, 0, &rsp);
	zassert_equal(rsp.data[0], 0, "write failed with status 0x%x", rsp.data[0]);

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, TEST_NOC_ID, x, y, TEST_L1_ADDR, 0, 0, &rsp);
	zassert_equal(rsp.data[0], 0, "read failed with status 0x%x", rsp.data[0]);
	zassert_equal(rsp.data[1], TEST_PATTERN + 1, "read back 0x%08x, expected 0x%08x",
		      rsp.data[1], TEST_PATTERN + 1);
}

/*
 * Repeated reads must all land. The returned word is the last one read, so a
 * correct run is indistinguishable from count == 1 by its payload alone -- what
 * this actually guards is that a count > 1 does not fault or hang.
 */
ZTEST(noc_msg, test_repeat_count)
{
	struct response rsp = {0};
	uint8_t x;
	uint8_t y;

	GetEnabledTensix(&x, &y);

	noc_msg_exchange(NOC_TRANSACTION_OP_WRITE32, TEST_NOC_ID, x, y, TEST_L1_ADDR,
			 TEST_PATTERN + 2, 8, &rsp);
	zassert_equal(rsp.data[0], 0, "repeated write failed with status 0x%x", rsp.data[0]);

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, TEST_NOC_ID, x, y, TEST_L1_ADDR, 0, 8, &rsp);
	zassert_equal(rsp.data[0], 0, "repeated read failed with status 0x%x", rsp.data[0]);
	zassert_equal(rsp.data[1], TEST_PATTERN + 2, "read back 0x%08x, expected 0x%08x",
		      rsp.data[1], TEST_PATTERN + 2);
}

/*
 * Rejections must happen before the TLB is programmed and the access issued --
 * these are the cases where a bad request would otherwise reach the NOC.
 */
ZTEST(noc_msg, test_rejects_bad_requests)
{
	struct response rsp = {0};
	uint8_t x;
	uint8_t y;

	GetEnabledTensix(&x, &y);

	noc_msg_exchange(0x7F, TEST_NOC_ID, x, y, TEST_L1_ADDR, 0, 1, &rsp);
	zexpect_not_equal(rsp.data[0], 0, "unknown op was accepted");

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, 2, x, y, TEST_L1_ADDR, 0, 1, &rsp);
	zexpect_not_equal(rsp.data[0], 0, "noc_id 2 was accepted");

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, TEST_NOC_ID, 32, y, TEST_L1_ADDR, 0, 1, &rsp);
	zexpect_not_equal(rsp.data[0], 0, "x == 32 was accepted");

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, TEST_NOC_ID, x, 32, TEST_L1_ADDR, 0, 1, &rsp);
	zexpect_not_equal(rsp.data[0], 0, "y == 32 was accepted");

	noc_msg_exchange(NOC_TRANSACTION_OP_READ32, TEST_NOC_ID, x, y, TEST_L1_ADDR + 1, 0, 1,
			 &rsp);
	zexpect_not_equal(rsp.data[0], 0, "misaligned address was accepted");
}

ZTEST_SUITE(noc_msg, NULL, NULL, NULL, NULL, NULL);
