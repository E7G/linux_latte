#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Allocate a new, durable, private witness directory on the installed root."""
import argparse
import os
from pathlib import Path
import platform
import stat
import subprocess
import uuid

BASE=Path("/var/lib/mipad2-kernel")
RELEASE="7.2.15-mipad2-integrated-r91"
DIR_FLAGS=os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW


def need(ok,why):
    if not ok: raise ValueError(why)


def allocate(base,boot):
    need(str(uuid.UUID(boot))==boot,"noncanonical boot ID")
    osfd=os.open(base,DIR_FLAGS)
    try:
        st=os.fstat(osfd)
        need(st.st_uid==os.geteuid() and not (st.st_mode&0o022),"witness base is not trusted")
        fs=os.fstatvfs(osfd)
        need(fs.f_bavail*fs.f_frsize>=64*1024*1024,"insufficient available space")
        try:
            os.mkdir("r91-witness",0o700,dir_fd=osfd)
        except FileExistsError:
            pass
        parent=os.open("r91-witness",DIR_FLAGS,dir_fd=osfd)
        try:
            a=os.fstat(parent)
            need(a.st_dev==st.st_dev and a.st_uid==os.geteuid() and stat.S_IMODE(a.st_mode)==0o700,
                 "private same-filesystem witness parent required")
            os.fsync(osfd)
            # Exclusive: a failed case in the same boot is never rearmed.
            os.mkdir(boot,0o700,dir_fd=parent)
            leaf=os.open(boot,DIR_FLAGS,dir_fd=parent)
            try:
                os.fsync(leaf)
                os.fsync(parent)
            finally:
                os.close(leaf)
        finally:
            os.close(parent)
    finally:
        os.close(osfd)
    return base/"r91-witness"/boot


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("boot")
    a=parser.parse_args()
    need(os.geteuid()==0 and platform.release()==RELEASE,"not root on the R91 diagnostic boot")
    need(Path("/proc/sys/kernel/random/boot_id").read_text().strip()==a.boot,"boot changed")
    need(Path("/sys/class/dmi/id/product_name").read_text().strip()=="Mipad2","not the target board")
    need(BASE.resolve(strict=True)==BASE,"witness root is an alias")
    volume=subprocess.check_output(["findmnt","-n","-o","TARGET,FSTYPE,OPTIONS","-T",str(BASE)],text=True).split()
    need(len(volume)==3 and volume[:2]==["/","btrfs"] and "rw" in volume[2].split(","),
         "witness must reside on the installed writable Btrfs root")
    print(allocate(BASE,a.boot))

if __name__=="__main__":
    main()
