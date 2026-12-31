#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the 7.2 SSDB index ABI and the separate AtomISP lens selection."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
ipu = (root / "drivers/media/pci/intel/ipu-bridge.c").read_text()
atom = (root / "drivers/staging/media/atomisp/pci/atomisp_csi2_bridge.c").read_text()


def extract(source, start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos) + len(end)]


source = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define IPU_MAX_LANES 4
#define ATOMISP_CAMERA_NR_PORTS 3
#define V4L2_FWNODE_ORIENTATION_BACK 1
#define V4L2_FWNODE_ORIENTATION_FRONT 0
#define PMC_CLK_RATE_19_2MHZ 19200000
#define dev_warn(...) (++warnings)
#define dev_err(...) ((void)0)
#define acpi_handle_err(...) ((void)0)
struct acpi_device { const char *hid; int port, lanes; };
struct acpi_device_id { const char *id; long driver_data; };
struct ipu_sensor_ssdb { uint8_t vcmtype, link, lanes; int mclkspeed; };
struct ipu_sensor {
    int link, lanes, mclkspeed, rotation, orientation;
    const char *vcm_type;
};

static int warnings, dsm_calls;
static struct ipu_sensor_ssdb firmware;
#define ipu_bridge_read_acpi_buffer(a, n, dst, len) (*(dst) = firmware, 0)
#define ipu_bridge_parse_rotation(a, s) 0
#define ipu_bridge_parse_orientation(a) ((a)->port)
#define acpi_device_hid(a) ((a)->hid)
#define atomisp_csi2_get_pmc_clk_nr_from_acpi_pr0(a) 4
#define atomisp_csi2_set_pmc_clk_freq(a, clk) ((clk) == 4 ? 0 : -EINVAL)
#define atomisp_csi2_get_port(a, clk) ((a)->port)
#define atomisp_csi2_add_gpio_mappings(a) 0
#define atomisp_csi2_get_vcm_type(a) (++dsm_calls, "unexpected")
#define gmin_cfg_get_int(a, key, fallback) ((a)->lanes < 0 ? (fallback) : (a)->lanes)

static const struct acpi_device_id *
acpi_match_acpi_device(const struct acpi_device_id *ids, struct acpi_device *dev)
{
    for (; ids->id; ++ids)
        if (!strcmp(ids->id, dev->hid))
            return ids;
    return NULL;
}
"""
source += extract(ipu, "static const char * const ipu_vcm_types[]", "\n};")
source += "\n" + extract(ipu, "int ipu_bridge_parse_ssdb(", "\n}")
source += "\n" + extract(atom, "struct atomisp_sensor_config {", "\n}\n")
source += "\n" + extract(atom, "static const struct acpi_device_id atomisp_sensor_configs[]",
                         "\nint atomisp_csi2_bridge_init(").rsplit("\nint ", 1)[0]
source += r"""
int main(void)
{
    /* Linux 7.2.15 SSDB codes are one-based, not an extensible probe list. */
    static const char * const expected[] = {
        NULL, "ad5823", "dw9714", "ad5816", "dw9719", "dw9718",
        "dw9806b", "wv517s", "lc898122xa", "lc898212axb"
    };
    struct acpi_device dev = { 0 };
    unsigned int errors = 0;

    for (unsigned int code = 0; code <= UINT8_MAX; code++) {
        struct ipu_sensor s = { 0 };
        const char *want = code < ARRAY_SIZE(expected) ? expected[code] : NULL;

        firmware.vcmtype = code;
        warnings = 0;
        if (ipu_bridge_parse_ssdb(&dev, &s) ||
            warnings != (code >= ARRAY_SIZE(expected)) ||
            (want ? (!s.vcm_type || strcmp(s.vcm_type, want)) : !!s.vcm_type)) {
            fprintf(stderr, "SSDB %u: expected %s, got %s\n", code,
                    want ? want : "none", s.vcm_type ? s.vcm_type : "none");
            errors++;
        }
    }
    const char *ids[] = { "TOSB0001", "XMCC0003", "INT33BE" };
    for (unsigned int i = 0; i < ARRAY_SIZE(ids); i++) {
        bool rear = i != 2;
        struct ipu_sensor s = { 0 };

        dev = (struct acpi_device){ ids[i], rear, rear ? 0 : -1 };
        if (atomisp_csi2_parse_sensor_fwnode(&dev, &s) || dsm_calls ||
            s.orientation != (rear ? 1 : 0) || s.rotation != (rear ? 270 : 0) ||
            s.lanes != (rear ? 4 : 2) ||
            (rear ? (!s.vcm_type || strcmp(s.vcm_type, "dw9761")) : !!s.vcm_type)) {
            fprintf(stderr, "AtomISP %s: wrong sensor or lens properties\n", ids[i]);
            errors++;
        }
    }
    printf("256 SSDB codes, 3 AtomISP sensor cases, %u errors\n", errors);
    return errors != 0;
}
"""

with tempfile.TemporaryDirectory(prefix="mipad2-ipu-") as folder:
    exe = Path(folder) / "test"
    subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-O2", "-Wall", "-Wextra",
                    "-Werror", "-x", "c", "-", "-o", exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
