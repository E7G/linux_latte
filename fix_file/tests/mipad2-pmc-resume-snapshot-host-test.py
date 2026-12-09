#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the actual PMC post-s2idle sampling function against a fake MMIO device."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

BASE=Path(__file__).resolve().parents[2]

PREFIX=r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
#define PMC_D3_STS_0   0xa0
#define PMC_D3_STS_1   0xa4
#define PMC_PSS        0x98
#define PMC_S0I3_TMR   0x8c
#define PMC_S0_TMR     0x90
struct pmc_dev { bool mipad2_pss_probe_allowed; };
static struct pmc_dev pmc_device;
static bool enabled;
static unsigned int reads, emits;
static const unsigned int registers[] = { PMC_D3_STS_0, PMC_D3_STS_1, PMC_PSS,
                                         PMC_S0I3_TMR, PMC_S0_TMR };
static bool trace_pmc_atom_s2idle_resume_enabled(void) { return enabled; }
static u32 pmc_reg_read(struct pmc_dev *pmc, unsigned int reg)
{
	assert(pmc == &pmc_device);
	assert(reads < sizeof(registers) / sizeof(registers[0]));
	assert(reg == registers[reads]);
	return 0xffff0000U | registers[reads++];
}
static void trace_pmc_atom_s2idle_resume(u32 d3_0, u32 d3_1, u32 pss, u32 i3, u32 s0)
{
	assert(d3_0 == (0xffff0000U | PMC_D3_STS_0));
	assert(d3_1 == (0xffff0000U | PMC_D3_STS_1));
	assert(pss == (0xffff0000U | PMC_PSS));
	assert(i3 == (0xffff0000U | PMC_S0I3_TMR));
	assert(s0 == (0xffff0000U | PMC_S0_TMR));
	emits++;
}
"""
TESTS=r"""
int main(void)
{
	enabled = true;
	pmc_s2idle_resume_snapshot();
	assert(reads == 0 && emits == 0);
	pmc_device.mipad2_pss_probe_allowed = true;
	enabled = false;
	pmc_s2idle_resume_snapshot();
	assert(reads == 0 && emits == 0);
	enabled = true;
	pmc_s2idle_resume_snapshot();
	assert(reads == 5 && emits == 1);
}
"""

class Snapshot(unittest.TestCase):
    def test_production_function_scope_and_mmio(self):
        src=(BASE/"drivers/platform/x86/pmc_atom.c").read_text()
        trace=(BASE/"include/trace/events/pmc_atom.h").read_text()
        func=re.search(r"(?ms)^static void pmc_s2idle_resume_snapshot\(void\).*?^}", src)[0]
        self.assertIn("#ifdef CONFIG_DEBUG_FS\n"+func,src)
        self.assertEqual(src.count("pmc_s2idle_resume_snapshot"),2)
        self.assertIn(".restore = pmc_s2idle_resume_snapshot,",src)
        check=re.search(r"(?ms)^static void pmc_s2idle_check\(void\).*?^}",src)[0]
        self.assertNotIn("pmc_s2idle_resume",check)
        self.assertNotIn("pmc_reg_write",func)
        self.assertIn("TRACE_EVENT(pmc_atom_s2idle_resume,",trace)
        with tempfile.TemporaryDirectory() as temp:
            p=Path(temp)/"snapshot-test.c"
            out=p.with_suffix("")
            p.write_text(PREFIX+func+TESTS)
            subprocess.run([os.environ.get("CC","cc"),"-std=c11","-O2","-Wall","-Wextra","-Werror",
                            "-fsanitize=undefined",p,"-o",out],check=True)
            subprocess.run([out],check=True)

if __name__=="__main__":
    unittest.main(verbosity=2)