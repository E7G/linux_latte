from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import unittest

spec=spec_from_file_location("pmc_resume",Path(__file__).with_name("parse-r91-snapshot.py"))
module=module_from_spec(spec)
spec.loader.exec_module(module)
parse=module.parse
STATUS="d3_sts_0=0xfffc7fff d3_sts_1=0x00000002 pss=0x0002eeed s0i3_tmr=0x00012345 s0_tmr=0x00023456"
ENTRY="func_dis=0x00e09600 func_dis_2=0x00000009 d3_sts_0=0xfffc7fff d3_sts_1=0x00000002 pss=0x0002eeed forced_clks=0x00000000"
STAGES=[
    ("20.0","suspend_resume: dpm_suspend_noirq[2] begin"),
    ("20.005","suspend_resume: dpm_suspend_noirq[2] end"),
    ("20.010","suspend_resume: machine_suspend[1] begin"),
    ("29.810","suspend_resume: machine_suspend[1] end"),
    ("29.820","pmc_atom_s2idle_resume: "+STATUS),
    ("29.825","suspend_resume: dpm_resume_noirq[16] begin"),
    ("29.895","suspend_resume: dpm_resume_noirq[16] end"),
]
def fmt(rows,pid=1234,claimed=None):
    n=len(rows)
    return f"# entries-in-buffer/entries-written: {n}/{claimed or n} #P:4\n"+"\n".join(f"systemd-sleep-{pid} [003] ..... {x}: {p}" for x,p in rows)
class Decode(unittest.TestCase):
    def test_resume_only(self):
        w=parse(fmt(STAGES),False)
        self.assertEqual(w["waits_us"],[9_800_000])
        self.assertEqual(w["state"]["pss"],0x2eeed)
        self.assertFalse(w["entry"])
    def test_pair_two_waits(self):
        rows=STAGES[:2]+[("20.009","pmc_atom_s2idle: "+ENTRY),
              ("20.010","suspend_resume: machine_suspend[1] begin"),
              ("20.200","suspend_resume: machine_suspend[1] end"),
              ("20.209","pmc_atom_s2idle: "+ENTRY),
              ("20.210","suspend_resume: machine_suspend[1] begin")]+STAGES[3:]
        w=parse(fmt(rows),True)
        self.assertEqual(w["waits_us"],[190_000,9_600_000])
        self.assertEqual(len(w["entry"]),2)
    def test_reject_control_contamination_and_abort(self):
        invalid=[fmt(STAGES,claimed=20),fmt(STAGES[:2]+STAGES[4:]),
                 fmt(STAGES[:4]+[("29.900",STAGES[4][1])]+STAGES[5:]),
                 fmt(STAGES+[(STAGES[4])]),fmt(STAGES,pid=1),
                 fmt(STAGES[:2]+[("20.008","pmc_atom_s2idle: "+ENTRY)]+STAGES[2:])]
        for v in invalid:
            with self.subTest(summary=v[:72]), self.assertRaises(ValueError):
                parse(v,False)
if __name__=="__main__":
    unittest.main(verbosity=2)
