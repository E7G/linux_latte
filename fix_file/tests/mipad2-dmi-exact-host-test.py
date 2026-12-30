#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test each Mi Pad 2 quirk pair with the kernel's own DMI matching function."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
files = {
    "drivers/acpi/video_detect.c": 1,
    "drivers/acpi/x86/utils.c": 6,
    "drivers/mfd/intel_soc_pmic_chtwc.c": 1,
    "drivers/platform/x86/x86-android-tablets/dmi.c": 1,
    "drivers/staging/media/atomisp/pci/atomisp_csi2_bridge.c": 1,
}
pattern = (r'DMI_(?:EXACT_)?MATCH\(DMI_SYS_VENDOR, "Xiaomi Inc"\),\s*'
           r'DMI_(?:EXACT_)?MATCH\(DMI_PRODUCT_NAME, "Mipad2"\),')
entries = []
for name, count in files.items():
    pairs = re.findall(pattern, (root / name).read_text())
    if len(pairs) != count:
        raise SystemExit(f"Expected {count} Mi Pad 2 matches in {name}")
    entries.extend("{ .matches = { " + pair + " } }," for pair in pairs)
matcher = re.findall(r"^static bool dmi_matches\([^{};]+^\{.*?^\}",
                     (root / "drivers/firmware/dmi_scan.c").read_text(), re.S | re.M)
if len(matcher) != 1:
    raise SystemExit("Missing unique DMI matcher")
program = r"""
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "linux/device-id/dmi.h"
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define dmi_find_device(...) NULL
static const char *dmi_ident[DMI_STRING_MAX];
""" + matcher[0] + """
static const struct dmi_system_id ids[] = {
""" + "\n".join(entries) + r"""
};
int main(void)
{
    const char *vendors[] = { "Xiaomi Inc", "Xiaomi Inc.", "Not Xiaomi Inc", NULL };
    const char *models[] = { "Mipad2", "Mipad20", "X-Mipad2", "mipad2", NULL };
    int errors = 0;

    for (size_t i = 0; i < ARRAY_SIZE(ids); i++)
        for (size_t v = 0; v < ARRAY_SIZE(vendors); v++)
            for (size_t m = 0; m < ARRAY_SIZE(models); m++) {
                dmi_ident[DMI_SYS_VENDOR] = vendors[v];
                dmi_ident[DMI_PRODUCT_NAME] = models[m];
                errors += dmi_matches(&ids[i]) != (!v && !m);
            }
    printf("%zu quirk pairs x 20 DMI cases, %d errors\n", ARRAY_SIZE(ids), errors);
    return errors != 0;
}
"""
with tempfile.TemporaryDirectory() as folder:
    exe = Path(folder) / "test"
    subprocess.run([*shlex.split(os.getenv("CC", "cc")), "-Wall", "-Wextra",
                    "-Werror", "-Wno-sign-compare", "-I", root / "include",
                    "-x", "c", "-", "-o", exe], input=program, text=True, check=True)
    subprocess.run([exe], check=True)
