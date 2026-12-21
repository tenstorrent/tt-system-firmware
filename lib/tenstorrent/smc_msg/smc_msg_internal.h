/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TENSTORRENT_SMC_MSG_INTERNAL_H_
#define TENSTORRENT_SMC_MSG_INTERNAL_H_

#include <tenstorrent/smc_msg_core.h>

smc_msg_handler_t smc_msg_find_handler(uint16_t opcode);
const struct smc_msg_transport *smc_msg_get_transport(void);
void smc_msg_get_pool_info(uint32_t *slots, uint32_t *gen);

#endif
