#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Analyse an existing Mi Pad 2 RTC/PM1 capture; never access the live tracefs."""
import argparse
import json
from pathlib import Path
import re
from decimal import Decimal

RTC_BIT = 0x0400
# ACPICA fixed events (acpica/aclocal.h), excluding unimplemented raw PM1 bits.
# Timer, global lock, power button, sleep button, RTC.
FIXED = 0x0721
TRACE_LINE = re.compile(
    r"^\s*.+?-(\d+)\s+\[(\d+)\]\s+\S+\s+(\d+\.\d+): (\w+): (.*)$")
PM1 = re.compile(
    r"^\(([\w.]+)\+[^ ]* <- acpi_hw_register_read\) reg_id=([12]) word=(0x[0-9a-f]+) ret=0$")
DISABLE_RTC = re.compile(r"^\(([\w.]+)\+[^ ]* <- acpi_disable_event\) id=4 ret=0$")
RTC_ENQUEUE = re.compile(r"RTC timer:\(([0-9a-f]+)\) expires:(\d+) period:0$")
BEGIN = "machine_suspend[1] begin"
END = "machine_suspend[1] end"
RESUME = "dpm_resume_noirq[16] begin"
RESUME_END = "dpm_resume_noirq[16] end"

def require(condition, why):
    if not condition:
        raise ValueError(why)

def one(pattern, text):
    items = re.findall(pattern, text, re.M)
    require(len(items) == 1, "missing or repeated witness: " + pattern)
    return items[0]

def extract(path):
    path = Path(path)
    log=(path/"run.log").read_text()
    trace=(path/"trace.log").read_text()
    stats=(path/"trace-stats.log").read_text()
    profile=(path/"pm1-profile.txt").read_text()
    result = (path / "result.txt").read_text()
    test_exit = int(one(r"^RESULT_EXIT=(\d+)$", result))
    require(test_exit in (0, 1), "capture or cleanup failed")
    release, boot = one(r"^BEGIN mode=rtc release=(7\.2\.15-mipad2-integrated-[a-z0-9-]+)"
                        r" boot=([a-f0-9-]{36})$", log)
    postflight = (path / "postflight.txt").read_text().splitlines()
    require(postflight[:2] == [release, boot], "no same-boot postflight receipt")
    capture = one(r"^INFO PMC trace capture: ([0-9a-f]{32})$", log)
    lost = re.findall(r"^(?:overrun|commit overrun|dropped events):\s+([0-9]+)$",stats,re.M)
    require(len(lost)==12 and not any(map(int,lost)), "trace ring loss")
    profile_counts={}
    for name,hits,misses in re.findall(r"^\s*(pm1_read|fixed_any|rtc_disable)\s+(\d+)\s+(\d+)$",profile,re.M):
        require(name not in profile_counts and int(misses)==0,"duplicated or missed probe event")
        profile_counts[name]=int(hits)
    require(len(profile_counts)==3 and profile_counts["fixed_any"]>0,"missing probe profile")
    seq=[]
    for line in trace.splitlines():
        m=TRACE_LINE.fullmatch(line)
        if m:
            pid,cpu,t,event,data=m.groups()
            seq.append((int(pid),int(cpu),Decimal(t),event,data))
    start=[i for i,(_,_,_,e,v) in enumerate(seq) if e=="tracing_mark_write" and v==f"mipad2-pmc:{capture}:begin"]
    done=[i for i,(_,_,_,e,v) in enumerate(seq) if e=="tracing_mark_write" and v==f"mipad2-pmc:{capture}:end"]
    require(len(start)==len(done)==1 and start[0]<done[0],"incorrect capture markers")
    seq=seq[start[0]+1:done[0]]
    require(all(a[2]<=b[2] for a,b in zip(seq,seq[1:])),"trace times not ordered")
    bounds = [i for i,v in enumerate(seq) if v[3:]==("suspend_resume",RESUME)]
    stops = [i for i,v in enumerate(seq) if v[3:]==("suspend_resume",RESUME_END)]
    require(len(bounds)==len(stops)==1 and bounds[0]<stops[0],"not a single noirq resume")
    cut,stop=bounds[0],stops[0]
    owner=seq[cut][0]
    transitions=[v[4] for v in seq[:cut] if v[0]==owner and v[3]=="suspend_resume" and v[4] in (BEGIN,END)]
    require(len(transitions)>=2 and transitions==[BEGIN,END]*(len(transitions)//2),"incomplete hardware sleep attempts")
    tail=max(i for i,v in enumerate(seq[:cut]) if v[0]==owner and v[3:]==("suspend_resume",END))
    focused=[]
    for item in seq[tail:cut]:
        pid,cpu,t,event,data=item
        p=PM1.fullmatch(data)
        if event=="pm1_read" and p and p[1]=="acpi_any_fixed_event_status_set":
            focused.append((pid,"reg",p[2],p[3]))
        elif event=="fixed_any" and " <- acpi_any_fixed_event_status_set)" in data:
            focused.append((pid,"ret","",data.split(" found=")[-1]))
    require(len(focused)==3 and all(v[0]==owner for v in focused),"no unique wake decision PM1 pair")
    require([(r[1],r[2]) for r in focused]==[("reg","2"),("reg","1"),("ret","")],"unexpected PM1 read order")
    enable=int(focused[0][3],16)
    status=int(focused[1][3],16)
    asserted=status & enable & FIXED
    found=int(focused[2][3])
    require(found in (0,1) and bool(asserted)==bool(found),"ACPI decision inconsistent with its read values")
    later=[]
    for item in seq[cut:]:
        _,_,_,event,data=item
        p=PM1.fullmatch(data)
        if event=="pm1_read" and p and p[1]=="acpi_ev_fixed_event_detect":
            later.append({"event":"SCI_PM1_"+("status" if p[2]=="1" else "enable"),"word":p[3]})
        d=DISABLE_RTC.fullmatch(data)
        if event=="rtc_disable" and d:
            later.append({"event":"disable_RTC","caller":d[1]})
        if event=="irq_handler_entry" and data.startswith(("irq=8 ","irq=9 ")):
            later.append({"event":"irq", "device":data})
    now, alarm = map(int, one(r"^INFO RTC clock at resume: (\d+); armed RTC epoch: (\d+)$", log))
    seconds = int(one(r"^INFO suspending for (\d+)s with RTC wake$", log))
    require(3 <= seconds <= 300, "invalid requested suspend duration")
    identity=None
    set_alarm=one(r": rtc_set_alarm: UTC \((\d+)\) \(0\)",trace)
    require(int(set_alarm)==alarm,"different armed RTC alarm")
    for i,item in enumerate(seq[:tail]):
        if item[3]=="rtc_timer_enqueue":
            m=RTC_ENQUEUE.fullmatch(item[4])
            if m and int(m[2])==alarm*10**9:
                require(identity is None,"duplicate exact RTC timer enqueue")
                identity=m[1]
    require(identity is not None,"no matching RTC software timer")
    matching=[]
    for i,item in enumerate(seq):
        if item[3]=="rtc_timer_fired":
            m=RTC_ENQUEUE.fullmatch(item[4])
            if m and m[1]==identity and int(m[2])==alarm*10**9:
                matching.append(i)
    require(len(matching)==1,"no unique matching RTC software timer callback")
    wake,before,after=map(int,one(r"^INFO wake IRQ: (\d+); RTC fixed-event count: (\d+) -> (\d+)$",log))
    power=one(r"^INFO virtual PME child IRQ snapshot: (.+) -> (.+)$",log)
    s0i3 = int(one(r"^INFO S0I3 delta:\s+(\d+)us\b", log))
    rtc_attributed = (asserted == RTC_BIT and found == 1 and wake == 9 and
                      power[0] == power[1] and now >= alarm and matching[0] >= cut and
                      not re.search(r"ACPI: PM: (ACPI custom handler wakeup|ACPI non-EC GPE wakeup|"
                                    r"Wakeup after ACPI Notify sync|Wakeup unrelated to ACPI SCI)",
                                    (path / "kernel.log").read_text()))
    return {
        "case": path.name,
        "kernelrelease": release,
        "pm1_status_before_resume": f"0x{status:04x}",
        "pm1_enable_before_resume": f"0x{enable:04x}",
        "enabled_fixed_events_at_decision": f"0x{asserted:04x}",
        "only_RTC_fixed_event": asserted == RTC_BIT,
        "acpi_generic_fixed_event_accepted": bool(found),
        "reported_wake_irq": wake,
        "pme_child_unchanged": power[0] == power[1],
        "pm1_RTC_wake_attributed": rtc_attributed,
        "rtc_dispatch_counter_delta": after - before,
        "exact_timer_callback_after_noirq_resume_began": matching[0] >= cut,
        "s0i3_us": s0i3,
        "s0i3_threshold_met": s0i3 >= seconds * 700000,
        "original_strict_gate_pass": test_exit == 0,
        "resume_path_order": later,
    }

if __name__=="__main__":
    p=argparse.ArgumentParser()
    p.add_argument("directories",nargs="+",type=Path)
    a=p.parse_args()
    try:
        reports = [extract(d) for d in a.directories]
    except (OSError, ValueError) as exc:
        p.exit(1, f"{p.prog}: {exc}\n")
    print(json.dumps(reports, indent=2))
