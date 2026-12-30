#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile the actual word/byte read path with a deterministic I2C adapter."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--source", type=Path,
                    default=root / "drivers/power/supply/bq27xxx_battery_i2c.c")
source = parser.parse_args().source.read_text()


def section(start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


program = r"""
#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
struct device { int attempts, gap; };
struct i2c_client { struct device dev; int addr; int *adapter; };
struct bq27xxx_device_info { struct device *dev; };
struct i2c_msg { int addr, flags, len; u8 *buf; };
#define to_i2c_client(p) ((struct i2c_client *)(p))
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define I2C_M_RD 1
#define min_t(t,x,y) ((x) < (t)(y) ? (x) : (t)(y))
#define clamp_val(x,l,h) ((x) < (l) ? (l) : min_t(u32,x,h))
#define get_unaligned_le16(p) ((p)[0] + 256 * (p)[1])
#define check(x) do { if (!(x)) { fprintf(stderr, "case %d: %s\n", cases, #x); exit(1); } } while (0)
static int cases, calls, sleeps, delay, count, width, token;
static int response[10];

static inline bool device_property_present(struct device *d, const char *name)
{
    check(!strcmp(name, "i2c-transfer-attempts"));
    return d->attempts >= 0;
}
static int device_property_read_u32(struct device *d, const char *name, u32 *out)
{
    int value;
    if (!strcmp(name, "i2c-transfer-attempts"))
        value = d->attempts;
    else {
        check(!strcmp(name, "i2c-retry-delay-ms"));
        value = d->gap;
    }
    if (value < 0) return -EINVAL;
    *out = value;
    return 0;
}
static inline void usleep_range(int lo, int hi)
{
    check(lo == 10000 && hi == 11000 && delay == -1);
    check(calls == ++sleeps);
}
static void msleep(u32 ms)
{
    check(delay > 0 && ms == (u32)delay);
    check(calls == ++sleeps);
}
static int i2c_transfer(int *adapter, struct i2c_msg *m, int n)
{
    check(adapter == &token && calls < count && n == 2);
    check(m[0].addr == 0x55 && !m[0].flags && m[0].len == 1 && *m[0].buf == 0x14);
    check(m[1].addr == 0x55 && m[1].flags == I2C_M_RD && m[1].len == width);
    if (response[calls] == 2) {
        m[1].buf[0] = 0xbc;
        if (width == 2) m[1].buf[1] = 0xfc;
    }
    return response[calls++];
}
"""
program += section("#define BQ27XXX_I2C_MAX_ATTEMPTS", "static int bq27xxx_battery_i2c_block_read")
program += section("static int bq27xxx_battery_i2c_read(", "static int bq27xxx_battery_i2c_write(")
program += r"""
static void trial(int attempts, int gap, int expected_gap, int expected_calls,
                  int expected, int first, int next, int last)
{
    struct i2c_client c = { { attempts, gap }, 0x55, &token };
    struct bq27xxx_device_info di = { &c.dev };
    for (width = 1; width <= 2; width++) {
        cases++;
        calls = sleeps = 0;
        count = expected_calls;
        delay = expected_gap;
        response[0] = first;
        response[1] = next;
        for (int i = 2; i < 10; i++) response[i] = last;
        check(bq27xxx_battery_i2c_read(&di, 0x14, width == 1) ==
              (expected < 0 ? expected : width == 1 ? 0xbc : 0xfcbc));
        check(calls == count && sleeps == (delay ? count - 1 : 0));
    }
}
int main(void)
{
    /* No board override: only -EBUSY may cause another transfer. */
    trial(-1, -1, -1, 1, 0, 2, 0, 0);
    trial(-1, -1, -1, 2, 0, -EBUSY, 2, 0);
    trial(-1, -1, -1, 3, 0, -EBUSY, -EBUSY, 2);
    trial(-1, -1, -1, 3, -EBUSY, -EBUSY, -EBUSY, -EBUSY);
    trial(-1, 20, -1, 2, -ENXIO, -EBUSY, -ENXIO, 2);
    trial(-1, -1, -1, 1, -EIO, 1, 2, 2);
    trial(-1, -1, -1, 1, -EIO, 0, 2, 2);
    trial(-1, -1, -1, 1, -EAGAIN, -EAGAIN, 2, 2);
    /* Mi Pad 2: three attempts, 20 ms; never nine attempts. */
    trial(3, 20, 20, 1, 0, 2, 0, 0);
    trial(3, 20, 20, 2, 0, -ENXIO, 2, 0);
    trial(3, 20, 20, 3, 0, 1, 0, 2);
    trial(3, 20, 20, 3, -EBUSY, -EBUSY, -EBUSY, -EBUSY);
    trial(3, 20, 20, 3, -EIO, -ENXIO, -EBUSY, 1);
    trial(3, 20, 20, 3, -ENXIO, 0, -EBUSY, -ENXIO);
    trial(0, 20, 20, 1, -EBUSY, -EBUSY, 2, 2);
    trial(1, 20, 20, 1, -EBUSY, -EBUSY, 2, 2);
    trial(2, -1, 0, 2, 0, -EBUSY, 2, 0);
    trial(55, 5000, 1000, 10, -ENXIO, 0, 0, -ENXIO);
    printf("PASS: %d byte/word transfer, retry and delay cases\n", cases);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "retry"
    subprocess.run([*shlex.split(os.getenv("CC", "cc")), "-std=c11", "-Wall", "-Wextra",
                    "-O2", "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    "-x", "c", "-", "-o", exe], input=program, text=True, check=True)
    subprocess.run([exe], check=True)
