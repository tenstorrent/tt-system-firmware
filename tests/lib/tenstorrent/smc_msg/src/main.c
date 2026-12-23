/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Tests for the SMC messaging core, playing the host's part over a fake transport: "host memory"
 * is an array here, reached by IOVA, and doorbells are posted directly.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>
#include <zephyr/ztest.h>

#include <tenstorrent/smc_msg_core.h>

#define HOST_IOVA     0x40000000ull
#define HOST_MEM_SIZE (64 * 1024)
#define POOL_IOVA     HOST_IOVA
#define BULK_IOVA     (HOST_IOVA + 32 * 1024)
#define BULK_SIZE     (16 * 1024)
#define MAX_BULK      (8 * 1024)
#define FW_EPOCH      0x5eed1234u
#define LOG2N         6 /* asks for 64; prj.conf caps firmware at 16 */
#define SLOTS         16
#define WAIT_MS       2000

static uint8_t host_mem[HOST_MEM_SIZE] __aligned(4096);
static atomic_t msi_count;
static atomic_t fail_host_io;
static uint16_t seq;
static uint32_t teardown_seq;

static uint8_t *host_ptr(uint64_t iova, size_t len)
{
	if (iova < HOST_IOVA || iova + len > HOST_IOVA + HOST_MEM_SIZE) {
		return NULL;
	}
	return &host_mem[iova - HOST_IOVA];
}

static int fake_read(uint64_t iova, void *dst, size_t len)
{
	uint8_t *p = host_ptr(iova, len);

	if (p == NULL || atomic_get(&fail_host_io)) {
		return -EIO;
	}
	memcpy(dst, p, len);
	return 0;
}

static int fake_write(uint64_t iova, const void *src, size_t len)
{
	uint8_t *p = host_ptr(iova, len);

	if (p == NULL || atomic_get(&fail_host_io)) {
		return -EIO;
	}
	memcpy(p, src, len);
	return 0;
}

static int fake_flush(void)
{
	return 0;
}

static void fake_msi(void)
{
	atomic_inc(&msi_count);
}

static const struct smc_msg_transport fake_transport = {
	.host_read = fake_read,
	.host_write = fake_write,
	.host_flush = fake_flush,
	.raise_msi = fake_msi,
	.fw_epoch = FW_EPOCH,
	.max_bulk = MAX_BULK,
	.fw_version = 0x01020304,
};

static volatile struct smc_msg_ctrl *ctrl(void)
{
	return (volatile struct smc_msg_ctrl *)host_ptr(POOL_IOVA, SMC_MSG_CTRL_SIZE);
}

static volatile struct smc_msg_frame *frame(uint16_t slot)
{
	return (volatile struct smc_msg_frame *)host_ptr(POOL_IOVA + SMC_MSG_SLOT_OFFSET(slot),
							 SMC_MSG_SLOT_SIZE);
}

static bool wait_for(volatile uint32_t *word, uint32_t value, int ms)
{
	int64_t end = k_uptime_get() + ms;

	while (*word != value) {
		if (k_uptime_get() > end) {
			return false;
		}
		k_msleep(1);
	}
	return true;
}

static void setup_pool(void)
{
	memset(host_ptr(POOL_IOVA, SMC_MSG_POOL_SIZE(SLOTS)), 0, SMC_MSG_POOL_SIZE(SLOTS));
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_POOL_SETUP(POOL_IOVA, LOG2N)));
	zassert_true(wait_for(&ctrl()->magic, SMC_MSG_CTRL_MAGIC, WAIT_MS), "pool never set up");
}

static void teardown_pool(void)
{
	teardown_seq++;
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_POOL_TEARDOWN(teardown_seq)));
	zassert_true(wait_for(&ctrl()->teardown_ack, teardown_seq, WAIT_MS), "no teardown ack");
}

struct req {
	uint16_t opcode;
	uint16_t flags;
	uint8_t target;
	const void *args;
	uint16_t arg_len;
	uint64_t bulk_iova;
	uint32_t bulk_len;
};

/* Fill a slot and ring its doorbell. Returns the tag. */
static uint32_t submit(uint16_t slot, const struct req *r)
{
	volatile struct smc_msg_frame *f = frame(slot);
	uint32_t tag = SMC_MSG_TAG(++seq, slot);

	memset((void *)f, 0, sizeof(*f));
	f->req.tag = tag;
	f->req.opcode = r->opcode;
	f->req.target = r->target;
	f->req.flags = r->flags;
	f->req.arg_len = r->arg_len;
	f->req.bulk_iova = r->bulk_iova;
	f->req.bulk_len = r->bulk_len;
	if (r->args != NULL) {
		memcpy((void *)f->req.args, r->args, MIN(r->arg_len, SMC_MSG_ARGS_MAX));
	}

	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_SUBMIT(tag)));
	return tag;
}

static uint32_t wait_status(uint16_t slot, uint32_t tag)
{
	zassert_true(wait_for(&frame(slot)->cpl.completed, tag, WAIT_MS), "slot %u never completed",
		     slot);
	return frame(slot)->cpl.status;
}

static uint32_t ping(uint16_t slot, uint32_t value)
{
	struct smc_msg_PING_args args = {.value = value};
	struct req r = {.opcode = SMC_MSG_OP_PING, .args = &args, .arg_len = sizeof(args)};
	uint32_t tag = submit(slot, &r);
	struct smc_msg_PING_rsp rsp;

	zassert_equal(wait_status(slot, tag), SMC_MSG_STATUS_OK);
	zassert_equal(frame(slot)->cpl.rsp_len, sizeof(rsp));
	memcpy(&rsp, (const void *)frame(slot)->cpl.rsp, sizeof(rsp));
	return rsp.value;
}

static uint32_t sleep_req(uint16_t slot, uint32_t ms)
{
	struct smc_msg_TEST_SLEEP_args args = {.ms = ms};
	struct req r = {.opcode = SMC_MSG_OP_TEST_SLEEP, .args = &args, .arg_len = sizeof(args)};

	return submit(slot, &r);
}

static void *suite_setup(void)
{
	zassert_ok(smc_msg_init(&fake_transport));
	return NULL;
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);
	atomic_clear(&fail_host_io);
	setup_pool();
}

static void after_each(void *fixture)
{
	ARG_UNUSED(fixture);
	atomic_clear(&fail_host_io);
	/* Let anything still running finish, so it can't leak into the next test. */
	k_msleep(300);
	teardown_pool();
}

ZTEST_SUITE(smc_msg, NULL, suite_setup, before_each, after_each, NULL);

ZTEST(smc_msg, test_pool_setup)
{
	volatile struct smc_msg_ctrl *c = ctrl();
	uint32_t gen = c->pool_gen;

	zassert_equal(c->version, SMC_MSG_PROTO_VERSION);
	zassert_equal(c->num_slots, SLOTS, "firmware must clamp N to its maximum");
	zassert_equal(c->max_bulk, MAX_BULK);
	zassert_equal(c->fw_epoch, FW_EPOCH);
	zassert_equal(c->chiplets_ready, BIT(0));
	zassert_equal(c->err_bad_tag, 0);

	/* A second setup without a teardown replaces the pool. */
	setup_pool();
	zassert_equal(ctrl()->pool_gen, gen + 1);
}

ZTEST(smc_msg, test_ping)
{
	atomic_val_t msis = atomic_get(&msi_count);

	zassert_equal(ping(3, 41), 42);
	zassert_equal(frame(3)->cpl.received, SMC_MSG_RECEIVED_MAGIC);
	zassert_equal(atomic_get(&msi_count), msis + 1, "one MSI per completion");

	struct smc_msg_PING_rsp rsp;

	memcpy(&rsp, (const void *)frame(3)->cpl.rsp, sizeof(rsp));
	zassert_equal(rsp.fw_epoch, FW_EPOCH);
}

ZTEST(smc_msg, test_no_msi)
{
	struct smc_msg_PING_args args = {.value = 1};
	struct req r = {.opcode = SMC_MSG_OP_PING,
			.flags = SMC_MSG_FLAG_NO_MSI,
			.args = &args,
			.arg_len = sizeof(args)};
	atomic_val_t msis = atomic_get(&msi_count);

	zassert_equal(wait_status(0, submit(0, &r)), SMC_MSG_STATUS_OK);
	zassert_equal(atomic_get(&msi_count), msis);
}

ZTEST(smc_msg, test_get_info)
{
	struct req r = {.opcode = SMC_MSG_OP_GET_INFO};
	struct smc_msg_GET_INFO_rsp info;

	zassert_equal(wait_status(1, submit(1, &r)), SMC_MSG_STATUS_OK);
	memcpy(&info, (const void *)frame(1)->cpl.rsp, sizeof(info));
	zassert_equal(info.proto_version, SMC_MSG_PROTO_VERSION);
	zassert_equal(info.fw_version, 0x01020304);
	zassert_equal(info.num_slots, SLOTS);
	zassert_equal(info.pool_gen, ctrl()->pool_gen);
}

ZTEST(smc_msg, test_unknown_opcode)
{
	struct req bogus = {.opcode = 0x7777};
	struct req no_handler = {.opcode = SMC_MSG_OP_TELEM_START};

	zassert_equal(wait_status(0, submit(0, &bogus)), SMC_MSG_STATUS_UNKNOWN_OPCODE);
	zassert_equal(wait_status(1, submit(1, &no_handler)), SMC_MSG_STATUS_UNKNOWN_OPCODE);
}

ZTEST(smc_msg, test_bad_args)
{
	struct req too_long = {.opcode = SMC_MSG_OP_PING, .arg_len = SMC_MSG_ARGS_MAX + 1};
	struct req too_short = {.opcode = SMC_MSG_OP_PING, .arg_len = 2};
	struct req bad_flags = {.opcode = SMC_MSG_OP_GET_INFO, .flags = 0x80};
	uint32_t tag;

	zassert_equal(wait_status(0, submit(0, &too_long)), SMC_MSG_STATUS_BAD_ARGS);
	zassert_equal(wait_status(1, submit(1, &too_short)), SMC_MSG_STATUS_BAD_ARGS);
	zassert_equal(wait_status(2, submit(2, &bad_flags)), SMC_MSG_STATUS_BAD_ARGS);

	/* A reserved byte in the header is also refused. */
	tag = SMC_MSG_TAG(++seq, 3);
	memset((void *)frame(3), 0, SMC_MSG_SLOT_SIZE);
	frame(3)->req.tag = tag;
	frame(3)->req.opcode = SMC_MSG_OP_GET_INFO;
	frame(3)->req.reserved1[2] = 1;
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_SUBMIT(tag)));
	zassert_equal(wait_status(3, tag), SMC_MSG_STATUS_BAD_ARGS);

	zassert_equal(ctrl()->err_bad_args, 4);
}

ZTEST(smc_msg, test_bad_target)
{
	struct req r = {.opcode = SMC_MSG_OP_GET_INFO, .target = 1};

	zassert_equal(wait_status(0, submit(0, &r)), SMC_MSG_STATUS_BAD_TARGET);
}

ZTEST(smc_msg, test_bad_doorbells_are_dropped)
{
	volatile struct smc_msg_frame *f = frame(2);
	uint32_t tag = sleep_req(2, 0);

	zassert_equal(wait_status(2, tag), SMC_MSG_STATUS_OK);

	/* Tag mismatch: the frame says one thing, the doorbell another. */
	memset((void *)f, 0, sizeof(*f));
	f->req.tag = SMC_MSG_TAG(100, 2);
	f->req.opcode = SMC_MSG_OP_GET_INFO;
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_SUBMIT(SMC_MSG_TAG(101, 2))));

	/* Slot past N, and a doorbell whose slot disagrees with its tag. */
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_SUBMIT(SMC_MSG_TAG(1, SLOTS))));
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_SUBMIT(SMC_MSG_TAG(1, 4)) ^ 1));

	/* Unknown op, and reserved bits in a SUBMIT. */
	zassert_ok(smc_msg_post_doorbell(0x7Full << SMC_MSG_DB_OP_SHIFT));
	zassert_ok(smc_msg_post_doorbell(SMC_MSG_DB_SUBMIT(SMC_MSG_TAG(1, 5)) | (1ull << 50)));

	/* Op 0 is ignored outright. */
	zassert_ok(smc_msg_post_doorbell(0));

	zassert_true(wait_for(&ctrl()->err_bad_doorbell, 2, WAIT_MS));
	zassert_equal(ctrl()->err_bad_tag, 1);
	zassert_equal(ctrl()->err_bad_slot, 2);
	zassert_equal(f->cpl.received, 0, "a dropped doorbell must not touch the slot");
	zassert_equal(f->cpl.completed, 0);
	zassert_equal(frame(4)->cpl.received, 0);

	/* The pool still works. */
	zassert_equal(ping(2, 7), 8);
}

ZTEST(smc_msg, test_ping_waits_behind_deferred)
{
	uint32_t slow = sleep_req(0, 200);
	struct smc_msg_PING_args args = {.value = 1};
	struct req r = {.opcode = SMC_MSG_OP_PING, .args = &args, .arg_len = sizeof(args)};
	uint32_t fast = submit(1, &r);
	struct smc_msg_TEST_SLEEP_rsp rsp;

	/* No handler runs on the dispatcher: the ping queues behind the sleep on the worker. */
	zassert_equal(wait_status(1, fast), SMC_MSG_STATUS_OK);
	zassert_equal(frame(0)->cpl.completed, slow, "the ping overtook the sleep");
	zassert_equal(frame(0)->cpl.status, SMC_MSG_STATUS_OK);

	memcpy(&rsp, (const void *)frame(0)->cpl.rsp, sizeof(rsp));
	zassert_true(rsp.slept_ms >= 200);
	zassert_true(frame(0)->cpl.fw_elapsed_us >= 200 * 1000);
	zassert_true(frame(1)->cpl.fw_elapsed_us >= 200 * 1000, "elapsed must include queueing");
}

ZTEST(smc_msg, test_bulk_overtakes_deferred)
{
	uint32_t slow = sleep_req(0, 200);
	struct smc_msg_TEST_BULK_FILL_args args = {.seed = 1};
	struct req r = {.opcode = SMC_MSG_OP_TEST_BULK_FILL,
			.flags = SMC_MSG_FLAG_BULK_IN,
			.args = &args,
			.arg_len = sizeof(args),
			.bulk_iova = BULK_IOVA,
			.bulk_len = 64};

	/* The bulk worker is its own thread, so it doesn't wait for the deferred one. */
	zassert_equal(wait_status(1, submit(1, &r)), SMC_MSG_STATUS_OK);
	zassert_not_equal(frame(0)->cpl.completed, slow, "the sleep finished too early");
	zassert_equal(frame(0)->cpl.received, SMC_MSG_RECEIVED_MAGIC);

	zassert_equal(wait_status(0, slow), SMC_MSG_STATUS_OK);
}

ZTEST(smc_msg, test_deferred_in_order)
{
	uint32_t first = sleep_req(0, 60);
	uint32_t second = sleep_req(1, 0);

	/* Same class, so the second waits for the first even though it has nothing to do. */
	zassert_true(wait_for(&frame(1)->cpl.completed, second, WAIT_MS));
	zassert_equal(frame(0)->cpl.completed, first, "deferred requests ran out of order");
}

ZTEST(smc_msg, test_pending)
{
	struct smc_msg_TEST_PENDING_args args = {.ms = 100, .value = 41};
	struct req r = {.opcode = SMC_MSG_OP_TEST_PENDING, .args = &args, .arg_len = sizeof(args)};
	uint32_t tag = submit(5, &r);
	struct smc_msg_TEST_PENDING_rsp rsp;

	/* The pending request holds no thread: the deferred worker answers a ping meanwhile. */
	zassert_equal(ping(6, 9), 10);
	zassert_not_equal(frame(5)->cpl.completed, tag);

	zassert_equal(wait_status(5, tag), SMC_MSG_STATUS_OK);
	memcpy(&rsp, (const void *)frame(5)->cpl.rsp, sizeof(rsp));
	zassert_equal(rsp.value, 42);
}

ZTEST(smc_msg, test_bulk_fill)
{
	struct smc_msg_TEST_BULK_FILL_args args = {.seed = 1000};
	const uint32_t len = 1000 * 4;
	struct req r = {.opcode = SMC_MSG_OP_TEST_BULK_FILL,
			.flags = SMC_MSG_FLAG_BULK_IN,
			.args = &args,
			.arg_len = sizeof(args),
			.bulk_iova = BULK_IOVA,
			.bulk_len = len};
	uint32_t *buf = (uint32_t *)host_ptr(BULK_IOVA, BULK_SIZE);

	memset(buf, 0xAA, BULK_SIZE);
	zassert_equal(wait_status(7, submit(7, &r)), SMC_MSG_STATUS_OK);
	zassert_equal(frame(7)->cpl.bulk_actual, len);

	for (uint32_t i = 0; i < len / 4; i++) {
		zassert_equal(buf[i], 1000 + i, "word %u", i);
	}
	zassert_equal(buf[len / 4], 0xAAAAAAAA, "wrote past the end of the bulk buffer");
}

ZTEST(smc_msg, test_bulk_crc)
{
	const uint32_t len = MAX_BULK;
	uint8_t *buf = host_ptr(BULK_IOVA, len);
	struct req r = {.opcode = SMC_MSG_OP_TEST_BULK_CRC,
			.flags = SMC_MSG_FLAG_BULK_OUT,
			.bulk_iova = BULK_IOVA,
			.bulk_len = len};
	struct smc_msg_TEST_BULK_CRC_rsp rsp;

	for (uint32_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(i * 7 + 3);
	}

	zassert_equal(wait_status(8, submit(8, &r)), SMC_MSG_STATUS_OK);
	memcpy(&rsp, (const void *)frame(8)->cpl.rsp, sizeof(rsp));
	zassert_equal(rsp.crc32, crc32_ieee(buf, len));
	zassert_equal(frame(8)->cpl.bulk_actual, len);
}

ZTEST(smc_msg, test_bad_bulk)
{
	struct smc_msg_PING_args ping_args = {.value = 1};
	struct smc_msg_TEST_BULK_FILL_args fill_args = {.seed = 1};
	const struct req bad[] = {
		/* A bulk buffer on an opcode that takes none. */
		{.opcode = SMC_MSG_OP_PING,
		 .flags = SMC_MSG_FLAG_BULK_IN,
		 .args = &ping_args,
		 .arg_len = sizeof(ping_args),
		 .bulk_iova = BULK_IOVA,
		 .bulk_len = 64},
		/* A bulk opcode without its buffer. */
		{.opcode = SMC_MSG_OP_TEST_BULK_FILL, .args = &fill_args, .arg_len = 4},
		/* The wrong direction. */
		{.opcode = SMC_MSG_OP_TEST_BULK_FILL,
		 .flags = SMC_MSG_FLAG_BULK_OUT,
		 .args = &fill_args,
		 .arg_len = 4,
		 .bulk_iova = BULK_IOVA,
		 .bulk_len = 64},
		/* Both directions. */
		{.opcode = SMC_MSG_OP_TEST_BULK_FILL,
		 .flags = SMC_MSG_FLAG_BULK_IN | SMC_MSG_FLAG_BULK_OUT,
		 .args = &fill_args,
		 .arg_len = 4,
		 .bulk_iova = BULK_IOVA,
		 .bulk_len = 64},
		/* Too long. */
		{.opcode = SMC_MSG_OP_TEST_BULK_FILL,
		 .flags = SMC_MSG_FLAG_BULK_IN,
		 .args = &fill_args,
		 .arg_len = 4,
		 .bulk_iova = BULK_IOVA,
		 .bulk_len = MAX_BULK + 4},
		/* Misaligned. */
		{.opcode = SMC_MSG_OP_TEST_BULK_FILL,
		 .flags = SMC_MSG_FLAG_BULK_IN,
		 .args = &fill_args,
		 .arg_len = 4,
		 .bulk_iova = BULK_IOVA + 2,
		 .bulk_len = 64},
		/* A descriptor with no direction. */
		{.opcode = SMC_MSG_OP_PING,
		 .args = &ping_args,
		 .arg_len = 4,
		 .bulk_iova = BULK_IOVA,
		 .bulk_len = 64},
	};

	for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
		zassert_equal(wait_status(i, submit(i, &bad[i])), SMC_MSG_STATUS_BAD_BULK,
			      "case %u", i);
	}
	zassert_equal(ctrl()->err_bad_bulk, ARRAY_SIZE(bad));
}

ZTEST(smc_msg, test_busy)
{
	struct req r = {.opcode = SMC_MSG_OP_GET_INFO};
	struct smc_msg_stats stats;
	uint32_t extra;

	BUILD_ASSERT(CONFIG_TT_SMC_MSG_NUM_CTX == SLOTS,
		     "the test fills every context from a pool");

	/* Fill every slot: one sleeping, the rest queued behind it, each holding a context. */
	for (uint16_t s = 0; s < SLOTS; s++) {
		sleep_req(s, s == 0 ? 200 : 0);
	}
	for (uint16_t s = 0; s < SLOTS; s++) {
		zassert_true(wait_for(&frame(s)->cpl.received, SMC_MSG_RECEIVED_MAGIC, WAIT_MS));
	}

	/* A new pool can't take those contexts back; they're still queued on the worker. */
	setup_pool();
	extra = submit(0, &r);
	zassert_equal(wait_status(0, extra), SMC_MSG_STATUS_BUSY);
	zassert_equal(ctrl()->err_busy, 1);

	/* The old pool's requests finish and their responses go nowhere. */
	k_msleep(400);
	smc_msg_get_stats(&stats);
	zassert_true(stats.dropped_completions >= SLOTS);
	zassert_equal(frame(1)->cpl.completed, 0, "an old request wrote the new pool");

	/* Contexts are back. */
	zassert_equal(ping(2, 3), 4);
}

ZTEST(smc_msg, test_teardown_stops_host_access)
{
	uint32_t slow = sleep_req(0, 150);
	uint32_t queued = sleep_req(1, 0);
	struct smc_msg_stats stats;

	k_msleep(20);
	teardown_pool();

	/* The running handler finishes, but neither it nor the queued one writes its slot. */
	k_msleep(300);
	zassert_not_equal(frame(0)->cpl.completed, slow);
	zassert_not_equal(frame(1)->cpl.completed, queued);

	/* A SUBMIT with no pool goes nowhere. */
	uint32_t late = sleep_req(2, 0);

	k_msleep(50);
	zassert_equal(frame(2)->cpl.received, 0);
	zassert_not_equal(frame(2)->cpl.completed, late);

	smc_msg_get_stats(&stats);
	zassert_false(stats.pool_active);
	zassert_true(stats.dropped_completions >= 1);

	/* after_each tears down again; set up so that has a pool to tear down. */
	setup_pool();
}

ZTEST(smc_msg, test_setup_discards_old_pool)
{
	uint32_t slow = sleep_req(0, 100);

	k_msleep(20);
	setup_pool();

	k_msleep(200);
	zassert_not_equal(frame(0)->cpl.completed, slow,
			  "a request from the old pool wrote into the new one");
	zassert_equal(ping(0, 1), 2);
}

ZTEST(smc_msg, test_overflow_counted)
{
	smc_msg_count_overflow(3);
	zassert_true(wait_for(&ctrl()->err_overflow, 3, WAIT_MS));
}

ZTEST(smc_msg, test_host_io_error)
{
	struct req r = {.opcode = SMC_MSG_OP_GET_INFO};
	uint32_t tag;

	atomic_set(&fail_host_io, 1);
	tag = submit(0, &r);
	k_msleep(50);
	atomic_clear(&fail_host_io);

	zassert_equal(frame(0)->cpl.received, 0);
	zassert_not_equal(frame(0)->cpl.completed, tag);
	zassert_equal(ping(0, 5), 6);
}

ZTEST(smc_msg, test_many)
{
	uint32_t tags[SLOTS];

	for (int round = 0; round < 20; round++) {
		for (uint16_t s = 0; s < SLOTS; s++) {
			struct smc_msg_PING_args args = {.value = round * 100 + s};
			struct req r = {
				.opcode = SMC_MSG_OP_PING, .args = &args, .arg_len = sizeof(args)};

			tags[s] = submit(s, &r);
		}

		for (uint16_t s = 0; s < SLOTS; s++) {
			struct smc_msg_PING_rsp rsp;

			zassert_equal(wait_status(s, tags[s]), SMC_MSG_STATUS_OK);
			memcpy(&rsp, (const void *)frame(s)->cpl.rsp, sizeof(rsp));
			zassert_equal(rsp.value, round * 100 + s + 1);
		}
	}
}
