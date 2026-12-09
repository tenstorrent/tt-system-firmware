# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BOARD_TT_QSR1A1_STM32U375XX)
  # DMC: the package differs by revision
  if(CONFIG_BOARD_REVISION_SLT)
    board_runner_args(pyocd "--target=stm32u375rgtx")
  else()
    board_runner_args(pyocd "--target=stm32u375veix")
  endif()
  include(${ZEPHYR_BASE}/boards/common/pyocd.board.cmake)
  return()
endif()

if(CONFIG_SOC_TT_QUASAR_SMC)
  board_runner_args(gr_pcie_gdb "--target=q0")
elseif(CONFIG_SOC_TT_MIMIR_SMC)
  board_runner_args(gr_pcie_gdb "--target=m0")
else()
  board_runner_args(gr_pcie_gdb "--target=k0")
endif()

board_set_flasher_ifnset(gr_pcie_gdb)
board_set_debugger_ifnset(gr_pcie_gdb)
board_finalize_runner_args(gr_pcie_gdb)
