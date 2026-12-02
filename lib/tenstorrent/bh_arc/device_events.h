/*
 * Copyright (c) 2026 Tenstorrent AI ULC
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef DEVICE_EVENTS_H
#define DEVICE_EVENTS_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @defgroup device_events Device Events
 * @brief Asynchronous device-to-host event notification.
 *
 * A ring of event records lives in CSM and is published through telemetry
 * (@ref TAG_EVENT_RING_ADDR). ARC firmware appends records; the host reads them and
 * writes back its read pointer, the only field it writes. After appending, firmware
 * sends the host doorbell MSI, which carries no payload; the host reads the ring to
 * find out what is new.
 *
 * See @ref ttfw_device_events for the host-side protocol.
 * @{
 */

/** @brief Identifies the event ring ("TEVR") */
#define EVENT_RING_MAGIC       0x54455652
#define EVENT_RING_VERSION     1
#define EVENT_RING_NUM_ENTRIES 64

/**
 * @name Event type ranges
 *
 * The type says what happened. Ranges are split by who assigns the numbers, so producers
 * cannot collide:
 *
 * - 0x0000-0x0FFF: ARC firmware's own events, defined in this header.
 * - 0x1000-0x1FFF: events raised by tt-metal firmware or kernels on any core (Tensix,
 *   ERISC, DRISC). tt-metal assigns these; ARC forwards them unchanged.
 * - 0x2000-0x7FFF: spare, reserved for future producers.
 * - 0x8000-0xFFFF: the host driver (KMD).
 * @{
 */
#define EVENT_TYPE_ARC_MIN   0x0000
#define EVENT_TYPE_ARC_MAX   0x0FFF
#define EVENT_TYPE_METAL_MIN 0x1000
#define EVENT_TYPE_METAL_MAX 0x1FFF
/** @brief Highest firmware event type; 0x8000 and up belong to the host driver. */
#define EVENT_TYPE_FW_MAX    0x7FFF
/** @} */

/** @brief Event type reserved for test messages */
#define EVENT_TYPE_TEST 0x0000

/**
 * @brief Reserved for rate limiting (not implemented).
 *
 * data[0] is the suppressed type and data[1] the number of records suppressed.
 */
#define EVENT_TYPE_EVENTS_SUPPRESSED 0x0001

/**
 * @name Event sources
 *
 * The source says who raised the event, separately from the type. Bits 15:12 are the kind
 * of sender and bits 11:0 identify the sender within that kind. Kind 0 means no particular
 * source, so a record whose producer did not fill in the source cannot be read as a tile at
 * (0, 0). Kinds 4-15 are reserved.
 * @{
 */
#define EVENT_SOURCE_KIND_SHIFT 12
#define EVENT_SOURCE_ID_MASK    0x0FFF

/** @brief No particular source; the ID is 0. */
#define EVENT_SOURCE_KIND_NONE 0x0
/** @brief A tile (Tensix, ERISC, DRISC); the ID is its translated NOC coordinates, packed as in
 * NOC_NODE_ID.
 */
#define EVENT_SOURCE_KIND_TILE 0x1
/** @brief ARC, for events about ARC or the chip as a whole; the ID is 0. */
#define EVENT_SOURCE_KIND_ARC  0x2
/** @brief A GDDR controller, as observed by ARC; the ID is the GDDR instance (0-7). */
#define EVENT_SOURCE_KIND_GDDR 0x3

/** @brief Build a source from a kind and an ID within it. */
#define EVENT_SOURCE(kind, id)                                                                     \
	((uint16_t)(((kind) << EVENT_SOURCE_KIND_SHIFT) | ((id) & EVENT_SOURCE_ID_MASK)))
/** @brief The kind of sender in @p source, one of EVENT_SOURCE_KIND_* */
#define EVENT_SOURCE_KIND_OF(source) ((source) >> EVENT_SOURCE_KIND_SHIFT)

/** @brief No particular source. */
#define EVENT_SOURCE_NONE       EVENT_SOURCE(EVENT_SOURCE_KIND_NONE, 0)
/** @brief A tile, by its translated NOC coordinates. */
#define EVENT_SOURCE_TILE(x, y) EVENT_SOURCE(EVENT_SOURCE_KIND_TILE, (x) | ((y) << 6))
/** @brief ARC, or the chip as a whole. */
#define EVENT_SOURCE_ARC        EVENT_SOURCE(EVENT_SOURCE_KIND_ARC, 0)
/** @brief GDDR controller @p inst, as observed by ARC. */
#define EVENT_SOURCE_GDDR(inst) EVENT_SOURCE(EVENT_SOURCE_KIND_GDDR, (inst))
/** @} */

/** @brief Most records one @ref TT_SUB_MSG_TEST_EVENT_RECORD test message may append */
#define EVENT_RING_TEST_MAX_REPEAT 1024

/** @brief One record in the event ring */
struct event_ring_entry {
	uint32_t seq;       /**< Firmware sequence number of this record */
	uint16_t type;      /**< Event type */
	uint16_t source;    /**< Who raised it: see @ref EVENT_SOURCE */
	uint32_t cause;     /**< Type-specific subcode */
	uint32_t data[3];   /**< Type-specific data */
	uint64_t timestamp; /**< ARC reference clock (50 MHz, 20 ns ticks) since boot */
};

/**
 * @brief Event ring, at the CSM address in @ref TAG_EVENT_RING_ADDR
 *
 * A producer/consumer ring. Firmware appends at @c wptr and the host reads from @c rptr;
 * both are free-running and record @c s lives in entries[s % num_entries]. When the ring is
 * full, firmware drops the new record and counts it in @c overflow rather than wait.
 */
struct event_ring {
	uint32_t magic;       /**< @ref EVENT_RING_MAGIC */
	uint32_t version;     /**< @ref EVENT_RING_VERSION */
	uint32_t entry_size;  /**< sizeof(struct event_ring_entry) */
	uint32_t num_entries; /**< @ref EVENT_RING_NUM_ENTRIES, a power of 2 */
	/** Sequence number the next record will get. Written by firmware; 0 at boot. */
	uint32_t wptr;
	/** Sequence number of the next record the host will read. Written by the host. */
	volatile uint32_t rptr;
	/** Records dropped because the ring was full. Written by firmware; wraps. */
	uint32_t overflow;
	uint32_t reserved; /**< Pads the header to 32 bytes */
	struct event_ring_entry entries[EVENT_RING_NUM_ENTRIES];
};

/**
 * @brief Append a record to the event ring, then send the doorbell MSI.
 *
 * If the ring is full the record is dropped and counted in @c overflow; the doorbell is
 * sent either way. Safe to call from any context, including ISRs.
 *
 * @retval 0 on success, including a dropped record.
 * @retval -EINVAL if @p type is not a firmware type.
 * @retval -ENODEV if device events are disabled; see @ref DeviceEventsEnabled.
 */
int event_ring_append(uint16_t type, uint16_t source, uint32_t cause, const uint32_t data[3]);

/**
 * @brief Append a record to the event ring without sending the doorbell MSI.
 *
 * Lets a batch of records share one MSI: call @ref event_doorbell after the last.
 * Safe to call from any context, including ISRs.
 *
 * @retval 0 on success.
 * @retval -EINVAL if @p type is not a firmware type.
 * @retval -ENODEV if device events are disabled; see @ref DeviceEventsEnabled.
 */
int event_ring_append_no_doorbell(uint16_t type, uint16_t source, uint32_t cause,
				  const uint32_t data[3]);

/** @brief Send the doorbell MSI. Safe to call from any context, including ISRs. */
void event_doorbell(void);

/**
 * @brief Whether device events are enabled by the firmware table
 * (feature_enable.device_events_en).
 *
 * Firmware publishes the event ring exactly when this is true, and reports it as the
 * device_events bit of TAG_FW_ACTIVE_CONFIG_0. Tile events are forwarded only while NOC
 * translation is active as well.
 */
bool DeviceEventsEnabled(void);

/** @} */

#endif
