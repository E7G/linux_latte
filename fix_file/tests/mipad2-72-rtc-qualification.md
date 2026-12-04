# Mi Pad 2 7.2: RTC wake validation

The regression test calls the [logind suspend method](https://www.freedesktop.org/software/systemd/man/latest/org.freedesktop.login1.html) with the root inhibitor-check flag. A systemctl client precheck previously refused to send a request when the tablet's desktop, USB serial and SSH sessions were all open. This change still refuses an active sleep blocker, including weak blockers. It does not add a persistent sleep policy, enable automatic suspend, or change any kernel code.

## Physical observations, 2026-12-02

Same board, connected to computer USB (SDP). The named test-only blocker was temporarily suspended by the test coordinator and restored after each cycle; no other inhibitor was bypassed. The RTC was empty before each diagnostic. The negative control kept the blocker alive and logind rejected the request, with no suspend entry. An awake six-second alarm first demonstrated that the fixed-event counter can increment on this board.

| Verified observation | LPAT31 reference | Exact R34 kernel |
|---|---|---|
| PM device callbacks and return with `pm_test=devices` | Pass | Pass |
| `s2idle` entry and same-boot return, 12-second alarm request | Observed | Observed |
| Measured PMC S0i3 delta | 10,293,344 µs | 10,122,336 µs |
| Shared wake IRQ | 9 | 9 |
| ACPI RTC fixed-event delta | 1 | **0** |
| INT0002 virtual PME child delta | 0 | 0 |
| Strict RTC attribution gate | Pass | **Not passed** |

R34 uses the exact kernel from [the package qualification](https://github.com/E7G/xiaomi-latte-flash_tools/actions/runs/46856952387), SHA-256 `f386065feae5a26da6315fb581ef5a4ae803f2c214aabe9b57b8dfd04485e389`. After the R34 test, the normal reboot returned to LPAT31 and the GRUB environment and menu were verified byte-for-byte. The strict result is not relaxed based on timing, IRQ 9 or residency alone: IRQ 9 is shared. The difference calls for paired RTC/ACPI event tracing, not a kernel change based on an unverified cause.

These tests do not establish power-button, USB or charger wake, repeatability, power-off or standby-current performance.

## Before taking a wake attribution: inventory the PME registration

On the Xiaomi Mi Pad 2 running 7.2, the following read-only check reports the
firmware devices, bound drivers and the actual interrupt handlers:

```sh
sudo python3 -B fix_file/tests/mipad2-pme-inventory.py
```

The existing firmware exposes both GPED and GPO4. An AML status of zero for
GPED does not rule out a Linux binding. `gped-sci-registered` means the
INT0002 driver and pin-2 event were observed along with the ACPI and INT0002
actions on the shared SCI; it does **not** prove a PME wake. Likewise, a bound
GPO4, a GSI 108 action or a wake flag alone does not establish delivery. The
GPED child Linux IRQ is discovered rather than hard-coded. A missing or
unrecognized wake flag is reported as null, not disabled.

Capture before and after only if the boot ID matches, and keep independent
RTC/PM1 evidence when attributing a shared IRQ. This check itself does not
suspend, arm the RTC or change any device's wake policy.
