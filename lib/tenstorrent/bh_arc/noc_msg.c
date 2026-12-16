/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <tenstorrent/msgqueue.h>
#include <tenstorrent/smc_msg.h>

#include "noc.h"
#include "noc2axi.h"

/*
 * Dedicated NOC2AXI TLB window for host-requested transactions.
 *
 * TLB indices are statically allocated by hand across bh_arc, with no central
 * registry: 0 is a shared scratch window (noc_init, tensix_init, eth, serdes_eth
 * and the NOC DMA driver all reprogram it before each use), 1-5 belong to PCIe
 * and SerDes bring-up, 11 to tt_pcie_log, 12 to PCIe MSI, 13 to the GDDR MRISC
 * and 14 to the PCIe DBI. 14 is the one that must not be borrowed under any
 * circumstances: pcie.c programs it once during init and never again, so
 * clobbering it silently breaks ReadDbiReg()/WriteDbiReg() and therefore MSI
 * delivery. 6-10 and 15 are unused; take 15.
 */
#define NOC_MSG_TLB 15

/*
 * Pre-translation NOC coordinates are NOC_TRANSLATE_ID_WIDTH (5) bits wide --
 * see PRE_TRANSLATION_SIZE in noc_init.c -- so the usable range is wider than
 * the 17x12 grid of NOC0 coordinates. The TLB's own x/y fields are 6 bits, so
 * 32 is the tighter bound and the correct one to enforce.
 */
#define NOC_MSG_COORD_LIMIT 32

/**
 * @brief Handler for @ref TT_SMC_MSG_NOC_TRANSACTION messages
 *
 * @details Programs the dedicated NOC2AXI TLB window at the requested target
 *          and performs the requested load or store through it, repeating it
 *          @ref noc_transaction_rqst::count times.
 *
 *          The window is reprogrammed on every message rather than cached. The
 *          message path is cold, the setup is four register writes, and a cached
 *          window whose target or address range no longer matches would address
 *          the wrong tile without any error -- a far worse failure than the cost
 *          of reprogramming.
 *
 * @param request Pointer to the host request message to be processed
 * @param response Pointer to the response message to be sent back to host
 *
 * @retval 0 Success
 * @retval EINVAL Unknown op, NOC ring other than 0 or 1, coordinate outside
 *                0..31, or a misaligned address
 *
 * @warning A read to a target that never responds wedges ARC. See
 *          @ref noc_transaction_rqst for the full explanation.
 *
 * @see noc_transaction_rqst
 */
static uint8_t noc_transaction_handler(const union request *request, struct response *response)
{
	uint8_t op = request->noc_transaction.op;
	uint8_t noc_id = request->noc_transaction.noc_id;
	uint8_t x = request->noc_transaction.x;
	uint8_t y = request->noc_transaction.y;
	uint32_t count = request->noc_transaction.count;
	uint64_t addr = ((uint64_t)request->noc_transaction.addr_hi << 32) |
			request->noc_transaction.addr_lo;

	if (op != NOC_TRANSACTION_OP_READ32 && op != NOC_TRANSACTION_OP_WRITE32) {
		return EINVAL;
	}

	if (noc_id >= NUM_NOCS) {
		return EINVAL;
	}

	if (x >= NOC_MSG_COORD_LIMIT || y >= NOC_MSG_COORD_LIMIT) {
		return EINVAL;
	}

	if ((addr & (sizeof(uint32_t) - 1)) != 0) {
		return EINVAL;
	}

	if (count == 0) {
		count = 1;
	}

	NOC2AXITlbSetup(noc_id, NOC_MSG_TLB, x, y, addr);

	uint32_t read_data = 0;

	for (uint32_t i = 0; i < count; i++) {
		if (op == NOC_TRANSACTION_OP_READ32) {
			read_data = NOC2AXIRead32(noc_id, NOC_MSG_TLB, addr);
		} else {
			NOC2AXIWrite32(noc_id, NOC_MSG_TLB, addr,
				       request->noc_transaction.write_data);
		}
	}

	response->data[1] = read_data;

	return 0;
}

REGISTER_MESSAGE(TT_SMC_MSG_NOC_TRANSACTION, noc_transaction_handler);
