import importlib.util
import os
from pathlib import Path
import tempfile
import unittest

spec=importlib.util.spec_from_file_location("r91allocate",Path(__file__).with_name("allocate-r91-witness.py"))
module=importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
allocate=module.allocate
BOOT="1d765706-6363-48d1-bc15-46bb9628f717"

class Allocate(unittest.TestCase):
    def test_only_once_per_boot(self):
        with tempfile.TemporaryDirectory() as t:
            p=Path(t)
            n=allocate(p,BOOT)
            self.assertEqual(n,p/"r91-witness"/BOOT)
            self.assertEqual(n.stat().st_mode&0o777,0o700)
            with self.assertRaises(FileExistsError):
                allocate(p,BOOT)
    def test_untrusted_parent_and_link_refused(self):
        with tempfile.TemporaryDirectory() as t, tempfile.TemporaryDirectory() as target:
            p=Path(t)
            (p/"r91-witness").symlink_to(target,target_is_directory=True)
            with self.assertRaises(OSError):
                allocate(p,BOOT)
            self.assertFalse((Path(target)/BOOT).exists())
            (p/"r91-witness").unlink()
            p.chmod(0o777)
            with self.assertRaisesRegex(ValueError,"base is not trusted"):
                allocate(p,BOOT)
    def test_malformed_or_path_traversing_boot_id(self):
        with tempfile.TemporaryDirectory() as t:
            p=Path(t)
            for bad in (BOOT.upper(), "../new", "../../"+BOOT):
                with self.subTest(bad=bad),self.assertRaises(ValueError):
                    allocate(p,bad)
            self.assertEqual(list(p.iterdir()),[])

if __name__=="__main__":
    unittest.main(verbosity=2)
