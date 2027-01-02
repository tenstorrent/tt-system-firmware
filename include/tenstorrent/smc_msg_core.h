/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Firmware side of SMC messaging: the dispatcher, execution classes, and the API handlers use.
 * The wire format is in smc_msg_proto.h.
 *
 * A platform supplies a transport (how firmware reaches host memory and raises an MSI) and
 * feeds doorbell words in from its mailbox ISR. Handlers are registered with SMC_MSG_HANDLER and
 * run on the thread their opcode's execution class names.
 */

#ifndef TENSTORRENT_SMC_MSG_CORE_H_
#define TENSTORRENT_SMC_MSG_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/iterable_sections.h>

#include <tenstorrent/smc_msg_proto.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Returned by a handler that will finish later with smc_msg_complete(). */
#define SMC_MSG_PENDING (-1)

/** A request being handled. Handlers read the request fields and fill in the response. */
struct smc_msg_ctx {
	/* Private: the kernel's k_fifo link, which must be the first word. */
	void *fifo_reserved;

	/* Request, copied from the frame. */
	uint16_t opcode;
	uint8_t target;
	uint16_t flags;
	uint16_t arg_len;
	uint32_t bulk_len;
	uint8_t args[SMC_MSG_ARGS_MAX];

	/* Response. rsp_len starts at 0; bulk_actual counts bytes moved by the bulk helpers. */
	uint8_t rsp[SMC_MSG_RSP_MAX];
	uint16_t rsp_len;
	uint32_t bulk_actual;

	/* Private to the messaging core. */
	uint64_t bulk_iova;
	uint32_t tag;
	uint32_t pool_gen;
	uint32_t start_cycles;
	uint32_t status;
	bool in_use;
};

/**
 * @brief A message handler.
 *
 * @return An enum smc_msg_status value or an opcode-specific status (256 and up), which completes
 *         the request; or SMC_MSG_PENDING, after which the handler (or whatever it handed the
 *         context to) must call smc_msg_complete() exactly once.
 */
typedef int (*smc_msg_handler_t)(struct smc_msg_ctx *ctx);

struct smc_msg_handler_reg {
	uint16_t opcode;
	smc_msg_handler_t handler;
};

/** Register @p func as the handler for @p op, an SMC_MSG_OP_* value from the opcode table. */
#define SMC_MSG_HANDLER(op, func)                                                                  \
	const STRUCT_SECTION_ITERABLE(smc_msg_handler_reg, smc_msg_handler_##op) = {               \
		.opcode = SMC_MSG_OP_##op,                                                         \
		.handler = func,                                                                   \
	}

/**
 * @brief Finish a request whose handler returned SMC_MSG_PENDING.
 *
 * Safe from any context, including ISRs. If the pool was torn down or set up again since the
 * request was dispatched, the response is discarded.
 */
void smc_msg_complete(struct smc_msg_ctx *ctx, uint32_t status);

/** Copy the response struct @p rsp into @p ctx and set rsp_len. */
static inline void smc_msg_set_rsp(struct smc_msg_ctx *ctx, const void *rsp, size_t len)
{
	const uint8_t *src = rsp;

	if (len > SMC_MSG_RSP_MAX) {
		len = SMC_MSG_RSP_MAX;
	}
	for (size_t i = 0; i < len; i++) {
		ctx->rsp[i] = src[i];
	}
	ctx->rsp_len = (uint16_t)len;
}

/**
 * @brief Write bulk data to the host (BULK_IN requests).
 *
 * @return 0, -EINVAL if the range is outside the bulk buffer or the request is not BULK_IN,
 *         -ESHUTDOWN if the pool was torn down, or -EIO on a host access error.
 */
int smc_msg_bulk_write(struct smc_msg_ctx *ctx, uint32_t offset, const void *src, uint32_t len);

/** @brief Read bulk data from the host (BULK_OUT requests). Returns as smc_msg_bulk_write. */
int smc_msg_bulk_read(struct smc_msg_ctx *ctx, uint32_t offset, void *dst, uint32_t len);

/** How firmware reaches the host. Supplied by the platform. */
struct smc_msg_transport {
	/* Copy between host memory (by IOVA) and firmware memory. Addresses and lengths are
	 * multiples of 4. Return 0 or a negative errno.
	 */
	int (*host_read)(uint64_t iova, void *dst, size_t len);
	int (*host_write)(uint64_t iova, const void *src, size_t len);
	/* Wait until every earlier host_write has landed in host memory. */
	int (*host_flush)(void);
	/* Raise the completion MSI. */
	void (*raise_msi)(void);
	/* Optional: pull doorbells the platform left in its mailbox because a queue was full. */
	void (*doorbell_poll)(void);
	/* Changes on every firmware boot. */
	uint32_t fw_epoch;
	/* Largest bulk transfer accepted. */
	uint32_t max_bulk;
	/* Firmware bundle version, for GET_INFO; 0 if unknown. */
	uint32_t fw_version;
};

/** Start the messaging core. Called once by the platform before it posts any doorbell. */
int smc_msg_init(const struct smc_msg_transport *transport);

/**
 * @brief Post a doorbell word from the host. Safe from ISRs.
 *
 * Admin words (POOL_SETUP, POOL_TEARDOWN) and message words (SUBMIT) go to separate queues;
 * admin words are served first. A POOL_TEARDOWN stops the pool before this returns.
 *
 * @return 0, or -EAGAIN if that queue is full and the word should be posted again later.
 */
int smc_msg_post_doorbell(uint64_t word);

/** Count doorbells the platform's mailbox lost to overflow. */
void smc_msg_count_overflow(uint32_t count);

/** Snapshot of the core's state, for tests and the shell. */
struct smc_msg_stats {
	bool pool_active;
	uint64_t pool_iova;
	uint32_t num_slots;
	uint32_t pool_gen;
	uint32_t dispatched;
	uint32_t completed;
	uint32_t dropped_completions;
	struct smc_msg_ctrl ctrl;
};

void smc_msg_get_stats(struct smc_msg_stats *stats);

#ifdef __cplusplus
}
#endif

#endif /* TENSTORRENT_SMC_MSG_CORE_H_ */
