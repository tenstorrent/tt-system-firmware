/*
 * Copyright (c) 2025 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/sys_io.h>

#include "platform.h"
#ifdef CONFIG_SIVAL_SDK
#include "tt_grendel_shim.h"
#endif
#include "soc.h"

LOG_MODULE_REGISTER(soc, CONFIG_LOG_DEFAULT_LEVEL);

#define GR_SCRATCH_REG_COUNT  16U
#define GR_SCRATCH_REG_STRIDE 8U

__weak void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	LOG_ERR("Fatal error: reason %u", reason);
	for (unsigned int index = 0; index < GR_SCRATCH_REG_COUNT; index++) {
		LOG_ERR("SCRATCH[%u] = 0x%08x", index,
			sys_read32(SCRATCH_REG_BASE + (index * GR_SCRATCH_REG_STRIDE)));
	}

	LOG_PANIC();
	LOG_ERR("Halting system");
	k_fatal_halt(reason);
	CODE_UNREACHABLE;
}

#define UART_INIT_IF_OKAY(n, ...)                                                                  \
	do {                                                                                       \
		if (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(uart##n))) {                              \
			uart_x_init(SMC_CPU_CTRL_LOCAL_BASE_REG_DEFAULT +                          \
				    SMC_CPU_UART_WRAP##n##_UART_CTRL_REG_ADDR);                    \
		}                                                                                  \
	} while (false)

#define I3C_ROLE(n)                                                                                \
	(DT_ENUM_HAS_VALUE(DT_NODELABEL(i3c##n), tenstorrent_i3c_role, controller)                 \
		 ? I3C_DEVICE_ROLE_MAIN_CONTROLLER                                                 \
		 : I3C_DEVICE_ROLE_TARGET)

#define I3C_INIT_IF_OKAY(n, ...)                                                                   \
	do {                                                                                       \
		if (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(i3c##n))) {                               \
			i3c_x_init(SMC_CPU_CTRL_LOCAL_BASE_REG_DEFAULT +                           \
					   SMC_CPU_I3C_WRAP_##n##_I3C_CTRL_REG_MAP_BASE_ADDR,      \
				   I3C_ROLE(n));                                                   \
		}                                                                                  \
	} while (false)

static void uart_x_init(uint32_t base_addr)
{
	UART_CTRL_reg_u uart_ctrl;

	uart_ctrl.val = sys_read32(base_addr);
	uart_ctrl.f.uart_en = 1;
	uart_ctrl.f.uart_reset_n_n0_scan = 1;
	sys_write32(uart_ctrl.val, base_addr);
}

/* PINSTRAPS_GROUP_1A.device_role encodings */
#define I3C_DEVICE_ROLE_MAIN_CONTROLLER 0x0
#define I3C_DEVICE_ROLE_TARGET          0x2

/*
 * The controller samples its straps only when its reset is released, so device_role must be
 * written while the I3C is held in reset. BL0 leaves the I3C running as a target with device_role
 * set to target, so an I3C whose devicetree node sets tenstorrent,i3c-role to "controller" (the
 * primary Keraunos) is reset into the controller role. A target I3C (Mimir, Quasar, secondary
 * Keraunos) keeps one that BL0 already runs as a target, along with the dynamic address the
 * controller gave it, and is reset into the target role otherwise.
 */
static void i3c_x_init(uint32_t i3c_base_addr, uint32_t role)
{
	const uint32_t ctrl_addr =
		i3c_base_addr + SMC_CPU_I3C_WRAP_0_I3C_CTRL_I3C_RESET_CTRL_STATUS_REG_OFFSET;
	const uint32_t pinstraps_addr =
		i3c_base_addr + SMC_CPU_I3C_WRAP_0_I3C_CTRL_PINSTRAPS_GROUP_1A_REG_OFFSET;
	I3C_CTRL_I3C_RESET_CTRL_STATUS_reg_u i3c_ctrl;
	I3C_CTRL_PINSTRAPS_GROUP_1A_reg_u i3c_pinstraps;

	i3c_ctrl.val = sys_read32(ctrl_addr);
	i3c_pinstraps.val = sys_read32(pinstraps_addr);

	bool running = i3c_ctrl.f.i3c_reset_n_n0_scan && i3c_ctrl.f.reg_reset_n_n0_scan;

	if (!running || (i3c_pinstraps.f.device_role != role)) {
		/* Hold I3Cx in reset */
		i3c_ctrl.f.i3c_reset_n_n0_scan = 0;
		i3c_ctrl.f.reg_reset_n_n0_scan = 0;
		sys_write32(i3c_ctrl.val, ctrl_addr);
		(void)sys_read32(ctrl_addr);

		/* Configure I3C role while in reset */
		i3c_pinstraps.f.device_role = role;
		sys_write32(i3c_pinstraps.val, pinstraps_addr);
	}

	/* Release and enable I3Cx */
	i3c_ctrl.f.i3c_reset_n_n0_scan = 1;
	i3c_ctrl.f.reg_reset_n_n0_scan = 1;
	i3c_ctrl.f.i3c_enable_n0_scan = 1;
	sys_write32(i3c_ctrl.val, ctrl_addr);
}

void uart_init(void)
{

	LISTIFY(4, UART_INIT_IF_OKAY, (;));
}

void i3c_init(void)
{
	LISTIFY(6, I3C_INIT_IF_OKAY, (;));
}

/**
 * @brief Early hardware init hook
 */
void soc_early_init_hook(void)
{
	SMC_WRAP_RESET_UNIT_MASTER_PERIPHERAL_RESETS_reg_u reset_reg;

	reset_reg.val = sys_read32(SMC_CPU_CTRL_LOCAL_BASE_REG_DEFAULT +
				   SMC_CPU_RESET_UNIT_PERIPHERAL_RESETS_REG_ADDR);

	/* Take peripherals out of reset */
	reset_reg.f.uart_reset_n_n0_scan = DT_HAS_COMPAT_STATUS_OKAY(ns16550);
	reset_reg.f.i3c_reset_n_n0_scan = DT_HAS_COMPAT_STATUS_OKAY(cdns_i3c);

	sys_write32(reset_reg.val, SMC_CPU_CTRL_LOCAL_BASE_REG_DEFAULT +
					   SMC_CPU_RESET_UNIT_PERIPHERAL_RESETS_REG_ADDR);

	uart_init();
	i3c_init();
}
