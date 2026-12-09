#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Durable entry/return receipts, written by the lab supervisor while awake."""
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import time
import uuid


def valid(ok, message):
    if not ok:
        raise ValueError(message)


def normalized_id(s):
    return isinstance(s, str) and str(uuid.UUID(s)) == s


def digest(s):
    return isinstance(s, str) and bool(re.fullmatch(r"[a-f0-9]{64}", s))


def validate(record, case, phase):
    expected={"boot_id", "release", "kernel_sha256", "case", "arm", "phase", "boottime_ns"}
    if phase == "returned":
        expected |= {"exit_code", "receipt_sha256"}
    valid(type(record) is dict and set(record)==expected, "invalid witness fields")
    valid(normalized_id(record["boot_id"]) and digest(record["kernel_sha256"]) and
          re.fullmatch(r"7\.2\.15-mipad2-integrated-r(?:90|91)", record["release"]), "unexpected source identity")
    valid(type(record["case"]) is int and record["case"]==case and 1<=case<=12 and
          record["phase"]==phase and re.fullmatch(r"[a-z][a-z0-9-]{0,15}", record["arm"]), "invalid case or arm")
    valid(type(record["boottime_ns"]) is int and record["boottime_ns"]>=0, "invalid boottime")
    if phase == "returned":
        valid(type(record["exit_code"]) is int and 0<=record["exit_code"]<=255 and
              digest(record["receipt_sha256"]), "invalid return status")


def token(case,phase):
    valid(type(case) is int and 1<=case<=12 and phase in ("requested","returned"), "invalid case and phase")
    return f"{case:02d}-{phase}.json"


class Witness:
    def __init__(self, directory):
        self.directory = Path(directory)
        self.fd = None

    def __enter__(self):
        self.fd = os.open(self.directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        info = os.fstat(self.fd)
        if info.st_uid != os.geteuid() or (info.st_mode & 0o077):
            os.close(self.fd)
            self.fd = None
            raise ValueError("witness directory must be owned by the caller and private")
        return self

    def __exit__(self,*exc):
        os.close(self.fd)
        self.fd = None

    def _read(self, leaf, *, cap=2048):
        try:
            fd=os.open(leaf,os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK,dir_fd=self.fd)
        except FileNotFoundError:
            return None
        with os.fdopen(fd,"rb") as f:
            info=os.fstat(f.fileno())
            valid(stat.S_ISREG(info.st_mode) and info.st_uid==os.geteuid() and not (info.st_mode&0o077)
                  and 0<info.st_size<=cap,"invalid witness record on disk")
            payload=f.read(cap+1)
            valid(len(payload)==info.st_size, "witness size changed during read")
            return payload

    def inspect(self):
        rows=[]
        for i in range(1,13):
            raw_a=self._read(token(i,"requested"))
            a=json.loads(raw_a) if raw_a is not None else None
            raw_b=self._read(token(i,"returned"))
            b=json.loads(raw_b) if raw_b is not None else None
            if a is None:
                valid(b is None, "return without a known request")
                continue
            valid(len(rows)==i-1 and (not rows or rows[-1]["returned"] is not None), "non-contiguous test history")
            validate(a,i,"requested")
            if rows:
                prev=rows[-1]["returned"]
                self._same_run(prev,a)
                valid(prev["boottime_ns"]<=a["boottime_ns"], "case timestamp regressed")
            if b is not None:
                validate(b,i,"returned")
                self._same_run(a,b)
                valid(a["arm"]==b["arm"] and a["boottime_ns"]<=b["boottime_ns"], "mismatched return record")
                receipt=self._read(f"{i:02d}-receipt.bin",cap=524288)
                valid(receipt is not None and hashlib.sha256(receipt).hexdigest()==b["receipt_sha256"], "return evidence missing or changed")
            rows.append(dict(requested=a,returned=b))
        return rows

    @staticmethod
    def _same_run(a,b):
        valid(all(a[k]==b[k] for k in ("boot_id","release","kernel_sha256")), "mixed boot or source")

    def _write(self, case,phase,record):
        validate(record,case,phase)
        payload=(json.dumps(record,sort_keys=True,separators=(",",":"))+"\n").encode("ascii")
        self._publish(token(case,phase),payload)

    def _publish(self,leaf,payload):
        tmp=f".w-{uuid.uuid4()}.pending"
        fd=os.open(tmp,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600,dir_fd=self.fd)
        try:
            with os.fdopen(fd,"wb") as f:
                f.write(payload)
                f.flush()
                os.fsync(f.fileno())
            # Atomic create with no overwrite. A reset before this leaves an
            # ignored pending file, not a committed request or return.
            os.link(tmp,leaf,src_dir_fd=self.fd,dst_dir_fd=self.fd,follow_symlinks=False)
            os.fsync(self.fd)
        finally:
            os.unlink(tmp,dir_fd=self.fd)

    def request(self,case,*,boot_id,release,kernel_sha256,arm):
        rows=self.inspect()
        valid(len(rows)==case-1 and (not rows or rows[-1]["returned"] is not None), "prior case not committed")
        row=dict(case=case,boot_id=boot_id,release=release,kernel_sha256=kernel_sha256,arm=arm,
                 phase="requested",boottime_ns=time.clock_gettime_ns(time.CLOCK_BOOTTIME))
        if rows: self._same_run(rows[-1]["returned"],row)
        self._write(case,"requested",row)

    def returned(self,case,*,receipt,exit_code):
        rows=self.inspect()
        valid(len(rows)==case and rows[-1]["returned"] is None,"no matching outstanding request")
        valid(type(receipt) is bytes and 0<len(receipt)<=524288,"invalid bounded receipt")
        row=dict(rows[-1]["requested"],phase="returned",exit_code=exit_code,
                 receipt_sha256=hashlib.sha256(receipt).hexdigest(),
                 boottime_ns=time.clock_gettime_ns(time.CLOCK_BOOTTIME))
        validate(row,case,"returned")
        self._publish(f"{case:02d}-receipt.bin",receipt)
        self._write(case,"returned",row)
