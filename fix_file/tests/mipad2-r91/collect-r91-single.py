#!/usr/bin/env python3
"""Open only advertised Airmont C-state PMUs; never read/write raw MSRs."""
from importlib.util import module_from_spec, spec_from_file_location
import ctypes as ct
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import struct
import time
import uuid
from sleep_witness import Witness

U32, U64 = ct.c_uint32, ct.c_uint64
class PerfAttr(ct.Structure):
    _fields_ = [
        ("type", U32), ("size", U32), ("config", U64),
        ("sample_period", U64), ("sample_type", U64), ("read_format", U64),
        ("flags", U64), ("wakeup_events", U32), ("bp_type", U32), ("config1", U64),
    ]

def read_text(path):
    return Path(path).read_text().strip()

def cpu_list(text):
    out = []
    for part in text.split(","):
        lo, _, hi = part.partition("-")
        out.extend(range(int(lo), int(hi or lo) + 1))
    return out

def active_map():
    online = cpu_list(read_text("/sys/devices/system/cpu/online"))
    if online != list(range(4)):
        raise RuntimeError(f"unexpected online CPUs: {online}")
    bases = Path("/sys/bus/event_source/devices")
    package = bases / "cstate_pkg"
    pmus = [
        (bases / "cstate_core", ("c1-residency", "c6-residency"), online),
        (package, ("c6-residency",), cpu_list(read_text(package / "cpumask"))),
    ]
    rows = []
    for pmu, events, cpus in pmus:
        if read_text(pmu / "format/event") != "config:0-63":
            raise RuntimeError(f"unexpected config field layout: {pmu}")
        type_id = int(read_text(pmu / "type"))
        for event in events:
            m = re.fullmatch(r"event=(0x[0-9a-f]+)", read_text(pmu / "events" / event))
            if m is None:
                raise RuntimeError(f"cannot decode {event} from {pmu}")
            for cpu in cpus:
                rows.append((pmu.name, event, cpu, type_id, int(m[1], 16)))
    return rows

def open_events():
    if platform.machine() != "x86_64" or ct.sizeof(PerfAttr) != 64:
        raise RuntimeError("probe currently understands the x86-64 64-byte perf ABI only")
    identity = read_text("/proc/cpuinfo")
    if not all(re.search(r"(?m)^" + label + r"\s*:\s*" + value + "$", identity)
               for label, value in (("vendor_id", "GenuineIntel"), ("cpu family", "6"), ("model", "76"))):
        raise RuntimeError("not a family 6/model 76 Airmont processor")
    libc = ct.CDLL(None, use_errno=True)
    libc.syscall.restype = ct.c_long
    fds = {}
    try:
        for unit, event, cpu, type_id, code in active_map():
            attr = PerfAttr(type=type_id, size=ct.sizeof(PerfAttr), config=code, read_format=3)
            # x86-64 perf_event_open; system-wide on one CPU, unsigned PERF_FLAG_FD_CLOEXEC.
            fd = libc.syscall(ct.c_long(298), ct.byref(attr), ct.c_int(-1), ct.c_int(cpu),
                              ct.c_int(-1), ct.c_ulong(8))
            if fd < 0:
                n = ct.get_errno()
                raise OSError(n, f"{unit}/{event}/{cpu}: {os.strerror(n)}")
            fds[(unit, event, cpu)] = fd
        return fds
    except BaseException:
        for fd in fds.values():
            os.close(fd)
        raise

def snapshot(fds):
    return {key: struct.unpack("=QQQ", os.read(fd, 24)) for key, fd in fds.items()}

def delta(first, last):
    report = []
    for key, new in last.items():
        raw, enabled, running = [a - b for a, b in zip(new, first[key])]
        if raw < 0 or running <= 0 or enabled < running:
            raise RuntimeError(f"invalid residency or perf accounting: {key}")
        report.append(dict(pmu=key[0], event=key[1], cpu=key[2], raw_delta=raw,
                           enabled_ns=enabled, running_ns=running, perf_running_full=running == enabled))
    return report




PM_STAGES = "power/suspend_resume"
PMC_ENTRY = "pmc_atom/pmc_atom_s2idle"
PMC_POST = "pmc_atom/pmc_atom_s2idle_resume"

def selected(arm):
    if arm != "post":
        raise ValueError("the first R91 trial allows resume-only instrumentation")
    return (PM_STAGES, PMC_POST)

def verify_instance(trace, arm, on):
    live = set()
    for event in (PM_STAGES, PMC_POST, PMC_ENTRY):
        if read_text(trace / "events" / event / "enable") == "1":
            live.add(event)
    if live != set(selected(arm)) or read_text(trace / "tracing_on") != str(int(on)):
        raise RuntimeError(f"unexpected trace state: {live!r}")
    if read_text(trace/"current_tracer") != "nop" or read_text(trace/"set_event_pid") not in ("", "no pid"):
        raise RuntimeError("unrelated function/PID tracing")

def read_capture(directory, out_path, arm):
    raw = (directory / "trace").read_text()
    out_path.write_text(raw)
    stats = "\n".join(x.read_text() for x in (directory / "per_cpu").glob("cpu*/stats"))
    counts = [int(x) for x in re.findall(r"^(?:overrun|commit overrun|dropped events):\s+(\d+)$", stats, re.M)]
    if len(counts) != 12 or any(counts):
        raise RuntimeError(f"trace loss: {counts}")
    spec=spec_from_file_location("r91_trace",Path(__file__).with_name("parse-r91-snapshot.py"))
    parser=module_from_spec(spec)
    spec.loader.exec_module(parser)
    return parser.parse(raw, entry_armed=False)

def checkpoint(durable,case,row=None,raw=None,trace=None,*,boot=None,kernel=None):
    with Witness(durable) as w:
        if row is None:
            w.request(case,boot_id=boot,release=TRIAL_RELEASE,kernel_sha256=kernel,arm="post")
        else:
            payload=json.dumps(dict(report=row,case_log=raw,trace_log=trace),
                               indent=2,sort_keys=True).encode("utf-8")+b"\n"
            w.returned(case,receipt=payload,exit_code=row["suspend_exit"])

def capture_path(root):
    tag = root.name
    assert re.fullmatch(r"mipad2-pm1-shipping\.[A-Za-z0-9]{8}",tag)
    return Path("/sys/kernel/tracing/instances") / tag

TRIAL_RELEASE = "7.2.15-mipad2-integrated-r91"
TRIAL_SOURCE = "5cabf350ffed1a1b746a6d1b6058fd15d85acfa0"
TEST_ORDER = ("post",)

def verify_slot(slot, release, kernel_sha):
    if release != TRIAL_RELEASE or not re.fullmatch(r"[0-9a-f]{64}", kernel_sha):
        raise ValueError("not the dedicated signed PSS experiment")
    receipt = slot / "verified-payload.json"
    image = slot / "vmlinuz"
    if slot.is_symlink() or any(not p.is_file() or p.is_symlink() for p in (receipt, image)):
        raise ValueError("invalid PSS experiment slot files")
    proof = json.loads(receipt.read_text())
    if not (proof["kernelrelease"] == release and proof["source_commit"] == TRIAL_SOURCE and
            proof["kernel_sha256"] == kernel_sha and proof["packaged_modules"] == 37 and
            proof["verified_files"] == 42):
        raise ValueError("PSS experiment slot provenance mismatch")
    with image.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != kernel_sha:
            raise ValueError("PSS experiment kernel bytes do not match")

def verify_live(release, boot, kernel_sha):
    if release != TRIAL_RELEASE or platform.release() != release:
        raise ValueError("wrong kernel; never run this test on camera R36")
    if str(uuid.UUID(boot)) != boot or read_text("/proc/sys/kernel/random/boot_id") != boot:
        raise ValueError("wrong PSS experiment boot ID")
    if (read_text("/sys/class/dmi/id/product_name") != "Mipad2" or
            read_text("/sys/module/module/parameters/sig_enforce") != "Y"):
        raise ValueError("not the signed Mi Pad 2 experiment")
    args = read_text("/proc/cmdline").split()
    if ("module.sig_enforce=1" not in args or not any(
            a.startswith("BOOT_IMAGE=") and a.endswith(f"/{release}/vmlinuz") for a in args)):
        raise ValueError("not booted from the one-shot PSS slot")
    verify_slot(Path("/var/lib/mipad2-kernel") / release, release, kernel_sha)

if __name__ == "__main__":
    import subprocess
    import sys

    if sys.argv[1] == "--verify-live":
        verify_live(*sys.argv[2:])
        print("PSS_DEDICATED_SLOT_VERIFIED=1")
        sys.exit(0)
    root = Path(sys.argv[1])
    accepted_release, expected_boot, expected_kernel_sha, witness_dir = sys.argv[2:]
    durable=Path(witness_dir)
    parent=Path("/var/lib/mipad2-kernel/r91-witness")
    if durable != parent / expected_boot or parent.is_symlink() or durable.is_symlink():
        raise RuntimeError("unexpected persistent R91 witness path")
    boot_path = "/proc/sys/kernel/random/boot_id"
    if root.parent != Path("/run") or not re.fullmatch(r"mipad2-pm1-shipping\.[A-Za-z0-9]{8}", root.name):
        raise RuntimeError("wrong supervisor directory")
    verify_live(accepted_release, expected_boot, expected_kernel_sha)
    parameter=Path("/sys/module/pmc_atom/parameters/mipad2_pss_read_probe")
    if read_text(parameter)!="N":
        raise RuntimeError("probe must be inactive initially")
    with Witness(durable) as existing:
        if existing.inspect():
            raise RuntimeError("prior witness present; do not repeat a suspend in this boot")
    w = root / "witness"
    w.mkdir(mode=0o700)
    fds = open_events()
    rows = []
    trace = capture_path(root)
    armed = False
    try:
        labels = ("CLOCK_BOOTTIME", "CLOCK_MONOTONIC")
        def clocks():
            return tuple(time.clock_gettime_ns(getattr(time, label)) for label in labels)
        sequence = TEST_ORDER
        for i,condition in enumerate(sequence,1):
            traced=bool(selected(condition))
            if read_text(boot_path) != expected_boot or read_text("/sys/class/rtc/rtc0/wakealarm"):
                raise RuntimeError("boot changed or alarm occupied")
            instances=trace.parent
            global_trace=instances.parent
            if list(instances.iterdir()) or read_text(global_trace/"events/enable")!="0" or read_text("/sys/power/pm_debug_messages")!="0":
                raise RuntimeError("unrelated tracer or PM debug is active")
            charger=Path("/sys/class/power_supply/bq25890-charger-0")
            state=dict(case=i, condition=condition, pss_parameter=read_text(parameter),
                       usb_type=read_text(charger/"usb_type"), online=read_text(charger/"online"),
                       usb_gadget=read_text("/sys/class/udc/dwc3.0.auto/state"),
                       capacity=int(read_text("/sys/class/power_supply/bq27520-0/capacity")))
            with (w / "case-preconditions.jsonl").open("a") as log:
                log.write(json.dumps(state,sort_keys=True)+"\n")
            if state["pss_parameter"]!="N":
                raise RuntimeError(f"case {i}: read probe was not off: {state['pss_parameter']!r}")
            if "[SDP]" not in state["usb_type"] or state["online"]!="1" or state["usb_gadget"]!="configured":
                raise RuntimeError(f"case {i}: SDP transport changed: {state}")
            if not 50 <= state["capacity"] <= 100:
                raise RuntimeError(f"case {i}: battery crossed the 50 percent gate")
            if traced:
                trace.mkdir()
                armed = True
                (trace / "tracing_on").write_text("0")
                (trace / "buffer_size_kb").write_text("128")
                (trace / "trace_clock").write_text("boot")
                if read_text(trace / "events/enable") != "0" or "[boot]" not in read_text(trace/"trace_clock"):
                    raise RuntimeError("trace instance is not empty or does not use CLOCK_BOOTTIME")
                for ev in selected(condition):
                    event=trace / "events" / ev
                    (event/"enable").write_text("1")
                (trace / "trace").write_text("\n")
                (trace / "tracing_on").write_text("1")
                verify_instance(trace,condition,True)
            if read_text("/sys/power/pm_async") != "1":
                raise RuntimeError("non-default PM policy before the diagnostic")
            checkpoint(durable,i,boot=expected_boot,kernel=expected_kernel_sha)
            time.sleep(.75)  # Allow the journal write to settle equally across cases.
            clock_before = clocks()
            before = snapshot(fds)
            logfile = w / f"case-{i}.log"
            with logfile.open("w") as f:
                result = subprocess.run(["/usr/bin/sh", str(root / "mipad2-suspend-test.sh"), "12"],
                                        stdout=f, stderr=subprocess.STDOUT, env=dict(os.environ, LC_ALL="C"))
            last = snapshot(fds)
            clock_after = clocks()
            raw=(w/f"case-{i}.log").read_text()
            trace_before_verification=(trace/"trace").read_text()
            checkpoint(durable,i,row=dict(case=i,suspend_exit=result.returncode,
                       kernelrelease=accepted_release,source_commit=TRIAL_SOURCE,
                       raw_unqualified=True),raw=raw,trace=trace_before_verification)
            if read_text(parameter)!="N":
                raise RuntimeError("PSS parameter unexpectedly changed during the cycle")
            if traced:
                verify_instance(trace,condition,True)
                (trace / "tracing_on").write_text("0")
                power_trace=read_capture(trace,w/f"power-{i}.log",condition)
                trace.rmdir()
                armed=False
            else:
                if list(instances.iterdir()) or read_text(global_trace/"events/enable")!="0":
                    raise RuntimeError("unexpected tracing in baseline")
                power_trace=None
            if read_text(boot_path) != expected_boot:
                raise RuntimeError("boot changed during the measurement")
            records = delta(before, last)
            raw = logfile.read_text()
            s0ix = re.search(r"^INFO S0I3 delta:\s+([0-9]+)us", raw, re.M)
            wake = re.search(r"^INFO wake IRQ: ([0-9]+); RTC fixed-event count: (\d+) -> (\d+)$", raw, re.M)
            rtc = re.search(r"^INFO RTC clock at resume: (\d+); armed RTC epoch: (\d+)$", raw, re.M)
            rtc_proven = bool(wake and rtc and wake[1] == "9" and int(wake[3]) - int(wake[2]) == 1 and 0 <= int(rtc[1]) - int(rtc[2]) <= 2 and
                              "without corroborating evidence" not in raw and "different wake source" not in raw and
                              "PME child interrupt evidence changed" not in raw)
            clocks_ns = dict(zip(labels, (a-b for a,b in zip(clock_after, clock_before))))
            rows.append(dict(case=i, kernelrelease=accepted_release, boot_id=expected_boot,
                             source_commit=TRIAL_SOURCE, kernel_sha256=expected_kernel_sha,
                             suspend_exit=result.returncode, s0i3_us=int(s0ix[1]) if s0ix else None,
                             clock_deltas_ns=clocks_ns, irq=int(wake[1]) if wake else None, rtc_corroborated=rtc_proven,
                             condition=condition,pss_read_probe=False,pmc_event_enabled=False,trace_recording=traced,power_trace=power_trace,trace_events=selected(condition),events=records))
            (w / "perf-report.json").write_text(json.dumps(rows,indent=2)+"\n")
            if len(records) != 9 or not all(r["perf_running_full"] for r in records) or not s0ix or not wake:
                raise RuntimeError("no complete matched observation")
            if result.returncode not in (0,1) or read_text("/sys/class/rtc/rtc0/wakealarm"):
                raise RuntimeError("unsupported outcome or RTC alarm still active; stop further cycles")
            if result.returncode and not (result.returncode == 1 and ("MISS S0I3 residency increased only" in raw or "without corroborating evidence" in raw)):
                raise RuntimeError("a different hardware check failed; stop further cycles")
            if result.returncode and any(line.startswith(("FAIL ", "MISS ")) and
                                        "S0I3 residency increased only" not in line and
                                        "without corroborating evidence" not in line for line in raw.splitlines()):
                raise RuntimeError("another suspend or hardware check also failed")
            if i < len(sequence):
                time.sleep(7)
    finally:
        try:
            if read_text(boot_path)==expected_boot and read_text(parameter)=="Y":
                parameter.write_text("N")
            if armed:
                (trace / "tracing_on").write_text("0")
                trace.rmdir()
        finally:
            for fd in fds.values():
                os.close(fd)
