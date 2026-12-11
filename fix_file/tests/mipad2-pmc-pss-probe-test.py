#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile and exercise the real PMC trace/read decision and board guard."""

import os
from pathlib import Path
import re
import subprocess
import tempfile


STUBS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef uint32_t u32;
#define PMC_PSS 0x98
#define READ_ONCE(v) (v)
enum { DMI_SYS_VENDOR, DMI_PRODUCT_NAME };
struct pmc_reg_map { bool unused; };
struct pmc_dev {
	bool mipad2_pss_probe_allowed;
};
static unsigned int reads, traces;
static bool emit;
#ifdef CONFIG_DEBUG_FS
static const struct pmc_reg_map cht_reg_map, byt_reg_map;
static bool mipad2_pss_read_probe;
static const char *vendor, *product;
static bool dmi_match(int slot, const char *value)
{
	const char *actual = slot == DMI_SYS_VENDOR ? vendor : product;

	return actual && !strcmp(actual, value);
}
#endif
static bool trace_pmc_atom_s2idle_enabled(void)
{
	return emit;
}
static u32 pmc_reg_read(struct pmc_dev *pmc, unsigned int reg)
{
	assert(pmc);
	assert(reg == PMC_PSS);
	reads++;
	return 0x12345678;
}
static void trace_pmc_atom_s2idle(u32 fd, u32 fd2, u32 d3, u32 d32, u32 pss, u32 clk)
{
	assert(fd == 1 && fd2 == 2 && d3 == 3 && d32 == 4);
	assert(pss == 0x12345678 && clk == 5);
	traces++;
}
"""

CASES = r"""
int main(void)
{
	struct pmc_dev p = { .mipad2_pss_probe_allowed = false };

	run(&p);
	assert(!reads && !traces);

#ifdef CONFIG_DEBUG_FS
	vendor = "Xiaomi Inc";
	product = "Mipad2";
	assert(pmc_mipad2_pss_probe_supported(&cht_reg_map));
	assert(!pmc_mipad2_pss_probe_supported(&byt_reg_map));
	product = "Mipad2 Pro";
	assert(!pmc_mipad2_pss_probe_supported(&cht_reg_map));
	product = "Mipad2";
	vendor = "Other Xiaomi Inc";
	assert(!pmc_mipad2_pss_probe_supported(&cht_reg_map));
	vendor = NULL;
	assert(!pmc_mipad2_pss_probe_supported(&cht_reg_map));

	mipad2_pss_read_probe = true;
	run(&p);
	assert(!reads && !traces);

	p.mipad2_pss_probe_allowed = true;
	run(&p);
	assert(reads == 1 && !traces);
	reads = 0;
#endif
	emit = true;
	run(&p);
	assert(reads == 1 && traces == 1);
	return 0;
}
"""


def main():
    base = Path(__file__).resolve().parents[2]
    text = (base / "drivers/platform/x86/pmc_atom.c").read_text()
    begin = text.index("\n\tif (trace_pmc_atom_s2idle_enabled())")
    end = text.index("\n}\n", begin)
    switch = text[begin:end]
    board = re.search(
        r"(?ms)^static bool pmc_mipad2_pss_probe_supported\(.*?^\}\n", text
    )
    assert board is not None
    assert "static bool mipad2_pss_read_probe;" in text
    assert "module_param(mipad2_pss_read_probe, bool, 0600);" in text
    assert "pmc->mipad2_pss_probe_allowed = pmc_mipad2_pss_probe_supported(map);" in text
    assert "pmc_reg_write" not in switch
    fragment = (
        STUBS
        + "#ifdef CONFIG_DEBUG_FS\n"
        + board.group()
        + "#endif\n"
        + "static void run(struct pmc_dev *pmc) {\n"
        + "u32 func_dis=1, func_dis_2=2, d3_sts_0=3, d3_sts_1=4, forced_clks=5;\n"
        + switch
        + "\n}\n"
        + CASES
    )
    with tempfile.TemporaryDirectory() as temporary:
        source = Path(temporary) / "decision.c"
        fixture = Path(temporary) / "decision"
        source.write_text(fragment)
        for opts in ([], ["-DCONFIG_DEBUG_FS=1"]):
            subprocess.run(
                [os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=undefined", *opts, str(source), "-o", str(fixture)], check=True
            )
            subprocess.run([str(fixture)], check=True)
    print("PMC_PSS_READ_ONLY_DIAGNOSTIC_FIXTURE=pass")


if __name__ == "__main__":
    main()
