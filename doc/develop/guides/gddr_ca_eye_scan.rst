.. _gddr_ca_eye_scan:

Destructive GDDR CA eye scan
############################

``TT_SMC_MSG_GDDR_CA_EYE_SCAN`` lets the host start the MRISC CA (command/address) eye scan
through the SMC message queue instead of writing the MRISC message register over PCIe.

.. warning::

   The scan is **destructive**. It overwrites DRAM and re-initializes the GDDR controller and
   PHY after every failing point. Run it only on an idle card and reset the card afterwards.
   START marks the instance as BIST-failed until the next reset or BIST.

What it measures
****************

Only the CA interface. For one channel, all CA pins move together in phase away from the
trained codes while the DRAM VREFC (MR10) is stepped row by row; each point is checked with the
memtest core. Per row and side the MRISC records the outermost all-pass offset, the pass counts
in the partial band and the first failing point. WCK and DQ read/write eyes are not covered.

Enabling
********

* Build with ``CONFIG_TT_BH_ARC_GDDR_CA_EYE_SCAN=y`` (default ``n``, never for release images).
  The message is not registered in recovery images.
* Load the ``bh_gddr_init_ca_eye`` MRISC variant. Production MRISC FW has no room for the scan
  and drops the message; POLL then returns ``-ENOTSUP``.
* START must carry ``GDDR_CA_EYE_SCAN_CONFIRM``.

Flow
****

1. START (``op = 0``): the SMC writes the scan arguments and ``MSG_TYPE_CA_EYE_SCAN`` to the
   MRISC and returns at once.
2. POLL (``op = 1``) until ``data[1] == 0``; ``data[2]`` is the MRISC ``ca_eye_status_e``.
3. Read ``ca_eye_scan_t`` (bh-mrisc ``ca_eye_scan.h``, 1144 bytes) from MRISC L1 at ``0x6100``
   and decode it as t6py ``ca_eye_scan.py`` does.

Interaction with GDDR telemetry polling
***************************************

The SMC reads the GDDR telemetry table from MRISC L1 (``0x8000``) every telemetry tick,
guarded only by ``dram_mask``. The scan runs inside the MRISC message handler, so the MRISC
main loop does not refresh the table for the whole scan (minutes). Consequences:

* The table is not torn: it lives outside the message and result areas (``0x6000-0x6578``)
  and stays readable because the MRISC tile is clocked. SMC reads keep succeeding.
* The values are **stale**, including DRAM temperature. Thermal protection driven by GDDR
  temperature does not see changes during the scan, another reason to run it only on an idle,
  cool card.
* The table version check still passes, so nothing flags the staleness. Treat the card as
  out of service from START until the reset that follows the scan.

Open questions
**************

* Should the MRISC keep calling ``fill_telemetry_table()`` between points, so telemetry stays
  live during the scan?
* Should the SMC refuse START while the workload-active state is set? No such state is checked
  today; the gating is Kconfig, the confirmation word and the operator quiescing the card.
