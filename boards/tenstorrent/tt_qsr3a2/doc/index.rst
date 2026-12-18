.. _tt_qsr3a2:

TT QSR3A2 Board
###############

Overview
********

The ``tt_qsr3a2`` board is the zephyr board target for the QSR3.A2 package,
consisting of 2 Keraunos chiplets (the IO chiplets), 3 Quasar chiplets and
6 Mimir chiplets (the memory chiplets) in the Grendel Family.

Hardware
********

The QSR3A2 board consists of:

- 2 Keraunos chiplets, each with an SMC (``tt_keraunos``): K0 (ker00) is the
  primary chiplet, owns PCIe and orchestrates the boot; K1 (ker01) has no PCIe
  bonded out and is booted by K0
- 3 Quasar chiplets (Q0-Q2), each with an SMC (``tt_quasar``), stacked
  Q0 (nearest the Keraunos dies), Q1, Q2 and all rotated 180 degrees
- 6 Mimir chiplets (M0-M5), each with an SMC (``tt_mimir``)

Each SMC is a Grendel SMC and shares the Grendel SMC devicetree
(``tt_grendel_smc.dtsi``), which provides:

- RISC-V cores
- SRAM
- SiFive CLINT interrupt controller
- SiFive PLIC interrupt controller
- Cadence I3C controllers

Supported targets
*****************

.. list-table::
   :header-rows: 1

   * - Board target
     - Chiplet
   * - ``tt_qsr3a2/tt_keraunos/smc``
     - Keraunos K0 (the K1 boot images are built from the same target with
       ``FILE_SUFFIX=k1``, see ``app/mis/sysbuild.cmake``)
   * - ``tt_qsr3a2/tt_mimir/smc``
     - Mimir (all 6 instances)
   * - ``tt_qsr3a2/tt_quasar/smc``
     - Quasar (all 3 instances)

One image serves every instance of a chiplet type. Where the D2D wiring
differs between instances (the Quasars), the devicetree lists the instances
that use a tile (``instances``) and those on which it faces K0
(``upstream-instances``); the instance is read from the CHIP_ID straps.

Interconnects
*************

- **D2D**: K0 BOW[0, 2..4] and K1 BOW[0..3] face Q0. Q0 BOW_SOUTH faces Q1
  BOW_NORTH and Q1 BOW_SOUTH faces Q2 BOW_NORTH. Each Quasar has one Mimir on
  BOW_EAST[2..3] (M0, M1, M2 for Q0, Q1, Q2) and one on BOW_WEST[2..3]
  (M5, M4, M3). Everything reaches K0 through Q0.

- **I3C1 Connection**: I3C1 of every other chiplet is connected to I3C1 of K0,
  which is the I3C controller; the rest are I3C targets.

  The Keraunos devicetree describes the remote chiplets as
  ``tenstorrent,smc-remoteproc`` devices on ``i3c1``, identified by their I3C
  PID. The PIDs follow ttsim's ``grendel_topology.py`` and are not confirmed
  for silicon:

  .. list-table::
     :header-rows: 1

     * - Chiplet
       - Node
       - PID
     * - M0-M5
       - ``remoteproc_m0`` - ``remoteproc_m5``
       - ``0a7c0013f000`` - ``0a7c0013f005``
     * - Q0-Q2
       - ``remoteproc_q0`` - ``remoteproc_q2``
       - ``0a7c0013f006`` - ``0a7c0013f008``
     * - K1
       - ``remoteproc_k1``
       - ``0a7c0013f009``

Console
*******

Each SMC uses a virtual UART (``tenstorrent,vuart``) as its console and shell
UART. The descriptor address is published in ``SCRATCH_2`` so that host tools
such as ``keraunos_vuart_console`` can locate it.

System Clock
************

The CLINT timebase is 1MHz, yielding a rate of 1,000,000 ticks per second.
