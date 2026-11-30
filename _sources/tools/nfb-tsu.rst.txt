.. _nfb_tsu:

nfb-tsu
-------

Tool for synchronizing timestamping unit with system time or with an external PPS signal.

Timestamping unit is typically included in NDK-based firmware.
This tool can control and synchronize the TSU with system time or with a PPS (pulse per second) signal connected to the card.
It runs on background, periodically measures the TSU time error and adjusts increment register in the TSU.

If the TSU is not controlled, it doesn't produces valid timestamps and the timestamp value in received packets will be typically null.

Synchronization modes
~~~~~~~~~~~~~~~~~~~~~

The mode is selected by the **-m** argument:

``auto`` (default)
   The TSU follows the PPS signal when the firmware has a PPS input and the PPS edges are aligned to system time seconds (within 10 ms).
   Otherwise, or when the PPS signal is lost, the TSU follows system time.

``system``
   The TSU follows system time, typically synchronized by NTP or PTP.

``pps``
   The TSU follows the PPS signal only. Whole seconds of the TSU time are taken from system time.
   When the PPS signal is lost, the TSU keeps running at the last measured frequency (holdover).

``pps-free``
   Like ``pps``, but for a PPS signal that is not aligned to UTC, e.g. a free-running generator.
   The TSU time is set from system time at start and then follows only the PPS rate and phase; whole seconds are not checked.

In the PPS modes, the TSU latches its time at every PPS edge.
The tool reads the latched value once per second shortly after the expected edge, measures the TSU clock frequency between the edges
and adjusts the increment so that the TSU second starts at the PPS edge. Phase errors larger than 10 us are corrected by a step of the TSU time.
Delay of the PPS input (e.g. cable delay) can be compensated by the **-o** argument in nanoseconds.

For debugging use the **-D** argument.
