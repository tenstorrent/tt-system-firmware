.. _ttfw_device_events:

Device Events
=============

This page describes how firmware tells the host kernel module (KMD) that something
happened on the device, such as an uncorrectable error. Firmware appends a record to an
event ring in CSM, then sends a doorbell interrupt.

The implementation lives in ``lib/tenstorrent/bh_arc/device_events.c``.

Doorbell
--------

After it publishes an event, firmware sends PCIe MSI vector 0 on the host-facing PCIe
tile, the same interrupt that ``tt_pcie_log`` uses for log batches. The MSI carries no
payload. It only means "look for something new": one MSI may cover zero, one or many
events, and the host must tolerate finding nothing.

Discovery and compatibility
---------------------------

Firmware reports device events through telemetry feature bits, both bit 4
(``device_events``):

* ``TAG_FW_CAPABILITIES_0`` (78): this firmware supports device events. Recovery firmware
  does not.
* ``TAG_FW_ACTIVE_CONFIG_0`` (79): device events are enabled, which they are when the
  firmware table sets ``feature_enable.device_events_en``. Firmware publishes the event
  ring exactly when this bit is set.

The host finds the ring in three steps, and uses it only if all of them succeed:

#. The ``device_events`` bit of ``TAG_FW_ACTIVE_CONFIG_0`` is set. Firmware released
   before device events either has no such tag or has the bit reserved as 0.
#. ``TAG_EVENT_RING_ADDR`` (86) gives the ring's CSM address.
#. The ring header has magic ``TEVR`` and a ``version`` the host supports, with sane
   ``entry_size`` and ``num_entries``.

.. list-table::
   :header-rows: 1
   :widths: 25 25 50

   * - Firmware
     - KMD
     - Result
   * - Without device events
     - Without device events
     - No events.
   * - With device events
     - Without device events
     - Not used. Firmware publishes the ring and sends the doorbell, but nothing reads the
       ring. Firmware never waits for the host.
   * - Without device events
     - With device events
     - Not used. The ``device_events`` bit is clear, so the KMD does not attach and
       reports ``FW_ATTACHED`` clear.
   * - With device events
     - With device events
     - Active.

The header ``version`` covers the ring's layout: any change that an existing host could
misread, to the header or the record, must bump it, and a host that does not know the new
version leaves the ring alone. New event types and source kinds do not need a new
version, because the KMD passes ``type`` and ``source`` through without interpreting them.

Event ring
----------

Telemetry tag ``TAG_EVENT_RING_ADDR`` (86) holds the CSM address of the ring: a 32-byte
header followed by ``num_entries`` records. Firmware publishes the ring exactly when the
``device_events`` bit of ``TAG_FW_ACTIVE_CONFIG_0`` is set, so the host checks that bit
before using the address. See `Discovery and compatibility`_.

.. list-table:: Header
   :header-rows: 1
   :widths: 20 15 65

   * - Field
     - Type
     - Meaning
   * - ``magic``
     - ``uint32_t``
     - ``0x54455652`` ("TEVR")
   * - ``version``
     - ``uint32_t``
     - 1
   * - ``entry_size``
     - ``uint32_t``
     - 32
   * - ``num_entries``
     - ``uint32_t``
     - 64 (a power of 2)
   * - ``wptr``
     - ``uint32_t``
     - Sequence number the next record will get. Written by firmware; 0 at boot.
   * - ``rptr``
     - ``uint32_t``
     - Sequence number of the next record the host will read. Written by the host.
   * - ``overflow``
     - ``uint32_t``
     - Records dropped because the ring was full. Written by firmware; wraps at 2^32.
   * - ``reserved``
     - ``uint32_t``
     - 0

.. list-table:: Record
   :header-rows: 1
   :widths: 20 15 65

   * - Field
     - Type
     - Meaning
   * - ``seq``
     - ``uint32_t``
     - Sequence number of this record
   * - ``type``
     - ``uint16_t``
     - What happened. See `Event types`_.
   * - ``source``
     - ``uint16_t``
     - Who raised it. See `Event sources`_.
   * - ``cause``
     - ``uint32_t``
     - Type-specific subcode
   * - ``data[3]``
     - ``uint32_t``
     - Type-specific data
   * - ``timestamp``
     - ``uint64_t``
     - ARC reference clock since boot: 50 MHz, so one tick is 20 ns

Event types
^^^^^^^^^^^

The type range says who assigns the number, so that producers cannot collide. The KMD
passes firmware types through without interpreting them, and ARC forwards the types that
tiles raise unchanged, so a new tile event type never needs a firmware release.

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Range
     - Assigned by
   * - ``0x0000``-``0x0FFF``
     - ARC firmware, for its own events. Defined in ``device_events.h``.
   * - ``0x1000``-``0x1FFF``
     - tt-metal, for events raised by its firmware or kernels on any core (Tensix, ERISC,
       DRISC). Defined by tt-metal.
   * - ``0x2000``-``0x7FFF``
     - Spare, reserved for future producers. Do not assign.
   * - ``0x8000``-``0xFFFF``
     - The KMD

ARC types: ``0x0000`` is TEST. ``0x0001`` (EVENTS_SUPPRESSED, with data[0] the
suppressed type and data[1] the count) is reserved for future rate limiting.

Event sources
^^^^^^^^^^^^^

The source says who raised the event, separately from the type. Bits 15:12 are the kind
of sender and bits 11:0 identify the sender within that kind. Kind 0 means no particular
source, so a record whose producer did not fill in the source cannot be read as a tile at
(0, 0). An event that ARC raises about a GDDR controller has an ARC type and a GDDR
source.

.. list-table::
   :header-rows: 1
   :widths: 15 20 65

   * - Kind
     - Sender
     - Bits 11:0
   * - 0
     - None
     - 0
   * - 1
     - Tile (Tensix, ERISC, DRISC)
     - Translated NOC coordinates, packed as in ``NOC_NODE_ID``: ``x | y << 6``
   * - 2
     - ARC, for events about ARC or the chip as a whole
     - 0
   * - 3
     - GDDR controller
     - GDDR instance, 0-7
   * - 4-15
     - Reserved
     -

This is a producer/consumer ring. ``wptr`` and ``rptr`` are free-running, and record
``s`` is stored in entry ``s % num_entries``. Records ``[rptr, wptr)`` are unread.

Firmware appends a record by writing every field including ``seq``, then, after a
barrier, ``wptr = s + 1``. Firmware never waits for the host: if ``wptr - rptr`` is
already ``num_entries``, the ring is full and firmware drops the new record and
increments ``overflow`` instead. An ``rptr`` that is not within ``num_entries`` of
``wptr`` is treated the same way. Firmware code appends with ``event_ring_append()``,
or ``event_ring_append_no_doorbell()`` followed by one ``event_doorbell()`` for a batch.
All three may be called from any context.

The host reads entries ``[rptr, wptr)``, then writes ``rptr = wptr`` to release them.
Because firmware never writes an entry before the host has released it, the host's
reads cannot be torn. An increase in ``overflow`` tells the host how many records were
dropped. A chip reset clears CSM, so the ring always starts empty.

Tile events
-----------

Tile events are forwarded only when NOC translation is active. Without it, the ring is
still published but only ARC raises events.

A tile raises an event by writing a record into its own L1 and announcing it through the
PMM mailbox at ``(8,0):0x80400000`` with one 32-bit message:

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Bits
     - Meaning
   * - 31:26 ``x``, 25:20 ``y``
     - The tile's untranslated NOC 0 coordinates
   * - 12
     - ``flag0``: a record is pending
   * - 11:0
     - Record L1 address ``>> 9`` (512-byte aligned)

PMM files the message in the 17x12 slot those coordinates name, dropping any off-grid, and
keeps only the latest per tile, so a burst from many tiles loses nothing. When ``flag0``'s
count crosses 1 it raises PMM's urgent interrupt. ARC scans the column bitmaps for flagged
tiles. For each tile that is present (not harvested), it reads the record from L1 at the
tile's translated coordinates, which it reports as the ``source``. It appends the record
to the ring only if it has magic ``TEVT`` and a type up to ``0x7FFF``. ARC then clears the
tile's flag (by filing a PMM message on its behalf with ``flag0`` clear) and, for an
appended record, acknowledges by zeroing its magic in L1. A tile waits for that
acknowledgment before announcing its next record. A record that is not appended is
dropped and not acknowledged. Tensix, Ethernet and GDDR tiles can all announce this way.

Test message
------------

The host path can be tested without a real error source through the event record test
submessage. It accepts only the test type and returns ``EINVAL`` (22) for anything else,
without changing state.

Test submessages share one message, ``TT_SMC_MSG_TEST_CMD`` (``0x91``, ``struct
test_cmd_rqst``), laid out like the characterization message: byte 0 is the command
code, byte 1 the submessage ID (``enum test_submsg_ids``), bytes 2-3 padding, and words 1
onward the submessage payload. Response word 1 onward depends on the submessage. A
submessage ID this firmware does not implement returns ``ENOTSUP``, so the host can tell
a missing test from one it called incorrectly.

Event record, submessage ``TT_SUB_MSG_TEST_EVENT_RECORD`` (``0x1``), ``struct
test_event_record_submsg``:

* The request carries ``type`` (word 1, bits 15:0), ``source`` (word 1, bits 31:16),
  ``repeat`` (word 2), ``cause`` (word 3) and ``data[3]`` (words 4 to 6).
* ``repeat`` must be 0 to 1024. That many records are appended, followed by one doorbell.
  With 0, only the doorbell is sent, so the host can test an MSI that brings nothing new.
* Record ``i`` (0 to ``repeat - 1``) has ``data[2]`` set to the requested ``data[2] + i``,
  so a single record round-trips every field and a batch shows order and loss.
* Records that do not fit are dropped and counted in ``overflow``, so a ``repeat`` above
  ``num_entries`` keeps the first ``num_entries`` records of the batch when nobody reads
  in between.
* Response word 1 is ``wptr`` after the append.
