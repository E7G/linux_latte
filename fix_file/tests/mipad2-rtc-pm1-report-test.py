#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Synthetic controls; raw hardware trace IDs and logs are not shipped."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location("report", Path(__file__).with_name("mipad2-rtc-pm1-report.py"))
REPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(REPORT)
RID = "b" * 32
BOOT = "11111111-1111-4111-8111-111111111111"
REL = "7.2.15-mipad2-integrated-r34"

def create_case(path, *, status="0x401", enable="0x520", found=1, delta=0,
                s0i3=10_411_200, pm_irq=9, clock=1001, alarm=1000):
    def save(name, value):
        (path / name).write_text(value)
    lines = [
        ("tracing_mark_write", f"mipad2-pmc:{RID}:begin"),
        ("rtc_timer_enqueue", "RTC timer:(1111) expires:1000000000000 period:0"),
        ("rtc_set_alarm", "UTC (1000) (0)"),
        ("suspend_resume", "machine_suspend[1] begin"),
        ("suspend_resume", "machine_suspend[1] end"),
        ("pm1_read", "(acpi_any_fixed_event_status_set+0x1/0x30 <- acpi_hw_register_read)"
         f" reg_id=2 word={enable} ret=0"),
        ("pm1_read", "(acpi_any_fixed_event_status_set+0x2/0x30 <- acpi_hw_register_read)"
         f" reg_id=1 word={status} ret=0"),
        ("fixed_any", "(acpi_s2idle_wake+0x70/0x270 <- acpi_any_fixed_event_status_set)"
         f" found={found}"),
        ("suspend_resume", "dpm_resume_noirq[16] begin"),
        ("suspend_resume", "dpm_resume_noirq[16] end"),
        ("irq_handler_entry", "irq=8 name=rtc0"),
        ("irq_handler_entry", "irq=9 name=acpi"),
        ("pm1_read", "(acpi_ev_fixed_event_detect+0x1/0x30 <- acpi_hw_register_read)"
         " reg_id=1 word=0x401 ret=0"),
        ("rtc_disable", "(rtc_wake_off+0x15/0x20 <- acpi_disable_event) id=4 ret=0"),
        ("pm1_read", "(acpi_ev_fixed_event_detect+0x2/0x30 <- acpi_hw_register_read)"
         " reg_id=2 word=0x120 ret=0"),
        ("rtc_timer_fired", "RTC timer:(1111) expires:1000000000000 period:0"),
        ("tracing_mark_write", f"mipad2-pmc:{RID}:end"),
    ]
    save("trace.log", "".join(f"systemd-sleep-55 [002] ..... {n}.001: {event}: {data}\n"
                             for n, (event, data) in enumerate(lines, 1)))
    save("trace-stats.log", "overrun: 0\ncommit overrun: 0\ndropped events: 0\n" * 4)
    save("pm1-profile.txt", "pm1_read         4        0\nfixed_any        1        0\nrtc_disable      1        0\n")
    save("run.log", f"BEGIN mode=rtc release={REL} boot={BOOT}\n"
         f"INFO PMC trace capture: {RID}\n"
         "INFO suspending for 12s with RTC wake\n"
         f"INFO RTC clock at resume: {clock}; armed RTC epoch: {alarm}\n"
         f"INFO wake IRQ: {pm_irq}; RTC fixed-event count: 0 -> {delta}\n"
         f"INFO S0I3 delta:  {s0i3}us (before 0us, after {s0i3}us)\n"
         "INFO virtual PME child IRQ snapshot: 131:CPU0:0 -> 131:CPU0:0\n")
    save("postflight.txt", f"{REL}\n{BOOT}\n")
    save("kernel.log", "")
    save("result.txt", f"RESULT_EXIT={int(not (s0i3 >= 8_400_000 and delta == 1))}\n")

class ReportTests(unittest.TestCase):
    def fixture(self, mutate=None, **kwargs):
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch)
            create_case(path, **kwargs)
            if mutate:
                file, f = mutate
                p = path / file
                prev = p.read_text()
                now = f(prev)
                self.assertNotEqual(prev, now)
                p.write_text(now)
            return REPORT.extract(path)

    def test_zero_dispatch_can_still_attribute_rtc(self):
        result = self.fixture()
        self.assertTrue(result["pm1_RTC_wake_attributed"])
        self.assertEqual(result["rtc_dispatch_counter_delta"], 0)
        self.assertTrue(result["s0i3_threshold_met"])
        self.assertFalse(result["original_strict_gate_pass"])

    def test_rtc_does_not_prove_s0i3(self):
        result = self.fixture(delta=1, s0i3=0)
        self.assertTrue(result["pm1_RTC_wake_attributed"])
        self.assertFalse(result["s0i3_threshold_met"])
        self.assertFalse(result["original_strict_gate_pass"])

    def test_reject_as_rtc_only_when_mixed_or_no_wake(self):
        for fields in (dict(status="0x501"), dict(status="0x001", found=0),
                       dict(pm_irq=8), dict(clock=999)):
            with self.subTest(fields=fields):
                self.assertFalse(self.fixture(**fields)["pm1_RTC_wake_attributed"])

    def test_inconsistent_decision_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "inconsistent"):
            self.fixture(found=0)

    def test_conflicting_wake_or_pme_delta_defeats_attribution(self):
        for mutation in (("kernel.log", lambda s: s + "ACPI: PM: ACPI custom handler wakeup\n"),
                         ("run.log", lambda s: s.replace("-> 131:CPU0:0", "-> 131:CPU0:1"))):
            with self.subTest(mutation=mutation[0]):
                self.assertFalse(self.fixture(mutation)["pm1_RTC_wake_attributed"])

    def test_missed_probe_and_ring_loss_are_rejected(self):
        for filename, f in (
                ("pm1-profile.txt", lambda s: s.replace("4        0", "4        1", 1)),
                ("trace-stats.log", lambda s: s.replace("dropped events: 0", "dropped events: 1", 1))):
            with self.subTest(filename=filename), self.assertRaisesRegex(ValueError, "loss|missed"):
                self.fixture((filename, f))

    def test_mismatched_boot_or_alarm_rejected(self):
        with self.assertRaisesRegex(ValueError, "same-boot"):
            self.fixture(("postflight.txt", lambda s: s.replace("11111111-", "21111111-", 1)))
        with self.assertRaisesRegex(ValueError, "different armed"):
            self.fixture(alarm=998)
        with self.assertRaisesRegex(ValueError, "callback"):
            self.fixture(("trace.log", lambda s: s.replace("rtc_timer_fired: RTC timer:(1111)",
                                                         "rtc_timer_fired: RTC timer:(2222)")))

if __name__ == "__main__":
    unittest.main()
