/*
 * Copyright (c) 2024 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TELEMETRY_H
#define TELEMETRY_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @defgroup telemetry Telemetry
 * @brief Telemetry definitions and functions
 *
 * @ref telemetry_tags "Telemetry Tags" describes the various telemetry indices the SMC firmawre
 * currently supports. @ref telemetry_table "Telemetry Table" provides telemetry tracking
 * infrastructure related information.
 *
 */

/** @brief  The current version of the tenstorrent telemetry interface
 * v0.1.0 - Only update when redefining the meaning of an existing tag
 * Semver format: 0 x 00 Major Minor Patch
 */
#define TELEMETRY_VERSION 0x00000100

/**
 * @defgroup telemetry_feature_capabilities Feature Capabilities
 * @ingroup telemetry
 * @brief Feature capability and active-configuration telemetry definitions.
 *
 * Firmware feature capabilities are organized into telemetry register pairs:
 * one register reports which features are supported by the firmware, and the
 * matching register reports which of those features are currently enabled.
 *
 * The currently allocated telemetry pair is:
 *
 * <table>
 * <tr>
 * <th>Capability register</th><th>Active-config register</th><th>Shared bit layout</th>
 * </tr>
 * <tr>
 * <td>@ref TAG_FW_CAPABILITIES_0</td>
 * <td>@ref TAG_FW_ACTIVE_CONFIG_0</td>
 * <td>@ref telemetry_feature_flags_bits_0_t</td>
 * </tr>
 * </table>
 * @{
 */

/** @brief Bit definitions shared by firmware capability and active-configuration telemetry.
 *
 * These bit positions are shared by both @ref TAG_FW_CAPABILITIES_0 and
 * @ref TAG_FW_ACTIVE_CONFIG_0.
 *
 * For any bit defined here:
 *
 * | Telemetry register | Meaning of bit value 1 |
 * | --- | --- |
 * | @ref TAG_FW_CAPABILITIES_0 | The firmware supports the feature. |
 * | @ref TAG_FW_ACTIVE_CONFIG_0 | The feature is currently enabled. |
 */
typedef struct {
	/** @brief Kernel-throttler-at-AICLK-floor feature.
	 *
	 * This bit is controlled at runtime by the host with
	 * @ref TT_SMC_MSG_CHARACTERISATION using
	 * @ref TT_SUB_MSG_SET_KERNEL_THROTTLER_ENABLED.
	 */
	uint32_t kernel_nops_at_aiclk_fmin: 1;

	/** @brief GDDR thermal-trip action feature.
	 *
	 * When enabled, sustained or critical GDDR over-temperature engages a
	 * CATMON thermal trip (shutting the ASIC down). This bit is controlled
	 * at runtime by the host with @ref TT_SMC_MSG_CHARACTERISATION using
	 * @ref TT_SUB_MSG_SET_GDDR_THERM_TRIP_ENABLED.
	 */
	uint32_t gddr_therm_trip: 1;

	/** @brief Extended board ID. */
	uint32_t extended_board_id: 1;

	/** @brief HDMA channel 1 is left to the host driver.
	 *
	 * Firmware uses only HDMA read and write channel 0, sets channel 0's PF_DEPTH to 7
	 * at PCIe init (8 prefetch entries for each of channels 0 and 1), and advertises a
	 * second MSI vector for the host driver's HDMA completions. Always enabled when
	 * supported.
	 */
	uint32_t hdma_host_channel_1: 1;

	/** @brief Device event reporting.
	 *
	 * When enabled, firmware publishes the device event ring in
	 * @ref TAG_EVENT_RING_ADDR and, while NOC translation is active, forwards tile
	 * events to it. This bit is set by the firmware table
	 * (feature_enable.device_events_en) at boot.
	 */
	uint32_t device_events: 1;

	/** @brief Reserved for future use. */
	uint32_t reserved: 27;
} telemetry_feature_flags_bits_0_t;

/** @brief Packed 32-bit representation of @ref telemetry_feature_flags_bits_0_t. */
typedef union {
	uint32_t u32_all;
	telemetry_feature_flags_bits_0_t bits;
} telemetry_feature_flags_0_t;

/** @} */ /* end of telemetry_feature_capabilities */

/**
 * @defgroup telemetry_tags Telemetry Tags
 * @ingroup telemetry
 * @brief Telemetry tag definitions
 * @{
 */

/**
 * @brief High part of the board ID (upper 32 bits of the 64-bit legacy board ID).
 *
 * Static. The legacy board ID is the 64-bit board ID format that predates the 80-bit extended
 * board ID (@ref TAG_BOARD_ID_EXT_HIGH, @ref TAG_BOARD_ID_EXT_MIDDLE, @ref TAG_BOARD_ID_EXT_LOW).
 * It is the stored ID itself on boards that only have a 64-bit ID. On boards with an extended
 * ID, firmware derives it from the extended ID, which is lossy:
 * - [63:32] = extended ID [79:48]
 * - [31:12] = extended ID [35:16]
 * - [11:0] = extended ID [11:0]
 *
 * Extended ID bits [47:36] and [15:12] are not present in the legacy value.
 *
 * The only field firmware decodes is the board type (the board model, for example P150A):
 * - Legacy ID: bits [55:36].
 * - Extended ID: bits [71:52], the middle five hex digits of the part number held in bits
 *   [79:48].
 */
#define TAG_BOARD_ID_HIGH 1

/** @brief Low part of the board ID (lower 32 bits of the 64-bit legacy board ID). See
 * @ref TAG_BOARD_ID_HIGH. Static.
 */
#define TAG_BOARD_ID_LOW 2

/**
 * @brief ASIC ID (deprecated, 32 bits).
 *
 * Not populated by Blackhole or Grendel firmware: it has no tag table entry. It
 * was dropped on Blackhole when the fused ASIC ID turned out to be 64 bits wide; use
 * @ref TAG_ASIC_ID_HIGH and @ref TAG_ASIC_ID_LOW. The ID is kept reserved because tag IDs
 * are permanent.
 */
#define TAG_ASIC_ID 3

/**
 * @brief Harvesting state of the system (deprecated).
 *
 * Blackhole firmware writes a constant 0 and never updates it. The tag is kept reserved
 * because tag IDs are permanent and host software may still read it. The harvesting result is
 * reported by @ref TAG_ENABLED_TENSIX_COL, @ref TAG_ENABLED_ETH, @ref TAG_ENABLED_GDDR and
 * @ref TAG_ENABLED_L2CPU.
 */
#define TAG_HARVESTING_STATE 4

/**
 * @brief Update interval for telemetry in milliseconds.
 *
 * The interval at which the dynamic tags are refreshed (default
 * @ref TELEM_UPDATE_INTERVAL_DEFAULT_MS). It is the requested period of the refresh timer,
 * not a measured one. Tracks changes made by the host, see @ref TelemetrySetUpdateInterval.
 */
#define TAG_UPDATE_TELEM_SPEED 5

/**
 * @brief VCore voltage in millivolts.
 *
 * Sampled at each telemetry update (see @ref TelemetrySetUpdateInterval) by reading the PMBus
 * READ_VOUT register of the VCORE regulator over I2C (0.5 mV per LSB). Stored as an integer
 * number of millivolts; the fraction is truncated.
 */
#define TAG_VCORE 6

/**
 * @brief Measured VCore power in watts.
 *
 * The instantaneous core power, computed by the firmware as @ref TAG_VCORE multiplied by the
 * current that backs @ref TAG_TDC, and stored truncated to an integer number of watts. For the
 * limit see @ref TAG_VCORE_POWER_LIMIT_MAX.
 */
#define TAG_VCORE_POWER 7

/**
 * @brief Measured VCore current in amperes.
 *
 * Despite the name this is not a design limit: it is the instantaneous core current read from
 * the VCORE regulator over AVS (10 mA resolution), stored truncated to an integer number of
 * amperes. For the limit see @ref TAG_TDC_LIMIT_MAX.
 */
#define TAG_TDC 8

/**
 * @brief VDD limits (min and max) in millivolts.
 *
 * - [31:16] maximum VDD
 * - [15:0] minimum VDD
 *
 * Static; copied from the firmware table chip limits at boot.
 */
#define TAG_VDD_LIMITS 9

/**
 * @brief Thermal shutdown limit in degrees Celsius.
 *
 * Static; a firmware constant (110 C, T_J_SHUTDOWN), not read from the firmware table.
 */
#define TAG_THM_LIMIT_SHUTDOWN 10

/**
 * @brief ASIC temperature in degrees Celsius, as signed 16.16 fixed-point.
 *
 * To decode, read the word as a signed 32-bit integer and divide by 65536 (integer part in
 * bits [31:16], fraction in bits [15:0]). The value 0x80000000 means the reading is in error.
 * The source is the average of the eight PVT thermal sensors, cached at each telemetry
 * update or firmware consumer read.
 */
#define TAG_ASIC_TEMPERATURE 11

/** @brief Voltage regulator temperature. Not implemented: always 0. */
#define TAG_VREG_TEMPERATURE 12

/** @brief Board temperature. Not implemented: always 0. */
#define TAG_BOARD_TEMPERATURE 13

/**
 * @brief AI clock frequency in megahertz.
 *
 * The current output frequency, computed from the live AICLK PLL registers at each telemetry
 * update. This is the frequency actually programmed, which can differ from the frequency
 * requested by the arbiters, see @ref TAG_AICLK_ARB_MIN and @ref TAG_AICLK_ARB_MAX. 0 if the
 * clock is disabled.
 */
#define TAG_AICLK 14

/**
 * @brief AXI clock frequency in megahertz.
 *
 * Computed from the live PLL registers at each telemetry update; 0 if the clock is disabled.
 */
#define TAG_AXICLK 15

/**
 * @brief ARC clock frequency in megahertz.
 *
 * Computed from the live PLL registers at each telemetry update; 0 if the clock is disabled.
 */
#define TAG_ARCCLK 16

/** @brief L2CPU clock 0 frequency in megahertz. */
#define TAG_L2CPUCLK0 17

/** @brief L2CPU clock 1 frequency in megahertz. */
#define TAG_L2CPUCLK1 18

/** @brief L2CPU clock 2 frequency in megahertz. */
#define TAG_L2CPUCLK2 19

/** @brief L2CPU clock 3 frequency in megahertz. */
#define TAG_L2CPUCLK3 20

/** @brief Ethernet live status.
 * [15:0] - heartbeat status bitmask
 *      (1 = heartbeat alive, 0 = no heartbeat)
 * [31:16] - live link status bitmask
 *      (1 = link up, 0 = link down)
 *
 * Bit n corresponds to Ethernet instance n; harvested instances always read 0 in both
 * halves. A heartbeat is "alive" when the counter in the Ethernet tile's L1 has changed since
 * the previous telemetry update, so it is a change detector across consecutive updates: it
 * depends on @ref TAG_UPDATE_TELEM_SPEED, and a counter that advances slower than the update
 * interval reads as not alive. The link bit is set when the tile's PCS status register is
 * non-zero at the time of the update.
 */
#define TAG_ETH_LIVE_STATUS 21

/** @brief GDDR training and BIST status.
 * [0] - Training complete GDDR 0
 * [1] - Error GDDR 0
 * [2] - Training complete GDDR 1
 * [3] - Error GDDR 1
 * ...
 * [14] - Training Complete GDDR 7
 * [15] - Error GDDR 7
 * [16] - BIST complete GDDR 0
 * [17] - BIST failed GDDR 0
 * [18] - BIST complete GDDR 1
 * [19] - BIST failed GDDR 1
 * ...
 * [30] - BIST complete GDDR 7
 * [31] - BIST failed GDDR 7
 */
#define TAG_GDDR_STATUS 22

/** @brief GDDR speed in megabits per second.
 *
 * The dram speed reported by the MRISC firmware telemetry table of the last enabled GDDR
 * instance, refreshed at each telemetry update. If no instance can be read the previous value
 * is kept.
 */
#define TAG_GDDR_SPEED 23

/** @brief Ethernet firmware version. */
#define TAG_ETH_FW_VERSION 24

/** @brief GDDR (MRISC) firmware version, `(major << 16) | minor`, read once at boot from the
 * first enabled GDDR instance. 0 if no instance was readable.
 */
#define TAG_GDDR_FW_VERSION 25

/** @brief DM application firmware version. */
#define TAG_DM_APP_FW_VERSION 26

/** @brief DM bootloader firmware version. */
#define TAG_DM_BL_FW_VERSION 27

/** @brief Flash bundle version. */
#define TAG_FLASH_BUNDLE_VERSION 28

/** @brief CM firmware version. */
#define TAG_CM_FW_VERSION 29

/** @brief L2CPU firmware version. */
#define TAG_L2CPU_FW_VERSION 30

/** @brief Fan speed as a percentage. 0xFFFFFFFF if fan control disabled.
 *
 * The speed last reported back by the DMC if it is non-zero, otherwise the speed the SMC fan
 * controller most recently requested. This is therefore a commanded or fed-back duty cycle,
 * not a measurement; see @ref TAG_FAN_RPM for the measured speed.
 */
#define TAG_FAN_SPEED 31

/** @brief Timer heartbeat counter.
 *
 * Incremented once per telemetry update, so it advances at the rate given by
 * @ref TAG_UPDATE_TELEM_SPEED. A host can use it to check that the update loop is alive.
 */
#define TAG_TIMER_HEARTBEAT 32

/** @brief Total number of telemetry tags. The value equals @ref TAG_COUNT of the running
 * firmware, i.e. one more than the highest tag ID.
 */
#define TAG_TELEM_ENUM_COUNT 33

/** @brief Enabled Tensix columns. Static bitmask after harvesting, bit n = column n. */
#define TAG_ENABLED_TENSIX_COL 34

/** @brief Enabled Ethernet interfaces. Static bitmask after harvesting, bit n = instance n. */
#define TAG_ENABLED_ETH 35

/** @brief Enabled GDDR interfaces. Static bitmask after harvesting, bit n = instance n. */
#define TAG_ENABLED_GDDR 36

/** @brief Enabled L2CPU cores. Static bitmask after harvesting, bit n = core n. */
#define TAG_ENABLED_L2CPU 37

/** @brief PCIe usage information.
 *
 * Two 2-bit mode fields, taken from the firmware table PCIe property tables:
 * - [1:0] PCIe instance 0 mode
 * - [3:2] PCIe instance 1 mode
 *
 * Each mode is 0 = disabled, 1 = endpoint, 2 = root port. Static.
 */
#define TAG_PCIE_USAGE 38

/**
 * @brief Input current in amperes (not implemented).
 *
 * Not populated by Blackhole firmware (no tag table entry, data slot never written, reads 0).
 */
#define TAG_INPUT_CURRENT 39

/** @brief NOC translation status. 1 if NOC translation has been enabled, 0 if not. */
#define TAG_NOC_TRANSLATION 40

/** @brief Fan RPM. 0xFFFFFFFF if fan control disabled.
 *
 * The measured speed as last pushed to the SMC by the DMC; the SMC does not measure it
 * itself, so the value is only as fresh as the DMC's most recent message. 0 until the first
 * message arrives.
 */
#define TAG_FAN_RPM 41

/** @brief GDDR 0 and 1 temperature.
 *
 * Read from the MRISC firmware telemetry table of each enabled GDDR instance, using only the
 * low 8 bits of each 16-bit die temperature field. Disabled or unreadable instances read 0.
 *
 * Each die temperature is one byte in degrees Celsius, packed as:
 * - [31:24] GDDR 1 top die
 * - [23:16] GDDR 1 bottom die
 * - [15:8]  GDDR 0 top die
 * - [7:0]   GDDR 0 bottom die
 */
#define TAG_GDDR_0_1_TEMP 42

/** @brief GDDR 2 and 3 temperature.
 *
 * Each die temperature is one byte in degrees Celsius, packed as:
 * - [31:24] GDDR 3 top die
 * - [23:16] GDDR 3 bottom die
 * - [15:8]  GDDR 2 top die
 * - [7:0]   GDDR 2 bottom die
 */
#define TAG_GDDR_2_3_TEMP 43

/** @brief GDDR 4 and 5 temperature.
 *
 * Each die temperature is one byte in degrees Celsius, packed as:
 * - [31:24] GDDR 5 top die
 * - [23:16] GDDR 5 bottom die
 * - [15:8]  GDDR 4 top die
 * - [7:0]   GDDR 4 bottom die
 */
#define TAG_GDDR_4_5_TEMP 44

/** @brief GDDR 6 and 7 temperature.
 *
 * Each die temperature is one byte in degrees Celsius, packed as:
 * - [31:24] GDDR 7 top die
 * - [23:16] GDDR 7 bottom die
 * - [15:8]  GDDR 6 top die
 * - [7:0]   GDDR 6 bottom die
 */
#define TAG_GDDR_6_7_TEMP 45

/** @brief GDDR 0 and 1 corrected errors.
 *
 * Each field is an 8-bit EDC error count from the MRISC telemetry table; the count is
 * truncated to its low 8 bits, so it wraps at 256. Layout of every
 * `TAG_GDDR_x_y_CORR_ERRS` word, for the even instance x and the odd instance y = x + 1:
 * - [31:24] GDDR y corrected write EDC errors
 * - [23:16] GDDR y corrected read EDC errors
 * - [15:8]  GDDR x corrected write EDC errors
 * - [7:0]   GDDR x corrected read EDC errors
 *
 * Disabled instances and instances whose table cannot be read contribute 0.
 */
#define TAG_GDDR_0_1_CORR_ERRS 46

/** @brief GDDR 2 and 3 corrected errors. */
#define TAG_GDDR_2_3_CORR_ERRS 47

/** @brief GDDR 4 and 5 corrected errors. */
#define TAG_GDDR_4_5_CORR_ERRS 48

/** @brief GDDR 6 and 7 corrected errors. */
#define TAG_GDDR_6_7_CORR_ERRS 49

/** @brief GDDR uncorrected errors.
 *
 * One bit per instance and direction, set if the MRISC reports an uncorrected EDC error:
 * - [2n] GDDR n uncorrected read EDC error
 * - [2n+1] GDDR n uncorrected write EDC error
 *
 * Disabled instances and instances whose table cannot be read contribute 0.
 */
#define TAG_GDDR_UNCORR_ERRS 50

/** @brief Maximum GDDR temperature in degrees Celsius.
 *
 * The highest top or bottom die temperature across all enabled GDDR instances, from the same
 * sample as @ref TAG_GDDR_0_1_TEMP to @ref TAG_GDDR_6_7_TEMP. 0 if no instance was readable.
 */
#define TAG_MAX_GDDR_TEMP 51

/** @brief ASIC location, as reported by the firmware table. Static. */
#define TAG_ASIC_LOCATION 52

/** @brief Board power limit in watts.
 *
 * Written only when the DMC sends a power limit (for example from the cable); the value is the
 * smaller of that and the firmware-table board power limit. It reads 0 until that message has
 * been received. Also the limit enforced by the board power throttler.
 */
#define TAG_BOARD_POWER_LIMIT 53

/** @brief Input power in watts.
 *
 * Not measured by the SMC: it is the instantaneous board power reported by the DMC over
 * SMBus plus the per-board additional board power from the firmware table. It is therefore
 * only as fresh as the DMC's most recent message, and 0 until the first arrives.
 */
#define TAG_INPUT_POWER 54

/** @brief Maximum TDC limit in amperes. Static; from the firmware table chip limits. */
#define TAG_TDC_LIMIT_MAX 55

/** @brief Thermal throttle limit in degrees Celsius. Static; from the firmware table. */
#define TAG_THM_LIMIT_THROTTLE 56

/** @brief Firmware build date. */
#define TAG_FW_BUILD_DATE 57

/** @brief TT flash version. */
#define TAG_TT_FLASH_VERSION 58

/** @brief Enabled Tensix rows. */
#define TAG_ENABLED_TENSIX_ROW 59

/** @brief Thermal trip count.
 *
 * Pushed to the SMC by the DMC; the SMC only stores it. 16-bit count as reported by the DMC.
 */
#define TAG_THERM_TRIP_COUNT 60

/** @brief High part of the ASIC ID. */
#define TAG_ASIC_ID_HIGH 61

/** @brief Low part of the ASIC ID. */
#define TAG_ASIC_ID_LOW 62

/** @brief Maximum AI clock frequency in megahertz. Static; the ASIC fmax from the firmware
 * table.
 */
#define TAG_AICLK_LIMIT_MAX 63

/** @brief Maximum VCORE power limit in watts.
 *
 * The core power limit currently enforced by the throttler. Initialised from the firmware
 * table and overwritten whenever the host changes the limit with TT_SMC_MSG_SET_TDP_LIMIT, so
 * it is not constant. Compare with the measured power in @ref TAG_VCORE_POWER.
 */
#define TAG_VCORE_POWER_LIMIT_MAX 64

/**
 * @brief Effective minimum AICLK arbiter value in megahertz, and the effective arbiter
 *
 * The telemetry value contains both the frequency and the arbiter:
 * - Lower 16 bits: frequency in MHz
 * - Upper 16 bits: arbiter number from @ref aiclk_arb_min
 *
 * The frequency represents the highest frequency requested by all enabled minimum arbiters.
 * Multiple arbiters may request minimum frequencies, and the highest value is effective.
 *
 * @see @ref aiclk_arb_min
 */
#define TAG_AICLK_ARB_MIN 65

/**
 * @brief Effective maximum AICLK arbiter value in megahertz, and the effective arbiter.
 *
 * The telemetry value contains both the frequency and the arbiter:
 * - Lower 16 bits: frequency in MHz
 * - Upper 16 bits: arbiter number from @ref aiclk_arb_max
 *
 * The frequency represents the lowest frequency limit imposed by all enabled maximum arbiters.
 * Multiple arbiters may impose maximum frequency limits (e.g., VCORE power, TDC, thermal
 * throttling), and the lowest (most restrictive) value is effective. This value takes precedence
 * over TAG_AICLK_ARB_MIN when determining the final target frequency.
 *
 * @see @ref aiclk_arb_max
 */
#define TAG_AICLK_ARB_MAX 66

/**
 * @brief Bitmask of enabled minimum arbiters.
 *
 * Each bit represents whether a specific minimum frequency arbiter is currently enabled.
 * Bit positions correspond to the values in @ref aiclk_arb_min.
 *
 * @see @ref aiclk_arb_min
 */
#define TAG_ENABLED_MIN_ARB 67

/**
 * @brief Bitmask of enabled maximum arbiters.
 *
 * Each bit represents whether a specific maximum frequency arbiter is currently enabled.
 * Bit positions correspond to the values in @ref aiclk_arb_max.
 *
 * @see @ref aiclk_arb_max
 */
#define TAG_ENABLED_MAX_ARB 68

/**
 * @brief Information on the currently set aiclk value
 *
 * Contains details about why a particular target frequency was chosen,
 * including which arbiter determined the frequency and the reason for the decision.
 *
 * @see @ref aiclk_targ_freq_info
 */
#define TAG_AICLK_PPM_INFO 69

/**
 * @brief Host-adjustable AICLK fmax ceiling in megahertz.
 *
 * This tag reflects the value set by the TT_SMC_MSG_SET_ASIC_HOST_FMAX message.
 * A value of 0 indicates the host has not set a limit.
 *
 * @see @ref set_asic_host_fmax_rqst
 */
#define TAG_HOST_AICLK_LIMIT 70

/** @brief Number of SMBUS target errors observed.
 *
 * Running count since boot, read from the SMBus target driver at each telemetry update.
 */
#define TAG_SMBUS_ERRORS 71

/**
 * @brief noc2axi port MRISC FW is loaded on for each GDDR instance.
 *
 * Each nibble represents the noc2axi port (0, 1 or 2) that MRISC FW is loaded on
 * for a GDDR instance. Nibble i corresponds to GDDR instance i, with instance 0
 * in the least significant nibble. A nibble value of 0xF indicates the instance is
 * disabled/harvested.
 *
 * Software using a GDDR over NOC 0 must use the port MRISC FW is loaded on. See
 * @ref TAG_GDDR_MRISC_TRANSLATED_ROW for the same information in translated coordinates.
 */
#define TAG_GDDR_MRISC_NOC2AXI_PORT 72

/**
 * @brief GDDR west IO rail power in watts.
 *
 * Derived from the west IO rail current and the fixed 1.35 V rail supply. The west and east
 * rails are read on alternate refreshes of the shared sample, so the value can be two refresh
 * periods old.
 */
#define TAG_GDDR_WEST_IO_POWER 73

/**
 * @brief GDDR east IO rail power in watts.
 *
 * Derived from the east IO rail current and the fixed 1.35 V rail supply. The west and east
 * rails are read on alternate refreshes of the shared sample, so the value can be two refresh
 * periods old.
 */
#define TAG_GDDR_EAST_IO_POWER 74

/**
 * @brief Kernel-throttler-at-AICLK-floor configuration.
 *
 * Reflects the persisted firmware-table configuration (which may be overridden
 * via the SPI-flash A/B ccfgovr mechanism):
 * - bit 0: feature enabled (1) or disabled (0)
 * - bits [31:16]: stop-NOPs frequency in MHz (0 = FW-controlled default)
 */
#define TAG_KERNEL_THROTTLER 75

/** @brief Number of times kernel NOP throttling has started.
 *
 * Counts the transitions into the throttled (NOP) state since boot, derived
 * from the throttler's transition counter. Monotonically increasing. A throttle episode that
 * has begun but not yet ended is already counted.
 */
#define TAG_NOP_START_COUNT 76

/** @brief Time kernel NOP throttling was active during the last telemetry
 * update window, in milliseconds.
 *
 * Reflects how long NOPs were on over the most recent telemetry update interval, measured as
 * the increase of the accumulated NOP-on time since the previous update. The first sample
 * after boot is clamped to one update interval. The window is the actual time between updates,
 * which can differ from @ref TAG_UPDATE_TELEM_SPEED if the system work queue is delayed, so the
 * value can exceed the nominal interval.
 */
#define TAG_NOP_ON_DURATION 77

/** @brief Firmware capability bitfield.
 *
 * Bits are defined by @ref telemetry_feature_flags_bits_0_t.
 *
 * Current assignments:
 * - bit 0 (`kernel_nops_at_aiclk_fmin`): firmware supports the
 *   kernel-throttler-at-AICLK-floor feature.
 * - bit 1 (`gddr_therm_trip`): firmware supports the GDDR thermal-trip action.
 * - bit 2 (`extended_board_id`): the board uses an extended board ID.
 * - bit 3 (`hdma_host_channel_1`): firmware leaves HDMA channel 1 to the host driver.
 * - bit 4 (`device_events`): firmware supports device event reporting.
 */
#define TAG_FW_CAPABILITIES_0 78

/** @brief Active firmware configuration bitfield.
 *
 * Bits are defined by @ref telemetry_feature_flags_bits_0_t.
 *
 * Current assignments:
 * - bit 0 (`kernel_nops_at_aiclk_fmin`): kernel-throttler-at-AICLK-floor is enabled.
 * - bit 1 (`gddr_therm_trip`): GDDR thermal-trip action is enabled.
 * - bit 2 (`extended_board_id`): the board uses an extended board ID; this is
 *   a board property and is not runtime-enabled.
 * - bit 3 (`hdma_host_channel_1`): HDMA channel 1 is left to the host driver; always
 *   enabled when supported.
 * - bit 4 (`device_events`): device event reporting is enabled, i.e. the event
 *   ring is published. Set from the firmware table at boot, not runtime-enabled.
 *
 * Runtime control:
 * - The host can enable or disable bit 0 with @ref TT_SMC_MSG_CHARACTERISATION
 *   and @ref TT_SUB_MSG_SET_KERNEL_THROTTLER_ENABLED.
 * - The host can enable or disable bit 1 with @ref TT_SMC_MSG_CHARACTERISATION
 *   and @ref TT_SUB_MSG_SET_GDDR_THERM_TRIP_ENABLED.
 */
#define TAG_FW_ACTIVE_CONFIG_0 79

/** @brief JEDEC ID of the SPI flash.
 *
 * The three ID bytes returned by the RDID (9Fh) command, packed as
 * 0x00MMTTCC: MM = manufacturer, TT = memory type, CC = capacity.
 * 0 if the ID could not be read.
 */
#define TAG_FLASH_JEDEC_ID 80

/** @brief Outcome of the boot-time ccfgovr (`bh-mod`) override merge.
 *
 * Each bank is one of 0 (empty: no plausible header), 1 (standby: plausible
 * header, not loaded because the other bank was applied), 2 (rejected: CRC or
 * protobuf decode failed) or 3 (applied).
 * - bits [1:0]: state of bank `ccfgovra`
 * - bits [3:2]: state of bank `ccfgovrb`
 * - bit 4: the applied bank holds a non-empty override body
 *
 * See BH_FWTABLE_CCFGOVR_* in bh_fwtable.h.
 */
#define TAG_CCFGOVR_STATE 81

/** @brief Sequence number of the applied ccfgovr bank.
 *
 * 0 when no bank was applied (see @ref TAG_CCFGOVR_STATE).
 */
#define TAG_CCFGOVR_SEQ 82

/** @brief Upper 32 bits of the extended board ID as flashed. */
#define TAG_BOARD_ID_EXT_HIGH 83

/** @brief Middle 32 bits of the extended board ID as flashed. */
#define TAG_BOARD_ID_EXT_MIDDLE 84

/** @brief Lower 32 bits of the extended board ID as flashed. */
#define TAG_BOARD_ID_EXT_LOW 85

/** @brief CSM address of the device event ring, 0 if not published.
 *
 * See @ref ttfw_device_events.
 */
#define TAG_EVENT_RING_ADDR 86

/**
 * @brief Row of the MRISC FW noc2axi port within each translated GDDR slot.
 *
 * NOC translation places GDDR in 8 slots of 3 rows: slot i is at X = 17 + i / 4,
 * Y = 12 + 3 * (i % 4) to 14 + 3 * (i % 4). Nibble i is the row (0, 1 or 2) of slot i that
 * MRISC FW is loaded on, so that port is at Y = 12 + 3 * (i % 4) + nibble. Slot 0 is in the
 * least significant nibble. A nibble value of 0xF indicates no enabled GDDR in that slot.
 *
 * This is @ref TAG_GDDR_MRISC_NOC2AXI_PORT in translated coordinates, found by looking the
 * ports up in the NOC translation currently programmed. All nibbles are 0xF while
 * @ref TAG_NOC_TRANSLATION is 0.
 */
#define TAG_GDDR_MRISC_TRANSLATED_ROW 87

/**
 * @name Reserved regulator rail power tags
 *
 * Tags 88-94 are reserved for per-rail regulator output power in milliwatts. This firmware
 * does not report them: they are not listed in the tag table and their telemetry slots stay 0.
 * The numbers are kept so they are not reused for anything else.
 * @{
 */

/** @brief Reserved: VCOREM rail power in milliwatts. Not reported. */
#define TAG_VCOREM_POWER 88

/** @brief Reserved: SERDES VDDL rail power in milliwatts. Not reported. */
#define TAG_SERDES_VDDL_POWER 89

/** @brief Reserved: SERDES VDD rail power in milliwatts. Not reported. */
#define TAG_SERDES_VDD_POWER 90

/** @brief Reserved: SERDES VDDH rail power in milliwatts. Not reported. */
#define TAG_SERDES_VDDH_POWER 91

/** @brief Reserved: GDDR VDDR rail power in milliwatts. Not reported. */
#define TAG_GDDR_VDDR_POWER 92

/** @brief Reserved: GDDR east VDDA rail power in milliwatts. Not reported. */
#define TAG_GDDR_VDDA_EAST_POWER 93

/** @brief Reserved: GDDR west VDDA rail power in milliwatts. Not reported. */
#define TAG_GDDR_VDDA_WEST_POWER 94

/** @} */

/** @brief Tensix columns harvested by efuse.
 *
 * Bit positions match @ref TAG_ENABLED_TENSIX_COL.
 */
#define TAG_EFUSE_HARVESTED_TENSIX_COL 95

/** @brief GDDR instances harvested by efuse.
 *
 * Bit positions match @ref TAG_ENABLED_GDDR.
 */
#define TAG_EFUSE_HARVESTED_GDDR 96

/** @brief Ethernet instances harvested by efuse.
 *
 * Bit positions match @ref TAG_ENABLED_ETH.
 */
#define TAG_EFUSE_HARVESTED_ETH 97

/** @brief L2CPU clusters harvested by efuse.
 *
 * Bit positions match @ref TAG_ENABLED_L2CPU. Only the ATE fuse is used; SLT
 * does not harvest L2CPU clusters.
 */
#define TAG_EFUSE_HARVESTED_L2CPU 98

/**
 * @brief GDDR instances whose MRISC is not servicing its mailbox.
 *
 * Bit i is set when GDDR instance i did not take, or did not complete, the most recent MRISC
 * message (PHY wakeup or powerdown). This means its MRISC is held in reset, hung, or crashed;
 * the instance has stopped following power state changes and the chip needs a reset. The bit
 * clears once the instance completes a later message, or a GDDR reset of the instance
 * succeeds.
 *
 * The value only changes when an MRISC message is sent, so an MRISC that dies between power
 * state changes is not reported until the next one.
 */
#define TAG_GDDR_MRISC_UNRESPONSIVE 99

/**
 * @brief Substrate version information.
 *
 * This tag provides details about the substrate version of the substrate used in the ASIC.
 * Stored data relates to the ASCII code for the following versions: 'A0', 'A1', 'A2' or 'A3'.
 * 0 if the fuse does not hold one of those versions.
 */
#define TAG_SUBSTRATE_VERSION 100

/** @} */ /* end of telemetry_tag group */

/* Not a real tag, signifies the last tag in the list.
 * MUST be incremented if new tags are defined.
 */
#define TAG_COUNT 101

/** @brief Default periodic telemetry update interval in milliseconds. */
#define TELEM_UPDATE_INTERVAL_DEFAULT_MS 100

/** @brief Shortest accepted telemetry update interval in milliseconds.
 *
 * The telemetry pass shares the system work queue with the 1 ms DVFS loop, so a short interval
 * eats into the time available for frequency and voltage control. The floor is kept at 1 ms so
 * that characterization runs can sweep the whole range.
 */
#define TELEM_UPDATE_INTERVAL_MIN_MS 1

int init_telemetry(void);
uint32_t ConvertFloatToTelemetry(float value);
float ConvertTelemetryToFloat(int32_t value);
int StartTelemetryTimer(void);

/** @brief Set the periodic telemetry update interval.
 * @param interval_ms 0 restores @ref TELEM_UPDATE_INTERVAL_DEFAULT_MS, otherwise the interval in
 *                    milliseconds, which must be at least
 *                    @ref TELEM_UPDATE_INTERVAL_MIN_MS. There is no upper bound.
 * @retval 0 on success.
 * @retval 1 if @p interval_ms is below the minimum; the interval is left unchanged.
 */
uint8_t TelemetrySetUpdateInterval(uint32_t interval_ms);
void UpdateDmFwVersion(uint32_t bl_version, uint32_t app_version);
void UpdateTelemetryNocTranslation(bool translation_enabled);
/** @brief Record @ref TAG_GDDR_MRISC_TRANSLATED_ROW. */
void UpdateTelemetryGddrMriscTranslatedRow(uint32_t rows);
void UpdateTelemetryBoardPowerLimit(uint32_t power_limit);
void UpdateTelemetryVcorePowerLimit(uint32_t vcore_power_limit);
void UpdateTelemetryThermTripCount(uint16_t therm_trip_count);
void UpdateTelemetryHostAiclkLimit(uint32_t fmax);
void UpdateTelemetryKernelThrottler(bool enabled, uint32_t stop_nops_freq);
/** @brief Record the flash JEDEC ID in @ref TAG_FLASH_JEDEC_ID. */
void UpdateTelemetryFlashJedecId(uint32_t jedec_id);
/** @brief Get the flash JEDEC ID from @ref TAG_FLASH_JEDEC_ID, 0 if it was never read. */
uint32_t GetTelemetryFlashJedecId(void);
/** @brief Update the GDDR thermal-trip active-config bit in @ref TAG_FW_ACTIVE_CONFIG_0. */
void UpdateTelemetryGddrThermTrip(bool enabled);
/** @brief Get the current active firmware feature bits from @ref TAG_FW_ACTIVE_CONFIG_0.
 * @ingroup telemetry_feature_capabilities
 *
 * The returned struct uses the bit layout documented by
 * @ref telemetry_feature_flags_bits_0_t.
 */
telemetry_feature_flags_bits_0_t GetActiveFeatures(void);
/** @brief Publish the CSM address of the device event ring. */
void UpdateTelemetryEventRing(uint32_t ring_addr);
bool GetTelemetryTagValid(uint16_t tag);
uint32_t GetTelemetryTag(uint16_t tag);

#endif
