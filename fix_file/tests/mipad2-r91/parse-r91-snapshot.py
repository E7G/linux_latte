#!/usr/bin/env python3
"""Strict lab decoder: exactly one resume sample in a demonstrated s2idle span."""
from decimal import Decimal
import re

LINE = re.compile(r"^\s*.+-(\d+)\s+\[\d+\]\s+\S+\s+(\d+\.\d+):\s+(\w+):\s+(.*)$")
HEADER = re.compile(r"^# entries-in-buffer/entries-written:\s*(\d+)/(\d+)")
ORDER = re.compile(r"(machine_suspend\[1\]|dpm_resume_noirq\[16\]|dpm_suspend_noirq\[2\]) (begin|end)")
ENTRY=("func_dis","func_dis_2","d3_sts_0","d3_sts_1","pss","forced_clks")
RESTORE=("d3_sts_0","d3_sts_1","pss","s0i3_tmr","s0_tmr")

def fields(keys, raw):
    match=re.fullmatch(" ".join(k+r"=(0x[\da-f]{8})" for k in keys),raw,re.ASCII)
    if not match: raise ValueError(f"incorrect PMC trace schema: {raw!r}")
    return dict(zip(keys,map(lambda a:int(a,16),match.groups()),strict=True))

def parse(trace, entry_armed):
    counts=[tuple(map(int,m.groups())) for l in trace.splitlines() if (m:=HEADER.match(l))]
    entries=[];checks=[]; post=[]; phases=[]
    for ln in trace.splitlines():
        if not ln.strip() or ln.startswith("#"): continue
        m=LINE.fullmatch(ln)
        if not m: raise ValueError(f"unrecognized trace line: {ln}")
        worker,stamp,ev,body=m.groups()
        row=(int(worker),Decimal(stamp))
        entries.append(row)
        if ev=="suspend_resume":
            if p:=ORDER.fullmatch(body):
                phases.append((p[1],p[2],row))
        elif ev=="pmc_atom_s2idle":
            checks.append((row,fields(ENTRY,body)))
        elif ev=="pmc_atom_s2idle_resume":
            post.append((row,fields(RESTORE,body)))
        else:
            raise ValueError(f"unexpected event {ev}")
    if counts!=[(len(entries),len(entries))] or len(post)!=1:
        raise ValueError("trace dropped rows or resume sample is ambiguous")
    if bool(checks)!=entry_armed:
        raise ValueError("entry trace state mismatch")
    expect=[
        ("dpm_suspend_noirq[2]","begin"),("dpm_suspend_noirq[2]","end"),
        ("machine_suspend[1]","begin"),("machine_suspend[1]","end"),
        ("dpm_resume_noirq[16]","begin"),("dpm_resume_noirq[16]","end"),
    ]
    actual=[(a,b) for a,b,_ in phases]
    if len(actual)<6 or (len(actual)-6)%2 or actual[:2]!=expect[:2] or actual[-2:]!=expect[-2:] or actual[2:-2]!=expect[2:4]*((len(actual)-4)//2):
        raise ValueError("incomplete/aborted/malformed s2idle phases")
    spans=[(phases[i][2][1],phases[i+1][2][1]) for i in range(2,len(phases)-2,2)]
    pid,sample=post[0][0]
    if pid<=1 or any(a[2][0]!=pid for a in phases) or not spans[-1][1]<=sample<=phases[-2][2][1]:
        raise ValueError("not the same sleep worker or snapshot outside restore boundary")
    if not any(Decimal("0.5")<=end-start for start,end in spans):
        raise ValueError("no actual wait, e.g. an already pending wakeup")
    if entry_armed:
        if len(checks)!=len(spans):
            raise ValueError("cannot pair every pre-entry checkpoint")
        lower=phases[1][2][1]
        for ((worker,at),_), (start,end) in zip(checks,spans,strict=True):
            if worker!=pid or not lower<=at<=start:
                raise ValueError("entry checkpoint is outside its wait window")
            lower=end
    return dict(task=pid,snapshot_time=str(sample),state=post[0][1],
                waits_us=[int((b-a)*1_000_000) for a,b in spans],entry=[x[1] for x in checks])
