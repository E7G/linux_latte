# Mi Pad 2 7.2 BQ2589x source classification

The issue is charger identification and notifications, not the battery charge
policy. On LPAT31, the built-in driver's `model_name` reported BQ25890. On the
computer's USB port it reported SDP and a 500000 uA input limit; the fuel gauge
and UPower reported net battery discharge. The charger's internal charge-phase
status was simultaneously Charging. These are different measurements: an
online port can supply some system load without charging the cell.

## Reference behavior

- TI [BQ25890/BQ25892](https://www.ti.com/lit/ds/symlink/bq25890.pdf),
  REG0B and table 9-3, and [BQ25895](https://www.ti.com/lit/ds/symlink/bq25895.pdf),
  REG0B: status 5 is an unknown adapter with a 500 mA initial limit, and
  status 6 is a non-standard divider. Neither is a confirmed BC1.2 DCP.
  Status 4 remains DCP because the chip identified a high-voltage DCP; that
  classification does not request a different VBUS voltage.
- The [factory Android charger driver](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/78fbd35b6c73ee51129d690c4306f320e40a1401/drivers/power/bq2589x_charger.c#L1748-L1828)
  also distinguishes unknown and non-standard inputs from confirmed DCP
  internally. Its legacy type is DCP for those cases, but its cable event
  gives them the SDP current, not the confirmed DCP current. Linux reports
  `USB_TYPE_UNKNOWN` instead of preserving the misleading DCP label. The
  supplier property path for BQ25892 and the conservative BQ25896 reporting
  are unchanged.
- TI documents a source-detected IRQ separately from power-good. Decode
  VBUS type, charging state, power-good and minimum-system-voltage state
  from the same REG0B read in the IRQ snapshot. A type-only change now
  reaches `power_supply_changed()` even with unchanged power-good. A
  transition between two codes with the same exported type does not emit
  an extra event. The live `usb_type` read still propagates I2C failures.

The change does not program USB detection, input current, charge voltage,
charge current or battery termination settings. HiZ restoration and ADC
rate changes on real online/offline transitions retain their prior behavior.

## Qualification

The host test compiles the production decoder, live getter, state read and
IRQ handler. It covers all 256 REG0B byte values on each of the four chip
variants, all 64 type transitions per variant with PG and charging fixed,
I2C read and write errors, and cable/forced-HiZ ADC transitions. The CI job
also compiles the built-in object with the Mi Pad 2 x86 config.

Physical acceptance still needs a one-shot boot of a signed 7.2 build and
selected sources: the existing PC SDP, a known dedicated supply, and an
adapter independently known to report an unknown/non-standard class. Compare
reported type, input limit, UPower state and power-supply uevents on connect
and disconnect. A physical change of type without PG dropping is not assumed
to be reproducible by moving cables; that path is covered by the host test.
Do not infer measured adapter capability from the charger type alone.

## Independent REG0C fault follow-up

TI [BQ25890/92](https://www.ti.com/lit/ds/symlink/bq25890.pdf),
[BQ25895](https://www.ti.com/lit/ds/symlink/bq25895.pdf) and
[BQ25896](https://www.ti.com/lit/ds/symlink/bq25896.pdf) specify two
successive fault-register reads: the first acknowledges historical
latches; the second returns current faults. NTC is always live, and
REG0C does not support a burst. The
[Mi Pad 2 Android driver](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/78fbd35b6c73ee51129d690c4306f320e40a1401/drivers/power/bq2589x_charger.c#L1947-L1957)
also performs two separate reads.

The old per-field Linux reads acknowledged the same register multiple
times and could mix historical boost, current battery and newer
temperature states. The follow-up decodes all four fault fields from
one live byte, retains the existing BQ25895 NTC normalization, and logs
changed historical flags without showing them as present health faults.
A consumed historical event is treated as a handled IRQ even if the
live state stays unchanged or the second read fails. A failed refresh
does not publish a partial state. REG0C is precious to prevent generic
debugfs dumps from clearing historical flags on their own.

The modeled tests check both consecutive reads, all 256 live fault
values on each variant, NTC-only and historical-only transitions,
first/second I2C failures, and no writes to charger thresholds. There
is no intentional hardware fault injection or physical qualification
of the follow-up.

## Independent system sleep follow-up

The TI data sheet's battery-monitor section notes that its automatic
once-per-second conversion can increase quiescent current. The driver
normally enables continuous conversion only with power-good and without
HiZ, but previously a suspend-time IRQ could undo the pause and resume
checked only power-good. Resume also wrote the shared state during a
multi-read transaction, and could expose a partially refreshed snapshot
if any later I2C operation failed.

Serialize the ADC pause, HiZ request and status changes. A cable IRQ
while suspended must not restart periodic conversion. On resume, apply the
existing online/HiZ policy to a fresh snapshot; if the cable was replugged,
reapply an outstanding user-requested HiZ before restarting the ADC.
If the read or write fails, preserve the prior snapshot and finish the
restore on the next successful status refresh, even if the status bytes
are identical. Do not change charge limits or the ADC one-shot API.

The host test also drives the real suspend/resume callbacks with modeled
I2C failures and cable IRQs, checks the ADC and HiZ writes, and rejects
duplicate or premature change notifications. This is not a hardware power
or sleep result. Measure actual wake, charger state and PMC residency
on a separately authorized RTC suspend cycle before promoting the follow-up.

## Combined hardware candidate prerequisite

The combined source keeps the historical REG0C interrupt acknowledgement
independent of whether a new state can be read or published. A failed live
fault read during resume leaves the restore pending; an unchanged snapshot
on the next successful IRQ still retries the ADC and any requested HiZ.
No intermediate state is published. The host fixture calls the production
resume/IRQ paths with and without HiZ and checks both clear-on-read events,
no premature ADC/notification, an unchanged final status, and an idle IRQ
after recovery. This test does not exercise physical I2C or system sleep.

## ADC read failures and the system sleep pause

The earlier IRQ tests covered continuous conversion, not one-shot requests
from the power-supply getter. Without external power or in HiZ, that getter
used to ignore both the conversion-start write result and the completion
poll result. It could then return an old register value as a successful
voltage, charge-current or temperature sample. It could also initiate a new
one-shot while the ADC was paused for system sleep.

The getter now reports ENODATA for these three properties if the one-shot
fails, or the sampler is paused or still awaiting resume recovery. The
power-supply uevent code skips that unavailable field rather than losing
the entire event. The completion poll stays outside the state mutex. No
sampling interval, charge limit, status decoding or fault policy changes.

The host fixture executes the production getter across all four chip
variants, three properties and three power modes (offline, online, HiZ).
It checks failed starts, failed polling reads, timeouts, suspend and failed
resume followed by recovery. The register bank and conversions are modeled;
the driver's actual lookup tables are used. This does not demonstrate an
actual fault on a tablet or measure battery life.

## Charge-current reporting across a COOL transition

Use the NTC status copied under the state lock, as the status and health
properties already do. Re-reading the shared state after the ICHG register
read raced an IRQ updating it. This only changes the reported current
limit, not the charger settings. It does not make multiple hardware
registers atomic.

The host fixture fires an IRQ during the ICHG read, entering or leaving
COOL with each JEITA_ISET value on all four variants. The current read
must use its initial snapshot; the next one must see the transition.
For ICHG code 32 the values are 2048000 uA normally and 1024000 or
409600 uA in COOL. No temperature or current is forced on hardware.
