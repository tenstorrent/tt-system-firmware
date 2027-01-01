# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
# Add the tt-bh-smc-emul snippet (emulated SMC peripherals) on emulated
# boards. Must come before find_package(Zephyr).
include(${CMAKE_CURRENT_LIST_DIR}/../../../../cmake/tt_bh_smc_emul_snippet.cmake)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dmc_pldm_mctp_transport_test)

target_include_directories(app PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/include
)
target_sources(app PRIVATE src/main.c src/testbench.c)
