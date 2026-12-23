/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * SMC messaging core: pool setup and teardown, the dispatcher, and the execution-class workers.
 *
 * The platform's mailbox ISR posts doorbell words with smc_msg_post_doorbell(), which only
 * queues them (and, for POOL_TEARDOWN, stops the pool at once). The dispatcher thread does the
 * rest: it serves admin words first, then for each SUBMIT reads the request half of the slot,
 * checks it, and hands it to the worker of its opcode's execution class: Deferred or Bulk-data.
 * The dispatcher runs no handler itself. Each class runs on one thread and takes requests in
 * doorbell order.
 *
 * Every host memory access holds host_lock and checks that the pool it was meant for is still
 * the active one. Teardown takes host_lock too, so once it acknowledges, nothing touches host
 * memory until the next POOL_SETUP.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <tenstorrent/smc_msg_core.h>

#include "smc_msg_internal.h"

LOG_MODULE_REGISTER(smc_msg, CONFIG_TT_SMC_MSG_LOG_LEVEL);

BUILD_ASSERT(IS_POWER_OF_TWO(CONFIG_TT_SMC_MSG_MAX_SLOTS), "max slots must be a power of two");
BUILD_ASSERT(CONFIG_TT_SMC_MSG_MAX_SLOTS <= (1 << SMC_MSG_LOG2N_MAX), "too many slots");

enum pool_state {
	POOL_NONE,
	POOL_ACTIVE,
	POOL_STOPPING,
};

static const struct smc_msg_transport *tp;

/*
 * pool_state is also set to STOPPING by the doorbell ISR. The rest changes only on the dispatcher
 * thread, with host_lock held.
 */
static atomic_t pool_state = ATOMIC_INIT(POOL_NONE);
static uint64_t pool_iova; /* 0 when there is no pool */
static uint32_t pool_slots;
static uint32_t pool_gen;
static struct smc_msg_ctrl ctrl; /* firmware's copy of the control block */

static K_MUTEX_DEFINE(host_lock);

/* Doorbells lost by the platform's mailbox, folded into ctrl by the dispatcher. */
static atomic_t overflow_pending;

/* Statistics. Changed with host_lock held. */
static uint32_t stat_dispatched;
static uint32_t stat_completed;
static uint32_t stat_dropped_completions;

K_MSGQ_DEFINE(smc_msg_admin_q, sizeof(uint64_t), 4, 8);
K_MSGQ_DEFINE(smc_msg_msg_q, sizeof(uint64_t), CONFIG_TT_SMC_MSG_QUEUE_DEPTH, 8);
static K_SEM_DEFINE(dispatcher_kick, 0, 1);
static K_FIFO_DEFINE(isr_cpl_fifo);
static K_FIFO_DEFINE(deferred_fifo);
static K_FIFO_DEFINE(bulk_fifo);

static struct smc_msg_ctx ctx_pool[CONFIG_TT_SMC_MSG_NUM_CTX];
static struct k_spinlock ctx_lock;

static K_THREAD_STACK_DEFINE(dispatcher_stack, CONFIG_TT_SMC_MSG_DISPATCHER_STACK_SIZE);
static K_THREAD_STACK_DEFINE(deferred_stack, CONFIG_TT_SMC_MSG_WORKER_STACK_SIZE);
static K_THREAD_STACK_DEFINE(bulk_stack, CONFIG_TT_SMC_MSG_WORKER_STACK_SIZE);
static struct k_thread dispatcher_thread;
static struct k_thread deferred_thread;
static struct k_thread bulk_thread;

/* Request half of the slot being dispatched. Only the dispatcher uses it. */
static struct smc_msg_frame_req shadow;

static bool all_zero(const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] != 0) {
			return false;
		}
	}

	return true;
}

static uint64_t slot_iova(uint16_t slot)
{
	return pool_iova + SMC_MSG_SLOT_OFFSET(slot);
}

static bool pool_is(uint32_t gen)
{
	return pool_iova != 0 && pool_gen == gen && atomic_get(&pool_state) == POOL_ACTIVE;
}

/* Write one field of the control block to the host. Caller holds host_lock. */
static void ctrl_sync(const uint32_t *field)
{
	size_t offset = (const uint8_t *)field - (const uint8_t *)&ctrl;

	if (pool_iova == 0 || atomic_get(&pool_state) != POOL_ACTIVE) {
		return;
	}

	if (tp->host_write(pool_iova + offset, field, sizeof(*field)) != 0) {
		ctrl.err_host_io++;
	}
}

/* Count an error in the control block. Caller holds host_lock. */
static void count_error(uint32_t *field)
{
	(*field)++;
	ctrl_sync(field);
}

static void count_error_unlocked(uint32_t *field)
{
	k_mutex_lock(&host_lock, K_FOREVER);
	count_error(field);
	k_mutex_unlock(&host_lock);
}

static struct smc_msg_ctx *ctx_alloc(void)
{
	k_spinlock_key_t key = k_spin_lock(&ctx_lock);
	struct smc_msg_ctx *ctx = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(ctx_pool); i++) {
		if (!ctx_pool[i].in_use) {
			ctx = &ctx_pool[i];
			memset(ctx, 0, sizeof(*ctx));
			ctx->in_use = true;
			break;
		}
	}

	k_spin_unlock(&ctx_lock, key);
	return ctx;
}

static void ctx_free(struct smc_msg_ctx *ctx)
{
	k_spinlock_key_t key = k_spin_lock(&ctx_lock);

	ctx->in_use = false;
	k_spin_unlock(&ctx_lock, key);
}

/*
 * Write a response into a slot: everything after completed first, then completed, then the MSI.
 * The flush between them makes the response visible before the host can see completed == tag,
 * and completed visible before the MSI.
 */
static void write_completion(uint32_t gen, uint32_t tag, uint16_t flags, uint32_t status,
			     const uint8_t *rsp, uint16_t rsp_len, uint32_t bulk_actual,
			     uint32_t elapsed_us)
{
	struct smc_msg_frame_cpl cpl = {0};
	const size_t body = offsetof(struct smc_msg_frame_cpl, status);
	bool sent = false;
	int rc;

	cpl.status = status;
	cpl.rsp_len = MIN(rsp_len, SMC_MSG_RSP_MAX);
	cpl.bulk_actual = bulk_actual;
	cpl.fw_elapsed_us = elapsed_us;
	if (rsp != NULL) {
		memcpy(cpl.rsp, rsp, cpl.rsp_len);
	}

	k_mutex_lock(&host_lock, K_FOREVER);

	if (!pool_is(gen)) {
		/* Torn down or set up again since dispatch: the host has forgotten this slot. */
		stat_dropped_completions++;
		goto out;
	}

	uint64_t base = slot_iova(SMC_MSG_TAG_SLOT(tag));

	rc = tp->host_write(base + SMC_MSG_FRAME_STATUS_OFFSET, (const uint8_t *)&cpl + body,
			    sizeof(cpl) - body);
	if (rc == 0) {
		rc = tp->host_flush();
	}
	if (rc == 0) {
		rc = tp->host_write(base + SMC_MSG_FRAME_COMPLETED_OFFSET, &tag, sizeof(tag));
	}
	if (rc == 0) {
		rc = tp->host_flush();
	}
	if (rc != 0) {
		count_error(&ctrl.err_host_io);
		goto out;
	}

	switch (status) {
	case SMC_MSG_STATUS_BAD_ARGS:
		count_error(&ctrl.err_bad_args);
		break;
	case SMC_MSG_STATUS_BAD_BULK:
		count_error(&ctrl.err_bad_bulk);
		break;
	case SMC_MSG_STATUS_BUSY:
		count_error(&ctrl.err_busy);
		break;
	default:
		break;
	}

	stat_completed++;
	sent = true;

out:
	k_mutex_unlock(&host_lock);

	if (sent && !(flags & SMC_MSG_FLAG_NO_MSI)) {
		tp->raise_msi();
	}
}

static void finish(struct smc_msg_ctx *ctx, uint32_t status)
{
	uint32_t elapsed = k_cyc_to_us_floor32(k_cycle_get_32() - ctx->start_cycles);

	write_completion(ctx->pool_gen, ctx->tag, ctx->flags, status, ctx->rsp, ctx->rsp_len,
			 ctx->bulk_actual, elapsed);
	ctx_free(ctx);
}

void smc_msg_complete(struct smc_msg_ctx *ctx, uint32_t status)
{
	if (k_is_in_isr()) {
		/* host_lock is a mutex: let the dispatcher write the response. */
		ctx->status = status;
		k_fifo_put(&isr_cpl_fifo, ctx);
		k_sem_give(&dispatcher_kick);
		return;
	}

	finish(ctx, status);
}

static void run_handler(struct smc_msg_ctx *ctx)
{
	smc_msg_handler_t handler = smc_msg_find_handler(ctx->opcode);
	int rc = handler ? handler(ctx) : SMC_MSG_STATUS_UNKNOWN_OPCODE;

	if (rc != SMC_MSG_PENDING) {
		finish(ctx, (uint32_t)rc);
	}
}

static int bulk_xfer(struct smc_msg_ctx *ctx, uint16_t dir, uint32_t offset, void *buf,
		     uint32_t len)
{
	uint8_t *p = buf;

	if (!(ctx->flags & dir) || offset > ctx->bulk_len || len > ctx->bulk_len - offset ||
	    (offset % 4) != 0 || (len % 4) != 0) {
		return -EINVAL;
	}

	/* Take host_lock per chunk so a teardown waits for at most one chunk. */
	while (len > 0) {
		uint32_t chunk = MIN(len, CONFIG_TT_SMC_MSG_BULK_CHUNK);
		int rc;

		k_mutex_lock(&host_lock, K_FOREVER);
		if (!pool_is(ctx->pool_gen)) {
			k_mutex_unlock(&host_lock);
			return -ESHUTDOWN;
		}

		if (dir == SMC_MSG_FLAG_BULK_IN) {
			rc = tp->host_write(ctx->bulk_iova + offset, p, chunk);
		} else {
			rc = tp->host_read(ctx->bulk_iova + offset, p, chunk);
		}
		if (rc != 0) {
			count_error(&ctrl.err_host_io);
		}
		k_mutex_unlock(&host_lock);

		if (rc != 0) {
			return -EIO;
		}

		ctx->bulk_actual += chunk;
		offset += chunk;
		p += chunk;
		len -= chunk;
	}

	return 0;
}

int smc_msg_bulk_write(struct smc_msg_ctx *ctx, uint32_t offset, const void *src, uint32_t len)
{
	return bulk_xfer(ctx, SMC_MSG_FLAG_BULK_IN, offset, (void *)src, len);
}

int smc_msg_bulk_read(struct smc_msg_ctx *ctx, uint32_t offset, void *dst, uint32_t len)
{
	return bulk_xfer(ctx, SMC_MSG_FLAG_BULK_OUT, offset, dst, len);
}

/* Write the control block, magic last. Caller holds host_lock. */
static int ctrl_publish(void)
{
	const size_t magic_size = sizeof(ctrl.magic);
	int rc;

	rc = tp->host_write(pool_iova + magic_size, (const uint8_t *)&ctrl + magic_size,
			    sizeof(ctrl) - magic_size);
	if (rc == 0) {
		rc = tp->host_flush();
	}
	if (rc == 0) {
		rc = tp->host_write(pool_iova, &ctrl.magic, magic_size);
	}
	if (rc == 0) {
		rc = tp->host_flush();
	}

	return rc;
}

static void pool_setup(uint64_t word)
{
	uint64_t iova = SMC_MSG_DB_POOL_SETUP_IOVA(word);
	uint8_t log2n = SMC_MSG_DB_POOL_SETUP_LOG2N(word);
	uint32_t slots = MIN(BIT(log2n), CONFIG_TT_SMC_MSG_MAX_SLOTS);
	int rc;

	k_mutex_lock(&host_lock, K_FOREVER);

	/* A new setup replaces any pool the host forgot to tear down, and SUBMITs still queued
	 * belong to that pool.
	 */
	atomic_set(&pool_state, POOL_NONE);
	k_msgq_purge(&smc_msg_msg_q);
	pool_iova = 0;

	if (iova == 0) {
		ctrl.err_bad_doorbell++;
		k_mutex_unlock(&host_lock);
		LOG_WRN("POOL_SETUP with a null pool");
		return;
	}

	pool_gen++;
	pool_iova = iova;
	pool_slots = slots;

	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.magic = SMC_MSG_CTRL_MAGIC;
	ctrl.version = SMC_MSG_PROTO_VERSION;
	ctrl.num_slots = slots;
	ctrl.max_bulk = tp->max_bulk;
	ctrl.chiplets_ready = BIT(0); /* this SMC */
	ctrl.fw_epoch = tp->fw_epoch;
	ctrl.pool_gen = pool_gen;

	rc = ctrl_publish();
	if (rc == 0) {
		atomic_set(&pool_state, POOL_ACTIVE);
	} else {
		pool_iova = 0;
	}

	k_mutex_unlock(&host_lock);

	if (rc == 0) {
		LOG_INF("pool set up: %u slots at 0x%llx (gen %u)", slots, iova, pool_gen);
	} else {
		LOG_ERR("pool setup at 0x%llx failed: %d", iova, rc);
	}
}

static void pool_teardown(uint64_t word)
{
	uint32_t seq = SMC_MSG_DB_POOL_TEARDOWN_SEQ(word);
	bool had_pool;

	k_mutex_lock(&host_lock, K_FOREVER);

	/* The ISR already stopped the pool. Nothing queued for it may start. */
	k_msgq_purge(&smc_msg_msg_q);

	had_pool = pool_iova != 0;
	if (had_pool) {
		/* The acknowledgement is the last write to this pool. */
		ctrl.teardown_ack = seq;
		if (tp->host_write(pool_iova + offsetof(struct smc_msg_ctrl, teardown_ack), &seq,
				   sizeof(seq)) == 0) {
			(void)tp->host_flush();
		}
	}

	atomic_set(&pool_state, POOL_NONE);
	pool_iova = 0;

	k_mutex_unlock(&host_lock);

	LOG_INF("pool torn down (seq %u)%s", seq, had_pool ? "" : ", none was set up");
}

static void handle_admin(uint64_t word)
{
	switch (SMC_MSG_DB_OP(word)) {
	case SMC_MSG_DB_OP_POOL_SETUP:
		pool_setup(word);
		break;
	case SMC_MSG_DB_OP_POOL_TEARDOWN:
		pool_teardown(word);
		break;
	default:
		count_error_unlocked(&ctrl.err_bad_doorbell);
		break;
	}
}

/* Check the request half of a frame whose tag matched. Returns a status. */
static uint32_t validate(const struct smc_msg_frame_req *req,
			 const struct smc_msg_opcode_info **info)
{
	uint16_t dir = req->flags & (SMC_MSG_FLAG_BULK_IN | SMC_MSG_FLAG_BULK_OUT);

	if ((req->flags & ~SMC_MSG_FLAGS_VALID) != 0 || req->arg_len > SMC_MSG_ARGS_MAX ||
	    req->reserved0 != 0 || !all_zero(req->reserved1, sizeof(req->reserved1)) ||
	    !all_zero(req->reserved2, sizeof(req->reserved2))) {
		return SMC_MSG_STATUS_BAD_ARGS;
	}

	if (req->target >= 32 || !(ctrl.chiplets_ready & BIT(req->target))) {
		return SMC_MSG_STATUS_BAD_TARGET;
	}

	*info = smc_msg_opcode_lookup(req->opcode);
	if (*info == NULL || smc_msg_find_handler(req->opcode) == NULL) {
		return SMC_MSG_STATUS_UNKNOWN_OPCODE;
	}

	if (dir == 0) {
		bool needs_bulk = (*info)->attrs & (SMC_MSG_OPF_BULK_IN | SMC_MSG_OPF_BULK_OUT);

		if (needs_bulk || req->bulk_len != 0 || req->bulk_iova != 0) {
			return SMC_MSG_STATUS_BAD_BULK;
		}
		return SMC_MSG_STATUS_OK;
	}

	if (dir == (SMC_MSG_FLAG_BULK_IN | SMC_MSG_FLAG_BULK_OUT) ||
	    (dir == SMC_MSG_FLAG_BULK_IN && !((*info)->attrs & SMC_MSG_OPF_BULK_IN)) ||
	    (dir == SMC_MSG_FLAG_BULK_OUT && !((*info)->attrs & SMC_MSG_OPF_BULK_OUT)) ||
	    req->bulk_len == 0 || req->bulk_len > tp->max_bulk || req->bulk_iova == 0 ||
	    (req->bulk_iova % 4) != 0 || (req->bulk_len % 4) != 0) {
		return SMC_MSG_STATUS_BAD_BULK;
	}

	return SMC_MSG_STATUS_OK;
}

static void handle_submit(uint64_t word)
{
	uint32_t start = k_cycle_get_32();
	uint32_t tag = SMC_MSG_DB_SUBMIT_TAG(word);
	uint16_t slot = SMC_MSG_DB_SUBMIT_SLOT(word);
	const struct smc_msg_opcode_info *info = NULL;
	struct smc_msg_ctx *ctx;
	uint32_t gen;
	uint32_t status;
	int rc;

	if (SMC_MSG_DB_OP(word) != SMC_MSG_DB_OP_SUBMIT || SMC_MSG_DB_SUBMIT_RESERVED(word) != 0) {
		count_error_unlocked(&ctrl.err_bad_doorbell);
		return;
	}

	k_mutex_lock(&host_lock, K_FOREVER);

	if (pool_iova == 0 || atomic_get(&pool_state) != POOL_ACTIVE) {
		/* No pool to count it in; keep it in firmware's copy. */
		ctrl.err_not_ready++;
		k_mutex_unlock(&host_lock);
		return;
	}

	if (slot != SMC_MSG_TAG_SLOT(tag) || slot >= pool_slots) {
		count_error(&ctrl.err_bad_slot);
		k_mutex_unlock(&host_lock);
		return;
	}

	rc = tp->host_read(slot_iova(slot), &shadow, sizeof(shadow));
	if (rc != 0) {
		count_error(&ctrl.err_host_io);
		k_mutex_unlock(&host_lock);
		return;
	}

	if (shadow.tag != tag) {
		count_error(&ctrl.err_bad_tag);
		k_mutex_unlock(&host_lock);
		return;
	}

	/* The doorbell is ours: acknowledge it before running anything. */
	uint32_t received = SMC_MSG_RECEIVED_MAGIC;

	if (tp->host_write(slot_iova(slot) + SMC_MSG_FRAME_RECEIVED_OFFSET, &received,
			   sizeof(received)) != 0) {
		count_error(&ctrl.err_host_io);
	}

	gen = pool_gen;
	stat_dispatched++;
	status = validate(&shadow, &info);

	k_mutex_unlock(&host_lock);

	/* From here on the slot is known to be the right one, so errors complete it. */
	if (status != SMC_MSG_STATUS_OK) {
		write_completion(gen, tag, shadow.flags, status, NULL, 0, 0,
				 k_cyc_to_us_floor32(k_cycle_get_32() - start));
		return;
	}

	ctx = ctx_alloc();
	if (ctx == NULL) {
		write_completion(gen, tag, shadow.flags, SMC_MSG_STATUS_BUSY, NULL, 0, 0,
				 k_cyc_to_us_floor32(k_cycle_get_32() - start));
		return;
	}

	ctx->opcode = shadow.opcode;
	ctx->target = shadow.target;
	ctx->flags = shadow.flags;
	ctx->arg_len = shadow.arg_len;
	memcpy(ctx->args, shadow.args, shadow.arg_len);
	ctx->bulk_iova = shadow.bulk_iova;
	ctx->bulk_len = shadow.bulk_len;
	ctx->tag = tag;
	ctx->pool_gen = gen;
	ctx->start_cycles = start;

	/* validate() made sure the frame carries a bulk buffer exactly when the class is Bulk. */
	switch (info->cls) {
	case SMC_MSG_CLASS_BULK:
		k_fifo_put(&bulk_fifo, ctx);
		break;
	case SMC_MSG_CLASS_DEFERRED:
	default:
		k_fifo_put(&deferred_fifo, ctx);
		break;
	}
}

static void fold_overflow(void)
{
	atomic_val_t lost = atomic_clear(&overflow_pending);

	if (lost != 0) {
		k_mutex_lock(&host_lock, K_FOREVER);
		ctrl.err_overflow += (uint32_t)lost;
		ctrl_sync(&ctrl.err_overflow);
		k_mutex_unlock(&host_lock);
	}
}

static void dispatcher_main(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_sem_take(&dispatcher_kick, K_FOREVER);

		for (;;) {
			struct smc_msg_ctx *ctx;
			uint64_t word;

			fold_overflow();

			ctx = k_fifo_get(&isr_cpl_fifo, K_NO_WAIT);
			if (ctx != NULL) {
				finish(ctx, ctx->status);
				continue;
			}

			/* Admin words first, so teardown never waits behind SUBMITs. */
			if (k_msgq_get(&smc_msg_admin_q, &word, K_NO_WAIT) == 0) {
				handle_admin(word);
				continue;
			}

			if (k_msgq_get(&smc_msg_msg_q, &word, K_NO_WAIT) == 0) {
				handle_submit(word);
				continue;
			}

			/* Pull anything the mailbox held back while the queues were full. */
			if (tp->doorbell_poll != NULL) {
				tp->doorbell_poll();
				if (k_msgq_num_used_get(&smc_msg_admin_q) != 0 ||
				    k_msgq_num_used_get(&smc_msg_msg_q) != 0) {
					continue;
				}
			}

			break;
		}
	}
}

static void worker_main(void *p1, void *p2, void *p3)
{
	struct k_fifo *fifo = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		run_handler(k_fifo_get(fifo, K_FOREVER));
	}
}

int smc_msg_post_doorbell(uint64_t word)
{
	int rc;

	switch (SMC_MSG_DB_OP(word)) {
	case SMC_MSG_DB_OP_NONE:
		return 0;

	case SMC_MSG_DB_OP_POOL_TEARDOWN:
		/* From now on, refuse every new host access. */
		atomic_set(&pool_state, POOL_STOPPING);
		__fallthrough;
	case SMC_MSG_DB_OP_POOL_SETUP:
		rc = k_msgq_put(&smc_msg_admin_q, &word, K_NO_WAIT);
		break;

	default:
		rc = k_msgq_put(&smc_msg_msg_q, &word, K_NO_WAIT);
		break;
	}

	if (rc != 0) {
		/* Wake the dispatcher anyway: it will make room and poll for the rest. */
		k_sem_give(&dispatcher_kick);
		return -EAGAIN;
	}

	k_sem_give(&dispatcher_kick);
	return 0;
}

void smc_msg_count_overflow(uint32_t count)
{
	atomic_add(&overflow_pending, count);
	k_sem_give(&dispatcher_kick);
}

void smc_msg_get_stats(struct smc_msg_stats *stats)
{
	k_mutex_lock(&host_lock, K_FOREVER);
	stats->pool_active = pool_iova != 0 && atomic_get(&pool_state) == POOL_ACTIVE;
	stats->pool_iova = pool_iova;
	stats->num_slots = pool_slots;
	stats->pool_gen = pool_gen;
	stats->dispatched = stat_dispatched;
	stats->completed = stat_completed;
	stats->dropped_completions = stat_dropped_completions;
	stats->ctrl = ctrl;
	k_mutex_unlock(&host_lock);
}

smc_msg_handler_t smc_msg_find_handler(uint16_t opcode)
{
	STRUCT_SECTION_FOREACH(smc_msg_handler_reg, reg) {
		if (reg->opcode == opcode) {
			return reg->handler;
		}
	}

	return NULL;
}

const struct smc_msg_transport *smc_msg_get_transport(void)
{
	return tp;
}

void smc_msg_get_pool_info(uint32_t *slots, uint32_t *gen)
{
	k_mutex_lock(&host_lock, K_FOREVER);
	*slots = pool_slots;
	*gen = pool_gen;
	k_mutex_unlock(&host_lock);
}

int smc_msg_init(const struct smc_msg_transport *transport)
{
	if (tp != NULL) {
		return -EALREADY;
	}

	if (transport == NULL || transport->host_read == NULL || transport->host_write == NULL ||
	    transport->host_flush == NULL || transport->raise_msi == NULL) {
		return -EINVAL;
	}

	tp = transport;

	k_thread_create(&dispatcher_thread, dispatcher_stack,
			K_THREAD_STACK_SIZEOF(dispatcher_stack), dispatcher_main, NULL, NULL, NULL,
			CONFIG_TT_SMC_MSG_DISPATCHER_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&dispatcher_thread, "smc_msg_disp");

	k_thread_create(&deferred_thread, deferred_stack, K_THREAD_STACK_SIZEOF(deferred_stack),
			worker_main, &deferred_fifo, NULL, NULL, CONFIG_TT_SMC_MSG_DEFERRED_PRIO, 0,
			K_NO_WAIT);
	k_thread_name_set(&deferred_thread, "smc_msg_defer");

	k_thread_create(&bulk_thread, bulk_stack, K_THREAD_STACK_SIZEOF(bulk_stack), worker_main,
			&bulk_fifo, NULL, NULL, CONFIG_TT_SMC_MSG_BULK_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&bulk_thread, "smc_msg_bulk");

	return 0;
}
