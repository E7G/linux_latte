# Mi Pad 2 7.2: ACPI touchscreen and DMI fallback

The factory Windows FocalTech oem1.inf binds ACPI\FTSC1000. In the matching
DSDT, I2C6.TCSD (FTSC1000, 0x38) is visible when OSID=1 and TPID=0.
TCSE (ATML1000, 0x4b) is visible when OSID=1 and TPID=1. In Android mode
(OSID=4), TCS0 (ATML1000, 0x4a) and TCSC (FTSC0001, 0x38) are visible.
All four name GPO3 pin 77 and GPO1 pin 20. The firmware descriptions do not
prove which controller is fitted or whether it responds.

- DSDT SHA-256 (factory and 7.2 captures):
  `fe557b8b9d4b71a0d9cd443cf8a6d95e42ff6d9fb155bb1c15e9e12a78a70536`
- FocalTech INF SHA-256:
  `d760b6a9c707cd840a5fa1114eb6cbd5738a2e4d58ed995d8a4c1ff0f982312a`

In addition to the duplicate-address check, skip the Mi Pad 2 touch
fallback on a visible native TCSD or alternate panel, an unreadable status,
a missing adapter companion or an existing 0x4a/0x4b client on I2C6.
Skip only that entry before requesting the IRQ. Do not force _STA, probe
alternate addresses, or depend on which touchscreen driver binds first.

The native Windows TCSD already describes IRQ, reset and the HID address.
It must not race a second, software-described client when ACPI has not yet
created the I2C device. On the LPAT31 tablet all five FTSC/ATML nodes
report zero, the adapter points at I2C6 and i2c-FTSC1000 provides
0018:2808:509C. That case still needs the fallback. TCS3 also uses
ATML1000 and 0x4a but different pins; treat an active Atmel panel
conservatively. SYN1 (SYNP1000, 0x2c) alone does not claim these pins.

The duplicate check formerly came after the fallback IRQ request. Even
a duplicate could request an ACPI-owned GPIO, reconfigure its trigger,
or abort the board fallback before later entries (e.g. TFA9890 audio and
KTD2026 LED) were considered. Resolve the adapter and check ownership
before acquiring the fallback IRQ. The GPIO number, reset polarity,
timing, IRQ flags and I2C addresses are unchanged.

The modeled host test compiles the production match and instantiate
functions. It covers ACPI and PCI adapter lookup; an enumerated FTSC1000
whose fallback IRQ is unavailable; continuation to the next board
child; same address on another bus or different address on the same
bus; absent ACPI client; and balanced references when IRQ, adapter or
client creation fails. It does not simulate firmware, GPIO thresholds
or an actual touchscreen gesture.
