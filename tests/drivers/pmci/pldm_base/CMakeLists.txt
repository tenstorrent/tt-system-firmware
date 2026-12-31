# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(pldm_base_test)

target_sources(app PRIVATE
  src/main.c
)

target_include_directories(app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../../../../drivers/pmci/pldm
)

# The fw_update_bad_uuid scenario: the firmware device is built in but fails to start
if(FWU_INIT_FAILS)
  target_compile_definitions(app PRIVATE FWU_INIT_FAILS)
endif()
