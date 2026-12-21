/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

/* Opcodes every platform with the messaging core handles. */

#include <string.h>

#include <zephyr/kernel.h>

#include <tenstorrent/smc_msg_core.h>

#include "smc_msg_internal.h"

#ifdef CONFIG_TT_TELEMETRY
#include "telemetry.h"
#endif

/* Copy the argument struct out of ctx, refusing a request whose arguments are too short. */
#define GET_ARGS(c, out)                                                                           \
	do {                                                                                       \
		if ((c)->arg_len < sizeof(*(out))) {                                               \
			return SMC_MSG_STATUS_BAD_ARGS;                                            \
		}                                                                                  \
		memcpy((out), (c)->args, sizeof(*(out)));                                          \
	} while (0)

static int ping_handler(struct smc_msg_ctx *ctx)
{
	struct smc_msg_PING_args args;
	struct smc_msg_PING_rsp rsp;

	GET_ARGS(ctx, &args);

	rsp.value = args.value + 1;
	rsp.fw_epoch = smc_msg_get_transport()->fw_epoch;
	smc_msg_set_rsp(ctx, &rsp, sizeof(rsp));

	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(PING, ping_handler);

static int get_info_handler(struct smc_msg_ctx *ctx)
{
	const struct smc_msg_transport *tp = smc_msg_get_transport();
	struct smc_msg_GET_INFO_rsp rsp = {0};

	smc_msg_get_pool_info(&rsp.num_slots, &rsp.pool_gen);
	rsp.proto_version = SMC_MSG_PROTO_VERSION;
	rsp.fw_version = tp->fw_version;
	rsp.fw_epoch = tp->fw_epoch;
	rsp.max_bulk = tp->max_bulk;
	rsp.chiplets_ready = BIT(0);
	rsp.uptime_ms = k_uptime_get_32();
	smc_msg_set_rsp(ctx, &rsp, sizeof(rsp));

	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(GET_INFO, get_info_handler);

#ifdef CONFIG_TT_TELEMETRY
static int read_telem_handler(struct smc_msg_ctx *ctx)
{
	struct smc_msg_READ_TELEM_args args;
	struct smc_msg_READ_TELEM_rsp rsp;

	GET_ARGS(ctx, &args);

	if (args.reserved != 0) {
		return SMC_MSG_STATUS_BAD_ARGS;
	}

	if (!GetTelemetryTagValid(args.tag)) {
		return SMC_MSG_READ_TELEM_STATUS_NO_TAG;
	}

	rsp.value = GetTelemetryTag(args.tag);
	smc_msg_set_rsp(ctx, &rsp, sizeof(rsp));

	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(READ_TELEM, read_telem_handler);
#endif

#ifdef CONFIG_TT_SMC_MSG_TEST_OPCODES

#include <zephyr/sys/crc.h>

#define TEST_SLEEP_MAX_MS   10000
#define TEST_PENDING_TIMERS 8

static int test_sleep_handler(struct smc_msg_ctx *ctx)
{
	struct smc_msg_TEST_SLEEP_args args;
	struct smc_msg_TEST_SLEEP_rsp rsp;
	int64_t start = k_uptime_get();

	GET_ARGS(ctx, &args);

	if (args.ms > TEST_SLEEP_MAX_MS) {
		return SMC_MSG_STATUS_BAD_ARGS;
	}

	k_msleep(args.ms);

	rsp.slept_ms = (uint32_t)(k_uptime_get() - start);
	smc_msg_set_rsp(ctx, &rsp, sizeof(rsp));

	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(TEST_SLEEP, test_sleep_handler);

/* TEST_PENDING: a timer, in ISR context, completes the request. */
struct pending_timer {
	struct k_timer timer;
	struct smc_msg_ctx *ctx;
	uint32_t value;
	atomic_t busy;
};

static struct pending_timer pending_timers[TEST_PENDING_TIMERS];

static void pending_expiry(struct k_timer *timer)
{
	struct pending_timer *pt = CONTAINER_OF(timer, struct pending_timer, timer);
	struct smc_msg_TEST_PENDING_rsp rsp = {.value = pt->value + 1};
	struct smc_msg_ctx *ctx = pt->ctx;

	smc_msg_set_rsp(ctx, &rsp, sizeof(rsp));
	atomic_clear(&pt->busy);
	smc_msg_complete(ctx, SMC_MSG_STATUS_OK);
}

static int test_pending_handler(struct smc_msg_ctx *ctx)
{
	struct smc_msg_TEST_PENDING_args args;

	GET_ARGS(ctx, &args);

	if (args.ms > TEST_SLEEP_MAX_MS) {
		return SMC_MSG_STATUS_BAD_ARGS;
	}

	for (size_t i = 0; i < ARRAY_SIZE(pending_timers); i++) {
		struct pending_timer *pt = &pending_timers[i];

		if (atomic_cas(&pt->busy, 0, 1)) {
			pt->ctx = ctx;
			pt->value = args.value;
			k_timer_init(&pt->timer, pending_expiry, NULL);
			k_timer_start(&pt->timer, K_MSEC(args.ms), K_NO_WAIT);
			return SMC_MSG_PENDING;
		}
	}

	return SMC_MSG_STATUS_BUSY;
}
SMC_MSG_HANDLER(TEST_PENDING, test_pending_handler);

#define BULK_TEST_CHUNK 256

static int test_bulk_fill_handler(struct smc_msg_ctx *ctx)
{
	struct smc_msg_TEST_BULK_FILL_args args;
	uint32_t buf[BULK_TEST_CHUNK / sizeof(uint32_t)];

	GET_ARGS(ctx, &args);

	for (uint32_t off = 0; off < ctx->bulk_len; off += sizeof(buf)) {
		uint32_t len = MIN(sizeof(buf), ctx->bulk_len - off);

		for (uint32_t i = 0; i < len / sizeof(uint32_t); i++) {
			buf[i] = args.seed + off / sizeof(uint32_t) + i;
		}

		if (smc_msg_bulk_write(ctx, off, buf, len) != 0) {
			return SMC_MSG_STATUS_IO;
		}
	}

	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(TEST_BULK_FILL, test_bulk_fill_handler);

static int test_bulk_crc_handler(struct smc_msg_ctx *ctx)
{
	struct smc_msg_TEST_BULK_CRC_rsp rsp;
	uint8_t buf[BULK_TEST_CHUNK];
	uint32_t crc = 0;

	for (uint32_t off = 0; off < ctx->bulk_len; off += sizeof(buf)) {
		uint32_t len = MIN(sizeof(buf), ctx->bulk_len - off);

		if (smc_msg_bulk_read(ctx, off, buf, len) != 0) {
			return SMC_MSG_STATUS_IO;
		}

		crc = crc32_ieee_update(crc, buf, len);
	}

	rsp.crc32 = crc;
	smc_msg_set_rsp(ctx, &rsp, sizeof(rsp));

	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(TEST_BULK_CRC, test_bulk_crc_handler);

static int test_admin_handler(struct smc_msg_ctx *ctx)
{
	ARG_UNUSED(ctx);
	return SMC_MSG_STATUS_OK;
}
SMC_MSG_HANDLER(TEST_ADMIN, test_admin_handler);

#endif /* CONFIG_TT_SMC_MSG_TEST_OPCODES */
