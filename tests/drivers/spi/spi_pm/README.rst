.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

SPI device power management
###########################

The device and runtime PM cases use the public SPI and device PM APIs.
The ``spi-pm-target`` devicetree alias selects a JEDEC SPI NOR device.
The fixture reads its ID before and after suspend/resume using the same
SPI configuration. It does not erase or write flash. FRDM-MCXW70 and
FRDM-MCXW71 use their on-board NOR and do not require external wiring.

The LPSPI cases additionally check that all four PM actions restore the
controller after simulated register loss, and that PM cannot suspend a
controller during a transfer or while chip select is held. Available
chip-select modes depend on the selected backend and test fixture.
On FRDM-MCXW70 the IRQ case also checks the Deep Sleep policy lock and
verifies that a timed-out transfer does not leave the controller busy.
The DMA scenarios provide DMA request routing in a test-only overlay.
The standalone DMA scenario accesses the NOR directly rather than running
the SPI NOR driver's startup sequence.

The system case on FRDM-MCXW70 verifies the first NOR access after both
Sleep and Deep Sleep. The SPI controller uses system-managed device PM.
The test suspends and resumes the NOR from the test thread because the
SPI NOR callbacks make blocking SPI calls and cannot run in idle context.
