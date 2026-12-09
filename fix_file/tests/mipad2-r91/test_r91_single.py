from importlib.util import module_from_spec, spec_from_file_location
import pathlib
import tempfile
import unittest

source=pathlib.Path(__file__).with_name("collect-r91-single.py")
spec=spec_from_file_location("single",source)
single=module_from_spec(spec)
spec.loader.exec_module(single)

class SingleTrial(unittest.TestCase):
    def test_only_one_post_wake_trace_arm(self):
        self.assertEqual(single.TEST_ORDER,("post",))
        self.assertEqual(single.selected("post"),("power/suspend_resume","pmc_atom/pmc_atom_s2idle_resume"))
        for bad in ("b","d","t","pre","pss"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                single.selected(bad)

    def test_live_checkpoint_interface_can_read_after_reopen(self):
        with tempfile.TemporaryDirectory() as target:
            d=pathlib.Path(target)
            kernel="53d970678757800a2d87fa8537b97a9c04374a85c823220ceb082c0f33d72bdb"
            single.checkpoint(d,1,boot="004af737-d677-4a4f-b87d-b366e24d81f1",kernel=kernel)
            with single.Witness(d) as before:
                self.assertIsNone(before.inspect()[0]["returned"])
            single.checkpoint(d,1,row={"suspend_exit":1},raw="frozen log",trace="resume snapshot")
            with single.Witness(d) as after:
                self.assertEqual(after.inspect()[0]["returned"]["exit_code"],1)
                self.assertIn(b"resume snapshot",(d/"01-receipt.bin").read_bytes())

if __name__=="__main__":
    unittest.main(verbosity=2)
