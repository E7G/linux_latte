#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the actual OV5693 power and chip-ID code against scripted hardware."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument("--source", type=Path, default=root / "drivers/media/i2c/ov5693.c")
args = parser.parse_args()
source = args.source.read_text()

def extract(name):
    match = re.search(rf"^static (?:void|int) {name}\([^;]*?\)\n\{{", source, re.M)
    if not match:
        raise ValueError(f"production function not found: {name}")
    begin = source.index("{", match.start())
    depth = 1
    end = begin + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]

shim = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
typedef uint64_t u64;
#define OV5693_REG_CHIP_ID 0x300a
#define OV5693_CHIP_ID 0x5690
#define OV5693_NUM_SUPPLIES 3
#define dev_err(...) ((void)0)
#define dev_err_probe(dev, error, ...) (error)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "check failed at %d: %s\n", __LINE__, #x); exit(7); } } while (0)
struct ov5693_device { int reset, powerdown, xvclk, supplies, regmap, dev; bool mipad2; };
static const struct ov5693_device match = { .reset = 1, .powerdown = 2, .mipad2 = true };
static char events[48];
static unsigned int used, reads;
static int responses[2];
static u64 ids[2];
static void note(char c)
{
    CHECK(used + 1 < sizeof(events));
    events[used++] = c;
    events[used] = 0;
}
static void clear(void) { used = reads = 0; events[0] = 0; }
static void gpiod_set_value_cansleep(int gpio, int value)
{
    if (!gpio)
        return; /* GPIOD is optional on non-reference firmware. */
    CHECK(gpio == 1 || gpio == 2);
    note(gpio == 1 ? (value ? 'R' : 'r') : (value ? 'P' : 'p'));
}
static int clk_prepare_enable(int clk) { (void)clk; note('K'); return 0; }
static void clk_disable_unprepare(int clk) { (void)clk; note('k'); }
static int regulator_bulk_enable(int count, int data)
{
    (void)data; CHECK(count == 3); note('V'); return 0;
}
static void regulator_bulk_disable(int count, int data)
{
    (void)data; CHECK(count == 3); note('v');
}
static void usleep_range(unsigned int lo, unsigned int hi)
{
    if (lo == 10000 && hi == 11000)
        note('A');
    else if (lo == 30000 && hi == 31000)
        note('B');
    else {
        CHECK(lo == 5000 && hi == 7500);
        note('S');
    }
}
static int cci_read(int map, int reg, u64 *dst, void *flags)
{
    (void)map;
    CHECK(reg == OV5693_REG_CHIP_ID && !flags && reads < 2);
    note('I');
    if (!responses[reads])
        *dst = ids[reads];
    return responses[reads++];
}
"""

main = r"""
int main(void)
{
    struct ov5693_device sensor = match;

    ids[0] = OV5693_CHIP_ID;
    ids[1] = OV5693_CHIP_ID;
    CHECK(ov5693_sensor_powerup(&sensor) == 0);
    CHECK(ov5693_detect(&sensor) == 0);
    /* Keep reset asserted for 10 ms after PWDNB goes high. */
    CHECK(!strcmp(events, "RPKVpArBI") && reads == 1);
    clear();
    sensor.powerdown = 0;
    CHECK(ov5693_sensor_powerup(&sensor) == 0);
    CHECK(ov5693_detect(&sensor) == 0);
    CHECK(!strcmp(events, "RKVArBI") && reads == 1);
    clear();
    sensor.powerdown = match.powerdown;
    sensor.mipad2 = false;
    CHECK(ov5693_sensor_powerup(&sensor) == 0);
    CHECK(ov5693_detect(&sensor) == 0);
    CHECK(!strcmp(events, "RPKVprSI") && reads == 1);
    clear();
    responses[0] = -EREMOTEIO;
    CHECK(ov5693_detect(&sensor) == -EREMOTEIO);
    CHECK(!strcmp(events, "I"));
    sensor.mipad2 = true;
    clear();
    CHECK(ov5693_detect(&sensor) == 0);
    CHECK(!strcmp(events, "IAI"));
    clear();
    responses[1] = -EREMOTEIO;
    CHECK(ov5693_detect(&sensor) == -EREMOTEIO);
    CHECK(!strcmp(events, "IAI"));
    clear();
    responses[1] = -ETIMEDOUT;
    CHECK(ov5693_detect(&sensor) == -ETIMEDOUT);
    CHECK(!strcmp(events, "IAI"));
    clear();
    responses[0] = -ENXIO;
    CHECK(ov5693_detect(&sensor) == -ENXIO);
    CHECK(!strcmp(events, "I"));
    clear();
    responses[0] = 0;
    ids[0] = 0x5600;
    CHECK(ov5693_detect(&sensor) == -ENODEV);
    CHECK(!strcmp(events, "I"));
    clear();
    responses[0] = -EREMOTEIO;
    responses[1] = 0;
    ids[1] = 0x5600;
    CHECK(ov5693_detect(&sensor) == -ENODEV);
    CHECK(!strcmp(events, "IAI"));
    puts("PASS: board power ordering, unchanged generic probe, bounded startup retry and strict chip ID");
    return 0;
}
"""

code = (shim + "\n".join(map(extract, ("ov5693_sensor_powerdown", "ov5693_sensor_powerup",
                                      "ov5693_detect"))) + main)
with tempfile.TemporaryDirectory(prefix="ov5693-first-probe-") as name:
    path = Path(name)
    program = path / "test.c"
    program.write_text(code)
    binary = path / "test"
    subprocess.run(shlex.split(os.getenv("CC", "cc")) +
                   ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                    str(program), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
