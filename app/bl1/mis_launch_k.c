/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mis_launch.h"
#include <string.h>
#include <tenstorrent/gr_smc.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/misc/tt_bundle_loader.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <errno.h>

LOG_MODULE_REGISTER(mis_launch_k, CONFIG_LOG_DEFAULT_LEVEL);

#define HOST_BOOT_STATE_ADDR   ((uintptr_t)DT_REG_ADDR(DT_NODELABEL(host_boot_state)))
#define BUNDLE_VALIDATION_ADDR ((uintptr_t)DT_REG_ADDR(DT_NODELABEL(bundle_validation)))
#define SMC_RESET_VECTOR0_ADDR 0xC0010000UL

/* Host <-> SMC boot handshake states, written/polled via the host-boot-state scratch register */
#define HOST_BOOT_STATE_WAIT_FOR_BUNDLE (1U)
#define HOST_BOOT_STATE_BUNDLE_STAGED   (2U)

/* Bundle validation handshake bits, in the bundle-validation scratch register */
#define BUNDLE_READY_FOR_VALIDATION_BIT BIT(0)
#define BUNDLE_VALIDATED_BIT            BIT(1)

/* Without the Mimir boot node (no_mimir.overlay) Keraunos boots to MIS alone: every Mimir step
 * below compiles to a no-op.
 */
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(mimir_boot))

/* Mimir signals it is ready on K's inbound mbox0 channel 1 */
#define MIS_MBOX_CHANNEL 1

/* Writing M's outbound channel 0 triggers Mimir's RX on its inbound channel 1 */
#define M_MBOX_CHANNEL 0

/* SMC AXI DMA channel used to copy the M-SMC MIS image to Mimir */
#define M_MIS_DMA_CHANNEL 0

/* Bundles place the M-SMC MIS image at TOC index 1 */
#define M_MIS_TOC_INDEX 1

static void mis_mbox_rx_cb(const struct device *dev, mbox_channel_id_t channel_id, void *user_data,
			   struct mbox_msg *msg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel_id);
	ARG_UNUSED(msg);
	k_sem_give((struct k_sem *)user_data);
}

static int mimir_wait_ready(void)
{
	const struct device *mbox = DEVICE_DT_GET(DT_NODELABEL(mbox0));
	struct k_sem ready_sem;

	k_sem_init(&ready_sem, 0, 1);

	if (!device_is_ready(mbox)) {
		LOG_ERR("mbox0 device is not ready");
		return -ENODEV;
	}

	int ret = mbox_register_callback(mbox, MIS_MBOX_CHANNEL, mis_mbox_rx_cb, &ready_sem);

	if (ret != 0) {
		LOG_ERR("Failed to register mbox callback: %d", ret);
		return ret;
	}

	ret = mbox_set_enabled(mbox, MIS_MBOX_CHANNEL, true);
	if (ret != 0) {
		LOG_ERR("Failed to enable mbox channel %d: %d", MIS_MBOX_CHANNEL, ret);
		return ret;
	}

	LOG_INF("Waiting for Mimir ready signal on mbox channel %d", MIS_MBOX_CHANNEL);
	k_sem_take(&ready_sem, K_FOREVER);

	LOG_INF("Mimir signalled ready");
	mbox_set_enabled(mbox, MIS_MBOX_CHANNEL, false);
	return 0;
}

static int mimir_dma_copy(uint64_t dst, uint64_t src, uint64_t len)
{
	const struct device *dma = DEVICE_DT_GET(DT_NODELABEL(dma0));
	struct dma_block_config block = {
		.source_address = src,
		.dest_address = dst,
		.block_size = (uint32_t)len,
	};
	struct dma_config cfg = {
		.channel_direction = MEMORY_TO_MEMORY,
		.block_count = 1,
		.head_block = &block,
	};
	int ret;

	if (!device_is_ready(dma)) {
		LOG_ERR("dma0 device is not ready");
		return -ENODEV;
	}

	if (len > UINT32_MAX) {
		return -E2BIG;
	}

	ret = dma_config(dma, M_MIS_DMA_CHANNEL, &cfg);
	if (ret != 0) {
		return ret;
	}

	return dma_start(dma, M_MIS_DMA_CHANNEL);
}

/* Copy the M-SMC MIS image to Mimir and prod Mimir's mbox so it jumps to it */
static int mimir_start_mis(uintptr_t payload, const struct fw_bundle_toc *toc)
{
	const struct device *m1_mbox = DEVICE_DT_GET(DT_NODELABEL(m1_mbox));
	const struct fw_bundle_toc_entry *entry = &toc->entries[M_MIS_TOC_INDEX];
	uint64_t payload_word = 0;
	struct mbox_msg msg = {
		.data = &payload_word,
		.size = sizeof(payload_word),
	};
	int ret;

	if (toc->image_count <= M_MIS_TOC_INDEX || entry->type != FW_BUNDLE_IMG_TYPE_SMC_MIS) {
		LOG_ERR("No SMC MIS image found at TOC index %d", M_MIS_TOC_INDEX);
		return -ENOENT;
	}

	ret = mimir_dma_copy(entry->load_addr, payload + entry->offset, entry->length);
	if (ret != 0) {
		LOG_WRN("DMA of M-SMC MIS to 0x%llx failed (%d), falling back to memcpy",
			(unsigned long long)entry->load_addr, ret);
		memcpy((void *)(uintptr_t)entry->load_addr, (const void *)(payload + entry->offset),
		       entry->length);
	}

	/* A failed prod leaves Mimir waiting but does not stop Keraunos from booting */
	ret = mbox_send(m1_mbox, M_MBOX_CHANNEL, &msg);
	if (ret != 0) {
		LOG_ERR("Failed to signal Mimir over m_mbox: %d", ret);
	}

	return 0;
}

#else /* no Mimir */

static int mimir_wait_ready(void)
{
	return 0;
}

static int mimir_start_mis(uintptr_t payload, const struct fw_bundle_toc *toc)
{
	ARG_UNUSED(payload);
	ARG_UNUSED(toc);
	return 0;
}

#endif /* mimir_boot */

void launch_mis(void)
{
	/* First, wait for Mimir boot to complete */
	if (mimir_wait_ready() < 0) {
		return;
	}

	/* Pre-emptively Clear bundle validation */
	sys_write32(0, BUNDLE_VALIDATION_ADDR);

	/* A) Tell the host we are ready to receive a bundle */
	sys_write32(HOST_BOOT_STATE_WAIT_FOR_BUNDLE, HOST_BOOT_STATE_ADDR);

	/* B) Wait for the host to stage the bundle in the staging area */
	LOG_INF("Waiting for BUN3 staging");
	while ((sys_read32(HOST_BOOT_STATE_ADDR) & 0xf) != HOST_BOOT_STATE_BUNDLE_STAGED) {
		k_busy_wait(100);
	}

	/* C) TODO: Close host access to the staging area*/

	/* D) Request validation of the staged bundle */
	sys_write32(BUNDLE_READY_FOR_VALIDATION_BIT, BUNDLE_VALIDATION_ADDR);

	/* E) Wait for validation to complete */
	LOG_INF("Waiting for BUN3 validation");
	while (!(sys_read32(BUNDLE_VALIDATION_ADDR) & BUNDLE_VALIDATED_BIT)) {
		k_busy_wait(100);
	}

	const struct fw_bundle_manifest *manifest =
		(const struct fw_bundle_manifest *)TT_BUN3_STAGING_AREA_ADDR;
	const uintptr_t payload = TT_BUN3_STAGING_AREA_ADDR + manifest->payload_offset;
	const struct fw_bundle_toc *toc = (const struct fw_bundle_toc *)payload;

	/* Bundles place the K-SMC MIS image at TOC index 0 */
	const struct fw_bundle_toc_entry *k_mis_entry = &toc->entries[0];

	if (toc->image_count == 0 || k_mis_entry->type != FW_BUNDLE_IMG_TYPE_SMC_MIS) {
		LOG_ERR("No SMC MIS image found at TOC index 0");
		return;
	}

	/* F) Hand Mimir its MIS image */
	if (mimir_start_mis(payload, toc) < 0) {
		return;
	}

	LOG_INF("Jumping to SMC MIS at 0x%llx", (unsigned long long)k_mis_entry->entry_point);
	/* We don't have to copy the image. BUN3 is placed so that we can immediately jump to the
	 * right location
	 */
	/* G) Jump to SMC MIS. Does not return; MIS owns the core from here on. */
	sys_write64(k_mis_entry->entry_point, SMC_RESET_VECTOR0_ADDR);
	gr_smc_jump_to(k_mis_entry->entry_point);
}
