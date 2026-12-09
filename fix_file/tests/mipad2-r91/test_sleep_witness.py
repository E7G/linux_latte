import hashlib
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from sleep_witness import Witness


BOOT="004af737-d677-4a4f-b87d-b366e24d81f1"
RELEASE="7.2.15-mipad2-integrated-r90"
KERNEL="53d970678757800a2d87fa8537b97a9c04374a85c823220ceb082c0f33d72bdb"


class TestWitness(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.d=Path(tmp.name)

    def requested(self,w,case=1,boot_id=BOOT):
        w.request(case,boot_id=boot_id,release=RELEASE,kernel_sha256=KERNEL,arm="async")

    def test_reopen_completed_cases(self):
        with Witness(self.d) as w:
            self.requested(w)
            w.returned(1,receipt=b"S0i3=0",exit_code=1)
            self.requested(w,2)
        with Witness(self.d) as w:
            rows=w.inspect()
        self.assertEqual(len(rows),2)
        self.assertEqual(rows[0]["returned"]["receipt_sha256"],hashlib.sha256(b"S0i3=0").hexdigest())
        self.assertEqual(rows[0]["returned"]["exit_code"],1)
        self.assertIsNone(rows[1]["returned"])

    def test_torn_temp_file_does_not_become_qualified(self):
        with Witness(self.d) as w:
            self.requested(w)
        pending=self.d/".w-forced-reset.pending"
        pending.write_bytes(b'{"truncated"')
        with Witness(self.d) as w:
            self.assertIsNone(w.inspect()[0]["returned"])
            with self.assertRaises(ValueError):
                self.requested(w,2)

    def test_failure_between_payload_and_return_files(self):
        os_link=os.link
        def fail_if_return(a,b,**kw):
            if b=="01-returned.json":
                raise OSError("simulated power loss")
            return os_link(a,b,**kw)
        with Witness(self.d) as w:
            self.requested(w)
            with patch("sleep_witness.os.link",side_effect=fail_if_return),self.assertRaises(OSError):
                w.returned(1,receipt=b"data",exit_code=0)
        self.assertTrue((self.d/"01-receipt.bin").exists())
        with Witness(self.d) as w:
            self.assertIsNone(w.inspect()[0]["returned"])

    def test_cross_boot_duplicate_and_corruption(self):
        with Witness(self.d) as w:
            self.requested(w)
            with self.assertRaises(ValueError):
                self.requested(w)
            w.returned(1,receipt=b"first observation",exit_code=0)
            with self.assertRaises(ValueError):
                self.requested(w,2,"12b838de-532a-4ced-8cf9-ad50a57f95c7")
            (self.d/"01-receipt.bin").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError,"evidence"):
                w.inspect()

    def test_symlink_and_public_directory_not_accepted(self):
        (self.d/"01-requested.json").symlink_to("/dev/null")
        with Witness(self.d) as w, self.assertRaises(OSError):
            w.inspect()
        self.d.chmod(0o755)
        with self.assertRaises(ValueError), Witness(self.d):
            pass


if __name__=="__main__":
    unittest.main(verbosity=2)
