# Mi Pad 2 7.2 combined qualification

## 2026-12-31: devguard1 physical one-shot

The locally built kernel was 7.2.15-mipad2-integrated-devguard1 from
[c763926b0](https://github.com/E7G/linux_latte/commit/c763926b0bfdcc299bf6626b15568761052615d0),
Clang 23.1.7, xiaomipad2_defconfig, LLVM=1 LLVM_IAS=1 ARCH=x86_64
LOCALVERSION=-devguard1. Its bzImage SHA-256 was
fd5f0b8f97d42e6e05577a91f65cf363113dabaa2c56f25dd7b24e598563a5e7.
The [cloud build](https://github.com/E7G/linux_latte/actions/runs/52986477240)
and [cloud UEFI trial](https://github.com/E7G/linux_latte/actions/runs/52991010750)
tested the same source under a different release suffix, not those exact bytes.

- Hardware: 37 staged module hashes matched the verified set. Signature
  enforcement was on. Nine running module source versions matched, including
  AtomISP, both sensors, DW9719, RT5659 and both CHT-WC thermal modules.
- On this firmware, TCSD, TCSC and the three ATML1000 nodes on I2C6 all
  reported status zero. One fallback FTSC1000 bound to i2c_hid_of and
  registered a direct multitouch node. Alternate panel ownership was tested
  with host fixtures, not by switching the physical panel.
- The speaker routes read Left/Right with DAC_REF selected. Control queries
  showed front OV5693 (0 degrees), rear T4KA3 (270 degrees) and lens focus.
  This checks interfaces, not touch gestures, acoustics or captured images.
- With the tablet awake and connected by USB, the 13-second thermal netlink
  observer saw zero TZ00 samples on LPAT31 and seven on devguard1 (1.919 to
  2.133 seconds apart). In five subsequent reads, TZ00 tracked SYSTEMP2
  within 9 millidegrees C, versus a constant zero on LPAT31 after return.
  This measures consistency, not absolute sensor accuracy or thermal trips.
- The trial consumed next_entry. The following normal reboot selected LPAT31.
  After removing just the trial stanza, grubenv, grub.cfg and custom.cfg
  matched their original SHA-256 values. Both boots passed the passive
  hardware audit, with no failed system units or Btrfs device errors.

This run did not test suspend or validate subsequent commits. The existing
GPO4 and intel-spi probe errors appeared on both kernels. LPAT31 remains the
physical default.

## Historical qualification (2026-11-28)

The combined candidate is kernel commit
`603f99209cba3fc41e697890f980f68873f94c52`. It includes the release module
coverage, onboard Wi-Fi/Bluetooth and touch checks, USB gadget availability
guard, and default-off PMC observation trace. The optional virtual GPIO
experiment is not included.

- [Full source build](https://github.com/E7G/linux_latte/actions/runs/46109996857):
  37 module signatures verified against the build's public certificate; a
  corrupted payload was rejected. The PMC trace is linked into vmlinux.
- [UEFI one-shot test](https://github.com/E7G/linux_latte/actions/runs/46112553508):
  exactly one candidate boot, 11 module loads under enforcement, then LPAT31.
  GRUB consumed the trial entry and kept its saved default. Firmware Secure
  Boot was not enabled for this VM.

## Build and boot-test a current candidate

Choose `dev` for development or `main` for the stable baseline. Keep
the same ref for both steps. These commands test the selected source,
not the historical commit above. They do not install anything.

```sh
gh workflow run mipad2-72-release-config.yml -R E7G/linux_latte \
  --ref dev -F full_build=true
```

Once that run publishes its artifact, pass the actual run ID and recorded
head SHA to the UEFI test:

```sh
gh workflow run mipad2-72-release-config.yml -R E7G/linux_latte \
  --ref dev -F boot_test=true \
  -f candidate_run=RUN_ID -f candidate_sha=EXACT_HEAD_SHA \
  -f fallback_run=48258475468
```

The fallback run must publish the pinned LPAT31 replay. If its artifact has
expired, dispatch the replay at the fixed tag below, wait for success,
then supply its new run ID. Do not use a moving branch for the fallback.

```sh
gh workflow run mipad2-72-daily.yml -R E7G/linux_latte \
  --ref mipad2-7.2.15-lpat31-cloud-fallback-20261209 -f variant=lpat31
```

## Physical tablet, 2026-11-28

One isolated trial booted the exact verified candidate, using the tablet's own
initramfs tooling and an unchanged LPAT31 serial-console hook. The trial
consumed `next_entry` while keeping LPAT31 in `saved_entry`. A second
reboot, with no entry armed, booted LPAT31 again and returned the GRUB
environment to the same bytes as before the trial.

On the candidate, module signature enforcement was active. The PMC event
exposed the six expected fields and was disabled by default. The physical
Wi-Fi, Bluetooth UART and FTSC1000 multitouch device were correctly
identified. USB gadget enumeration and the RT5659 speaker and internal
microphone routes were present. Nine running Wi-Fi/Bluetooth, camera, audio
and power-monitor module source versions matched the candidate. There were
no failed system units or Btrfs device errors in either postflight.

These are boot, binding, and routing checks. They do not prove Bluetooth
pairing, camera image capture, analog headset insertion, Secure Boot, or
successful system sleep/RTC wake. The root filesystem's pre-existing
USB service was not replaced by this trial; it does not prove the new
service path on a machine without a UDC. LPAT31 remains the physical default.
