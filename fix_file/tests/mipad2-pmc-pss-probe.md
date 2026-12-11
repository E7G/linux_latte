# Mi Pad 2 7.2: separate the PMC PSS read from tracing

This is a lab-only source candidate, not a power-management workaround.
The read-only status register is already used by the PMC driver. No register
writes, policy defaults or 6.14 paths are changed. The extra access is default-off
and can only run on the exact Xiaomi Mipad2 DMI identity with a Cherry Trail PMC
and a kernel with suspend and debugfs support.

[Same-boot R34 evidence](https://github.com/E7G/linux_latte/pull/113#issuecomment-7346878055)
found two zero-S0i3 cycles with the sole PMC trace event off and none with it on;
the sample is too small to infer that tracing fixes the platform. Airmont
package C6 was observed during both zero-platform cycles.

The exact signed candidate can separate three conditions, interleaved in the
same boot: baseline (parameter N, no event), just the extra PSS
MMIO access (parameter Y, no event), and the original single trace event
(parameter N, only that event). Only one PSS read occurs even if both controls
are enabled. Use the same RTC alarm interval, USB SDP link and brightness. Leave
the trace and parameter inactive between runs, require the same boot and
corroborated RTC, and record PMC residency and the hardware PMU counters
separately. If both controls fail to reproduce a mixed result, keep the
experiment unmerged. A read can affect timing; a difference does not identify
a peripheral or prove that the status register changes platform state.

The root-only parameter is exposed under the built-in pmc_atom driver as
mipad2_pss_read_probe when supported by the candidate config. Do not enable it
in an image default or change the tablet's persistent boot entry.
