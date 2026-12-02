/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include "device_events.h"

#include <errno.h>

#include <tenstorrent/msgqueue.h>
#include <tenstorrent/smc_msg.h>
#include <tenstorrent/sys_init_defines.h>
#include <zephyr/drivers/misc/bh_fwtable.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>

#include "gddr.h"
#include "harvesting.h"
#include "noc.h"
#include "noc2axi.h"
#include "noc_init.h"
#include "pcie.h"
#include "telemetry.h"
#include "timer.h"

BUILD_ASSERT(sizeof(struct event_ring_entry) == 32, "event ring entry is 32 bytes");
BUILD_ASSERT(offsetof(struct event_ring, entries) == 32, "event ring header is 32 bytes");
BUILD_ASSERT(IS_POWER_OF_TWO(EVENT_RING_NUM_ENTRIES), "event ring size is a power of 2");

/* CSM is the SMC's RAM, so the ring is visible to the host where it is. */
static struct event_ring ring = {
	.magic = EVENT_RING_MAGIC,
	.version = EVENT_RING_VERSION,
	.entry_size = sizeof(struct event_ring_entry),
	.num_entries = EVENT_RING_NUM_ENTRIES,
};

/* Serializes appends; callers may be ISRs. */
static struct k_spinlock event_lock;

/* Set at init from the firmware table's feature_enable.device_events_en. */
static bool events_enabled;

static const struct device *const fwtable_dev = DEVICE_DT_GET(DT_NODELABEL(fwtable));

void event_doorbell(void)
{
	SendHostDoorbellMsi();
}

/*
 * Firmware never writes an entry the host has not released by advancing rptr, so the host
 * can read [rptr, wptr) without racing us. An rptr that is not within the last
 * num_entries records is a host bug; treat the ring as full rather than trust it.
 */
static uint32_t event_ring_append_locked(uint16_t type, uint16_t source, uint32_t cause,
					 const uint32_t data[3])
{
	uint32_t s = ring.wptr;
	struct event_ring_entry *e = &ring.entries[s % EVENT_RING_NUM_ENTRIES];

	if (s - ring.rptr >= EVENT_RING_NUM_ENTRIES) {
		ring.overflow++;
		return s;
	}

	e->type = type;
	e->source = source;
	e->cause = cause;
	e->data[0] = data[0];
	e->data[1] = data[1];
	e->data[2] = data[2];
	e->timestamp = TimerTimestamp();
	e->seq = s;

	barrier_dmem_fence_full();
	ring.wptr = s + 1;

	return s + 1;
}

int event_ring_append_no_doorbell(uint16_t type, uint16_t source, uint32_t cause,
				  const uint32_t data[3])
{
	k_spinlock_key_t key;

	if (!events_enabled) {
		return -ENODEV;
	}

	if (type > EVENT_TYPE_FW_MAX) {
		return -EINVAL;
	}

	key = k_spin_lock(&event_lock);
	event_ring_append_locked(type, source, cause, data);
	k_spin_unlock(&event_lock, key);

	return 0;
}

int event_ring_append(uint16_t type, uint16_t source, uint32_t cause, const uint32_t data[3])
{
	int ret = event_ring_append_no_doorbell(type, source, cause, data);

	if (ret == 0) {
		barrier_dmem_fence_full();
		event_doorbell();
	}

	return ret;
}

/**
 * @brief Handler for test submessage @ref TT_SUB_MSG_TEST_EVENT_RECORD
 *
 * @see test_event_record_submsg
 */
static uint8_t test_event_record_handler(const struct test_event_record_submsg *rqst,
					 struct response *response)
{
	uint32_t data[3] = {rqst->data[0], rqst->data[1], 0};
	uint32_t wptr = ring.wptr;

	if (!events_enabled) {
		return ENOTSUP;
	}

	if (rqst->type != EVENT_TYPE_TEST) {
		return EINVAL;
	}

	/* repeat 0 sends only the doorbell, so the host can test an MSI with nothing new. */
	if (rqst->repeat > EVENT_RING_TEST_MAX_REPEAT) {
		return EINVAL;
	}

	/* Lock per record so a long batch does not hold off interrupts. */
	for (uint32_t i = 0; i < rqst->repeat; i++) {
		k_spinlock_key_t key = k_spin_lock(&event_lock);

		data[2] = rqst->data[2] + i;
		wptr = event_ring_append_locked(rqst->type, rqst->source, rqst->cause, data);

		k_spin_unlock(&event_lock, key);
	}

	barrier_dmem_fence_full();
	event_doorbell();

	response->data[1] = wptr;
	return 0;
}

/*
 * Tile events: a tile writes a record into its own L1 and announces it through the PMM
 * mailbox; ARC reads flagged records, stamps the source from the tile's coordinates, and
 * appends them to the ring.  See the "Tile events" section of
 * doc/services/device_events/index.rst for the mailbox message layout and handshake.
 */
#define TILE_RECORD_MAGIC 0x54455654 /* "TEVT" */
#define TILE_EVENT_TLB    15

#define PMM_BASE               0x80400000
#define PMM_MESSAGE            (PMM_BASE + 0x000)
#define PMM_CTRL               (PMM_BASE + 0x004)
#define PMM_FLG0_THR_TOTAL     (PMM_BASE + 0x150)
#define PMM_FLG0_CNT_IRQ       (PMM_BASE + 0x204)
#define PMM_FLG0_CNT_IRQ_MASK  (PMM_BASE + 0x208)
#define PMM_FLG0_CNT_IRQ_PRIO  (PMM_BASE + 0x20C)
#define PMM_IRQ_EN             (PMM_BASE + 0x250)
#define PMM_FLG0_COL_STAT      (PMM_BASE + 0x26C)
#define PMM_FLG0_COL_BITMAP(x) (PMM_BASE + 0x27C + 4 * (x))
#define PMM_MAILBOX(x, y)      (PMM_BASE + 0x800 + 4 * (17 * (y) + (x)))
#define PMM_CTRL_ENABLE        BIT(0)
#define PMM_CTRL_CLEAR         BIT(1)
#define PMM_IRQ_TOTAL          BIT(8)
#define PMM_FLAG0              BIT(12)
/* ARC Interrupts: pmm_irq is lines 76-77; the total count is routed to the urgent line. */
#define PMM_IRQ_URGENT         77

/*
 * Whether NOC 0 (x, y) is an enabled Tensix, Ethernet or GDDR tile: not harvested, and for
 * GDDR not masked off by the firmware table either (GetDramMask()).  A NOC access to a
 * tile that isn't there can hang.
 */
static bool pmm_tile_enabled(uint32_t x, uint32_t y)
{
	if (x >= NOC_X_SIZE || y >= NOC_Y_SIZE) {
		return false;
	}

	uint8_t px = NocToPhysX(x, 0);

	if (px == 0 || px == NOC_X_SIZE - 1) {
		/* GDDR columns: 4 instances each, 3 NOC nodes per instance. */
		uint8_t gddr_inst = (px ? 4 : 0) + NocToPhysY(y, 0) / 3;

		return GetDramMask() & BIT(gddr_inst);
	}
	if (px > NUM_TENSIX_X) {
		return false; /* L2CPU, ARC and security column */
	}
	if (y == 1) {
		return tile_enable.eth_enabled & BIT(px - 1);
	}
	return y >= 2 && (tile_enable.tensix_col_enabled & BIT(px - 1));
}

static void pmm_work_handler(struct k_work *work)
{
	/*
	 * One scan per run. A tile that re-announces without waiting for its ack keeps its
	 * flag set; scanning again here would hold the system work queue, which also serves
	 * host messages, fan control and GDDR thermal trip.
	 */
	uint32_t cols = ReadReg(PMM_FLG0_COL_STAT);

	for (uint32_t x = 0; cols != 0; x++, cols >>= 1) {
		if (!(cols & 1)) {
			continue;
		}
		uint32_t rows = ReadReg(PMM_FLG0_COL_BITMAP(x));

		for (uint32_t y = 0; rows != 0; y++, rows >>= 1) {
			if (!(rows & 1)) {
				continue;
			}
			uint32_t addr = (ReadReg(PMM_MAILBOX(x, y)) & 0xFFF) << 9;
			bool ok = pmm_tile_enabled(x, y);
			uint8_t tx = 0, ty = 0;
			uint32_t w[6];

			if (ok) {
				NocPhysicalToLogical(x, y, &tx, &ty);
				NOC2AXITlbSetup(0, TILE_EVENT_TLB, tx, ty, addr);
				for (int i = 0; i < 6; i++) {
					w[i] = NOC2AXIRead32(0, TILE_EVENT_TLB, addr + 4 * i);
				}
				ok = w[0] == TILE_RECORD_MAGIC &&
				     (w[1] & 0xFFFF) <= EVENT_TYPE_FW_MAX;
			}
			if (ok) {
				event_ring_append(w[1] & 0xFFFF, EVENT_SOURCE_TILE(tx, ty), w[2],
						  &w[3]);
			}
			/*
			 * Clear the flag before the ack, or the tile's next one is lost.
			 * The slot is keyed by NOC 0 coordinates.
			 */
			WriteReg(PMM_MESSAGE, x << 26 | y << 20);
			if (ok) {
				NOC2AXIWrite32(0, TILE_EVENT_TLB, addr, 0);
			}
		}
	}

	/*
	 * Clear the latched count IRQ before looking, so a flag set after this re-latches it. If
	 * flags are left, go to the back of the queue and keep the IRQ off until they clear.
	 */
	WriteReg(PMM_FLG0_CNT_IRQ, PMM_IRQ_TOTAL);
	if (ReadReg(PMM_FLG0_COL_STAT) != 0) {
		k_work_submit(work);
		return;
	}
	irq_enable(PMM_IRQ_URGENT);
}

static K_WORK_DEFINE(pmm_work, pmm_work_handler);

static __maybe_unused void pmm_isr(const void *arg)
{
	irq_disable(POINTER_TO_UINT(arg));
	k_work_submit(&pmm_work);
}

static void pmm_init(void)
{
	WriteReg(PMM_CTRL, PMM_CTRL_ENABLE | PMM_CTRL_CLEAR);
	WriteReg(PMM_CTRL, PMM_CTRL_ENABLE);
	WriteReg(PMM_FLG0_THR_TOTAL, 1);
	/* Route the total count to the urgent line, and unmask only the total. */
	WriteReg(PMM_FLG0_CNT_IRQ_PRIO, PMM_IRQ_TOTAL);
	WriteReg(PMM_FLG0_CNT_IRQ_MASK, 0xFF);
	WriteReg(PMM_FLG0_CNT_IRQ, 0x1FF);
#if CONFIG_ARC
	IRQ_CONNECT(PMM_IRQ_URGENT, 0, pmm_isr, PMM_IRQ_URGENT, 0);
	irq_enable(PMM_IRQ_URGENT);
#endif
	WriteReg(PMM_IRQ_EN, BIT(0) | BIT(1));
}

bool DeviceEventsEnabled(void)
{
	return tt_bh_fwtable_get_fw_table(fwtable_dev)->feature_enable.device_events_en;
}

static int device_events_init(void)
{
	/* Disabled: publish no ring and leave PMM alone, as firmware without events would. */
	events_enabled = DeviceEventsEnabled();
	if (!events_enabled) {
		return 0;
	}

	UpdateTelemetryEventRing((uint32_t)&ring);

	/*
	 * Tile forwarding reads each tile at its translated coordinates, so it needs NOC
	 * translation; without it (e.g. in cable-fault mode) only ARC raises events.
	 */
	if (IsNocTranslationEnabled()) {
		pmm_init();
	}
	return 0;
}
/* Publish alongside the rest of telemetry. */
SYS_INIT(device_events_init, POST_KERNEL, init_telemetry_PRIO);

/** @brief Dispatcher for test submessages
 * @param[in] request The test request with submsg_ID
 * @param[out] response The response to the host
 * @return The submessage's status, or ENOTSUP for an unknown submessage
 */
static uint8_t test_cmd_handler(const union request *request, struct response *response)
{
	switch (request->test_cmd.submsg_ID) {
	case TT_SUB_MSG_TEST_EVENT_RECORD:
		return test_event_record_handler(&request->test_cmd.submsg_data.event_record,
						 response);

	default:
		return ENOTSUP;
	}
}

REGISTER_MESSAGE(TT_SMC_MSG_TEST_CMD, test_cmd_handler);
