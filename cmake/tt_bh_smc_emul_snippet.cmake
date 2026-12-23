# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

# Enable the tt-bh-smc-emul snippet on boards that emulate the BH SMC, so
# `west build -b <board>` picks it up without `-S`. Include this before
# find_package(Zephyr). Guarded so it isn't added twice when it is also given
# with -S or by twister. BOARD may carry a revision and qualifiers, e.g.
# nucleo_u385rg_q@D/stm32u385xx as twister passes it.
if(BOARD MATCHES "^(native_sim|nucleo_u385rg_q)([@/]|$)"
   AND NOT "tt-bh-smc-emul" IN_LIST SNIPPET)
  list(APPEND SNIPPET tt-bh-smc-emul)
endif()
