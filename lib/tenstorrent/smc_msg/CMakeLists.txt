# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(smc_msg.c smc_msg_ops.c)
zephyr_linker_sources(ROM_SECTIONS iterables.ld)
