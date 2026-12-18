# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

set(BOARD_REVISIONS "cmb" "slt")

# The custom revision format ignores the default in board.yml, so apply it here
if(NOT DEFINED BOARD_REVISION OR "${BOARD_REVISION}" STREQUAL "")
  set(BOARD_REVISION "cmb")
endif()

if(NOT BOARD_REVISION IN_LIST BOARD_REVISIONS)
  message(FATAL_ERROR "${BOARD_REVISION} is not a valid revision for tt_qsr1a1. Accepted revisions: ${BOARD_REVISIONS}")
endif()
