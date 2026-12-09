# R91 post-wait test helper (diagnostic only)

R90's interrupted serial/async crossover left no per-case data in /run.
The recovered kernel journal had eleven complete entry/exit pairs and a
final entry without an exit; it could not recover the lost hardware
receipts. See [the recovery record](https://github.com/E7G/linux_latte/pull/116#issuecomment-7543877292).

These R91 tools prepare **one** physical case, with the ordinary async
policy, the generic phase event and the new post-wait PMC event. The entry
PMC event and optional PSS probe stay off. The parser requires an actual
s2idle interval and a resume sample before device noirq resume. It does not
treat a post-wake PSS bit as an in-residency observation.

The verified lab supervisor must create a new mode-0700 root-owned directory
in the mounted root filesystem at
/var/lib/mipad2-kernel/r91-witness/<the exact current boot UUID>, and make
that directory's creation durable. The collector does not create it. Keep
the established independent recovery, signed-slot, no-idle, RTC and USB
checks. Do not invoke this collector on LPAT31, use it without an exact
validated R91 kit, or restart an outstanding attempt.

The atomically published pre-case request does not prove kernel entry. A
return record attests only that the subprocess returned and raw bytes were
preserved; it does not prove RTC attribution, residency or success.
Interrupted publication leaves an incomplete request, not a successful
result.

Offline checks, with no tablet access:

    python3 -OB fix_file/tests/mipad2-r91/test_sleep_witness.py
    python3 -OB fix_file/tests/mipad2-r91/test-parse-r91-snapshot.py
    python3 -OB fix_file/tests/mipad2-r91/test_r91_single.py

## Guarded single-case hardware witness

The optional supervisor validates the exact R91 release, boot UUID and
kernel digest, active recovery/no-idle services, USB SDP and configured
gadget, at least 50% charge, an unused RTC alarm and tracefs, and ordinary
async PM. It pins the unchanged RTC helper in fix_file/tests by digest.
An exclusive Btrfs witness directory denies a retry from the same boot.
A detached host-owned service and a separate recovery channel are required;
the tools do not install or schedule either.

[Signed source build](https://github.com/E7G/linux_latte/actions/runs/48250723155),
[isolated UEFI/LPAT31 fallback](https://github.com/E7G/linux_latte/actions/runs/48254928975),
[exact ALPM recipe](https://github.com/E7G/xiaomi-latte-flash_tools/tree/mipad2-72-r91-pmc-resume-lab-20261209),
[kernel-only package build](https://github.com/E7G/xiaomi-latte-flash_tools/actions/runs/48255275679).
These do not prove a hardware suspend. Independently verify the exact
ALPM and its module signatures and Btrfs one-shot before staging; a
bootloader fallback does not itself recover a hung suspend in progress.

Device-free checks:

    bash -n fix_file/tests/mipad2-r91/supervise-r91-single.sh
    python3 -OB fix_file/tests/mipad2-r91/test-allocate-r91-witness.py
