/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * SMC messaging on Blackhole: the transport for the messaging core.
 *
 * Doorbells: Blackhole has no host-facing 64-bit mailbox, so this file emulates one in CSM
 * (struct smc_msg_bh_mbox): an admin FIFO and a message FIFO the host appends to. The host rings
 * by writing SMC_MSG_BH_DOORBELL_MSI to the ARC MSI catcher, which the legacy message queue
 * already owns; it forwards non-zero values to the hook here. The ISR moves words from the FIFOs
 * into the core's queues and does nothing else. If a core queue is full the word stays in CSM,
 * the host sees the FIFO as fuller, and the dispatcher pulls it later through doorbell_poll.
 *
 * Host memory: a dedicated NOC2AXI TLB to the host-facing PCIe tile, the same path the MSI and
 * the PCIe log backend use. The core serializes every access, so the TLB needs no lock of its
 * own. A read through the same TLB returns only after earlier posted writes have landed, which
 * is how host_flush orders the response before completed and completed before the MSI.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util.h>

#include <tenstorrent/msgqueue.h>
#include <tenstorrent/smc_msg_core.h>
#include <tenstorrent/sys_init_defines.h>

#include "chip_info.h"
#include "noc2axi.h"
#include "pcie.h"
#include "telemetry.h"
#include "timer.h"

LOG_MODULE_REGISTER(smc_msg_bh, CONFIG_TT_SMC_MSG_LOG_LEVEL);

#define SMC_MSG_HOST_RING 0
#define SMC_MSG_HOST_TLB  10
#define SMC_MSG_MAX_BULK  (1024 * 1024)

static volatile struct smc_msg_bh_mbox mbox __aligned(64);
static struct k_spinlock mbox_lock;

static uint8_t pcie_x;
static uint64_t last_write_iova;
static bool have_written;

static struct smc_msg_transport transport;

/* Move one FIFO's words into the core. Caller holds mbox_lock. */
static void drain_fifo(volatile uint32_t *wptr_p, volatile uint32_t *rptr_p,
		       volatile uint64_t *fifo, uint32_t depth)
{
	uint32_t wptr = *wptr_p;
	uint32_t rptr = *rptr_p;

	/* The host never gets more than a FIFO ahead. If it did, its words are lost. */
	if (wptr - rptr > depth) {
		smc_msg_count_overflow(wptr - rptr - depth);
		rptr = wptr - depth;
	}

	/* Read each word only after seeing the wptr that published it. */
	barrier_dmem_fence_full();

	while (rptr != wptr) {
		if (smc_msg_post_doorbell(fifo[rptr % depth]) != 0) {
			break;
		}
		rptr++;
	}

	*rptr_p = rptr;
}

static void drain_mbox(void)
{
	k_spinlock_key_t key = k_spin_lock(&mbox_lock);

	/* Admin first, so a teardown stops the pool before the SUBMITs behind it are taken. */
	drain_fifo(&mbox.admin_wptr, &mbox.admin_rptr, mbox.admin_fifo, SMC_MSG_BH_ADMIN_DEPTH);
	drain_fifo(&mbox.msg_wptr, &mbox.msg_rptr, mbox.msg_fifo, SMC_MSG_BH_MSG_DEPTH);

	k_spin_unlock(&mbox_lock, key);
}

static int host_access(uint64_t iova, void *buf, size_t len, bool write)
{
	uint8_t *p = buf;

	if ((iova % 4) != 0 || (len % 4) != 0) {
		return -EINVAL;
	}

	while (len > 0) {
		uint64_t window_offset = iova & NOC_TLB_WINDOW_ADDR_MASK;
		size_t n = MIN(len, (size_t)(NOC_TLB_WINDOW_ADDR_MASK + 1 - window_offset));
		volatile uint32_t *window;

		NOC2AXITlbSetup(SMC_MSG_HOST_RING, SMC_MSG_HOST_TLB, pcie_x, PCIE_LOGICAL_Y, iova);
		window = GetTlbWindowAddr(SMC_MSG_HOST_RING, SMC_MSG_HOST_TLB, iova);

		for (size_t i = 0; i < n / 4; i++) {
			uint32_t word;

			if (write) {
				memcpy(&word, p + i * 4, sizeof(word));
				window[i] = word;
			} else {
				word = window[i];
				memcpy(p + i * 4, &word, sizeof(word));
			}
		}

		if (write) {
			last_write_iova = iova + n - 4;
			have_written = true;
		}

		iova += n;
		p += n;
		len -= n;
	}

	return 0;
}

static int bh_host_read(uint64_t iova, void *dst, size_t len)
{
	return host_access(iova, dst, len, false);
}

static int bh_host_write(uint64_t iova, const void *src, size_t len)
{
	return host_access(iova, (void *)src, len, true);
}

static int bh_host_flush(void)
{
	uint32_t word;

	if (!have_written) {
		return 0;
	}

	/* A non-posted read can't pass the posted writes ahead of it. */
	return host_access(last_write_iova, &word, sizeof(word), false);
}

static void bh_raise_msi(void)
{
	SendHostDoorbellMsi();
}

static void msi_hook(void)
{
	drain_mbox();
}

static uint32_t make_epoch(void)
{
	/* The reference clock counts from reset; boot takes a different number of ticks every
	 * time (GDDR training alone varies by milliseconds), so its low bits differ per boot.
	 */
	uint64_t t = TimerTimestamp();
	uint32_t epoch = (uint32_t)t ^ (uint32_t)(t >> 32);

	return epoch != 0 ? epoch : 1;
}

static int smc_msg_bh_init(void)
{
	struct bh_pci_property pci0;
	int rc;

	bh_chip_info_pci_property(0, &pci0);
	pcie_x = pci0.pcie_mode == BH_PCIE_MODE_EP ? PCIE_INST0_LOGICAL_X : PCIE_INST1_LOGICAL_X;

	transport.host_read = bh_host_read;
	transport.host_write = bh_host_write;
	transport.host_flush = bh_host_flush;
	transport.raise_msi = bh_raise_msi;
	transport.doorbell_poll = drain_mbox;
	transport.fw_epoch = make_epoch();
	transport.max_bulk = SMC_MSG_MAX_BULK;
	transport.fw_version = GetTelemetryTag(TAG_FLASH_BUNDLE_VERSION);

	rc = smc_msg_init(&transport);
	if (rc != 0) {
		LOG_ERR("messaging core failed to start: %d", rc);
		return rc;
	}

	rc = msgqueue_set_msi_hook(msi_hook);
	if (rc != 0) {
		LOG_ERR("no MSI catcher for the doorbell: %d", rc);
		return rc;
	}

	mbox.version = SMC_MSG_BH_MBOX_VERSION;
	mbox.fw_epoch = transport.fw_epoch;
	mbox.doorbell_msi = SMC_MSG_BH_DOORBELL_MSI;
	mbox.admin_depth = SMC_MSG_BH_ADMIN_DEPTH;
	mbox.msg_depth = SMC_MSG_BH_MSG_DEPTH;
	barrier_dmem_fence_full();
	mbox.magic = SMC_MSG_BH_MBOX_MAGIC;

	/* The host may look for the mailbox as soon as this is published. */
	msgqueue_publish_smc_msg_mbox((uint32_t)(uintptr_t)&mbox);

	LOG_INF("SMC messaging ready: mailbox at %p, epoch 0x%08x", (void *)&mbox,
		transport.fw_epoch);

	return 0;
}
SYS_INIT_APP(smc_msg_bh_init);
