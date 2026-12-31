#!/usr/bin/env python3
"""Run the production camera-smoke controls/stream gates against fake commands."""
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile
import unittest

root=Path(__file__).resolve().parents[2]
script=(root/"fix_file/tests/mipad2-hardware-smoke.sh").read_text()
controls=script.split("# BEGIN MIPAD2_CAMERA_DETAILS\n",1)[1].split("# END MIPAD2_CAMERA_DETAILS\n",1)[0]
shim=r'''
#!/bin/sh
set -u
fail=0
miss() { printf 'MISS %s\n' "$1"; fail=1; }
optional() { printf 'INFO %s\n' "$1"; }
media_node=$MEDIA_NODE
video_node=$VIDEO_NODE
vcm_node=$VCM_NODE
t4ka3_node=$T4KA3_NODE
ov5693_node=$OV5693_NODE
'''
execute=r'''
mipad2_camera_details
mipad2_camera_streams || fail=1
exit "$fail"
'''
fake_v4l2=r'''
#!/bin/sh
set -eu
printf 'v4l2 %s\n' "$*" >> "$LOG_PATH"
case "$*" in
    *--list-ctrls)
        case "$2" in
          "$VCM_NODE")
            [ "$FOCUS" = good ] || exit 1
            printf '  focus_absolute 0x009a090a (int) : min=0 max=1023 value=240\n';;
          "$T4KA3_NODE")
            printf '  camera_orientation 0x009a0922 (menu) : value=%s (Back)\n' "$REAR_FACE"
            printf '  camera_sensor_rotation 0x009a0923 (int) : value=%s\n' "$ROTATION";;
          "$OV5693_NODE")
            [ "$FRONT_READ" = good ] || exit 1
            printf '  camera_orientation 0x009a0922 (menu) : value=%s (Front)\n' "$FRONT_FACE"
            printf '  %s 0x009a0923 (int) : min=0 max=0 default=0 value=%s flags=read-only\n' \
                "$FRONT_KEY" "$FRONT_ROTATION"
            printf '%s\n' "$EXTRA";;
          *) exit 25;;
        esac;;
    *--set-input=0|*--set-input=1) ;;
    *--stream-to=*)
        for arg do case "$arg" in --stream-to=*) output="${arg#--stream-to=}";; esac; done
        dir=$(dirname -- "$output")
        test "$(dirname -- "$dir")" = "$TMPDIR"
        test "$(stat -c '%a' "$dir")" = 700
        printf 'synthetic test output\n' > "$output"
        [ "$STREAM_FAIL" = none ] ;;
    *) exit 24;;
esac
'''
fake_media=r'''
#!/bin/sh
set -eu
printf 'media %s\n' "$*" >> "$LOG_PATH"
[ "$*" = "-d $MEDIA_NODE -p" ]
echo '- entity 13: t4ka3 6-0037 (1 pad, 1 link, 0 routes)'
echo "             device node name $T4KA3_NODE"
echo "       <- '$GRAPH_FRONT 6-0036':0 [ENABLED]"
echo "- entity 15: $GRAPH_FRONT 6-0036 (1 pad, 1 link, 0 routes)"
echo "             device node name $GRAPH_NODE"
'''


@unittest.skipUnless(shutil.which("timeout"), "timeout required")
class CameraAuditTest(unittest.TestCase):
    def run_smoke(self, **updates):
        with tempfile.TemporaryDirectory(prefix="mipad2-passive-audit-") as folder:
            folder=Path(folder)
            tool_dir=folder/"bin"
            tool_dir.mkdir()
            scratch=folder/"scratch"
            scratch.mkdir()
            log=folder/"commands"
            for name, contents in (("v4l2-ctl",fake_v4l2),("media-ctl",fake_media)):
                tool=tool_dir/name
                tool.write_text(contents.lstrip())
                tool.chmod(stat.S_IRWXU)
            env=dict(os.environ, PATH=f"{tool_dir}:{os.environ['PATH']}", TMPDIR=str(scratch),
                     LOG_PATH=str(log), MEDIA_NODE="/stub/media", VIDEO_NODE="/stub/video",
                     VCM_NODE="/stub/vcm", T4KA3_NODE="/stub/sensor", FOCUS="good",
                     OV5693_NODE="/stub/front", FRONT_READ="good", FRONT_KEY="camera_sensor_rotation",
                     REAR_FACE="1", FRONT_FACE="0", FRONT_ROTATION="0", EXTRA="",
                     GRAPH_FRONT="ov5693", GRAPH_NODE="/stub/front",
                     ROTATION="270", STREAM_FAIL="none", MIPAD2_QUERY_CAMERA_CONTROLS="0",
                     MIPAD2_ACTIVE_CAMERA_TEST="0")
            env.update(updates)
            result=subprocess.run(["sh","-c",shim+controls+execute], env=env,
                                  text=True, capture_output=True, check=False)
            calls=log.read_text().splitlines() if log.exists() else []
            self.assertEqual(list(scratch.iterdir()),[],result.stderr)
            return result,calls

    def test_default_and_non_opt_in_values_do_not_call_camera_tools(self):
        for value in ("0","yes",""):
            outcome,calls=self.run_smoke(MIPAD2_QUERY_CAMERA_CONTROLS=value)
            self.assertEqual(outcome.returncode,0,outcome.stderr)
            self.assertEqual(calls,[])
            self.assertIn("camera nodes only",outcome.stdout)

    def test_live_query_checks_both_sensors_and_never_streams(self):
        outcome,calls=self.run_smoke(MIPAD2_QUERY_CAMERA_CONTROLS="1")
        self.assertEqual(outcome.returncode,0,outcome.stderr)
        self.assertEqual(calls,["v4l2 -d /stub/vcm --list-ctrls",
                                "v4l2 -d /stub/sensor --list-ctrls",
                                "v4l2 -d /stub/front --list-ctrls",
                                "media -d /stub/media -p"])
        self.assertIn("rotation metadata 270 degrees",outcome.stdout)
        self.assertIn("OV5693 rotation metadata 0 degrees", outcome.stdout)

    def test_front_back_and_graph_are_not_interchangeable(self):
        for change in (dict(FRONT_READ="failed"), dict(FRONT_ROTATION="270"),
                       dict(FRONT_ROTATION="00"), dict(FRONT_KEY="other_camera_sensor_rotation"),
                       dict(EXTRA="camera_orientation 0x009a0922 (menu) : value=1"),
                       dict(REAR_FACE="0"), dict(FRONT_FACE="1"), dict(FRONT_FACE="10"),
                       dict(GRAPH_FRONT="ov56930"), dict(GRAPH_NODE="/stub/sensor"),
                       dict(OV5693_NODE="")):
            with self.subTest(change=change):
                result, calls = self.run_smoke(MIPAD2_QUERY_CAMERA_CONTROLS="1", **change)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("MISS", result.stdout)
                self.assertFalse(any("--stream" in c for c in calls))

    def test_live_query_errors_are_not_reported_as_pass(self):
        for change, expected in ((dict(FOCUS="unreadable"), "FOCUS_ABSOLUTE"),
                                 (dict(ROTATION="2700"),"T4KA3 rotation metadata")):
            outcome,_=self.run_smoke(MIPAD2_QUERY_CAMERA_CONTROLS="1",**change)
            self.assertEqual(outcome.returncode,1,outcome.stderr)
            self.assertIn("MISS",outcome.stdout)
            self.assertIn(expected,outcome.stdout)

    def test_stream_opt_in_keeps_two_directions_and_removes_private_data(self):
        for value in ("none","fail"):
            outcome,calls=self.run_smoke(MIPAD2_ACTIVE_CAMERA_TEST="1",STREAM_FAIL=value)
            self.assertEqual(outcome.returncode,0 if value=="none" else 1,outcome.stderr)
            self.assertEqual(sum("--set-input=" in call for call in calls),2)
            paths=[call.split("--stream-to=",1)[1] for call in calls if "--stream-to=" in call]
            self.assertEqual([Path(p).name for p in paths],["input-0.raw","input-1.raw"])
            self.assertEqual(len({Path(p).parent for p in paths}),1)


if __name__=="__main__":
    unittest.main()
