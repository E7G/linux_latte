#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Manually requested diagnostic. Leaves the ordinary RTC test's gates unchanged.
set -Eeuo pipefail
umask 077
export LC_ALL=C

if [[ $# -lt 1 || $# -gt 2 || $1 == --help ]]; then
    printf 'Usage: sudo %s NEW_OUTPUT_DIRECTORY [seconds: 3-300]\n' "$0" >&2
    exit 2
fi
[[ $EUID == 0 ]]
seconds=${2:-12}
[[ $seconds =~ ^[1-9][0-9]{0,2}$ ]] && ((seconds >= 3 && seconds <= 300))
release=$(uname -r)
boot=$(< /proc/sys/kernel/random/boot_id)
[[ $release == 7.2.15-mipad2-integrated-* ]]
[[ $(< /sys/class/dmi/id/sys_vendor) == 'Xiaomi Inc' &&
   $(< /sys/class/dmi/id/product_name) == Mipad2 &&
   $(< /sys/power/mem_sleep) == '[s2idle]' ]]
tr=/sys/kernel/tracing
[[ $(findmnt -rn -o FSTYPE --mountpoint "$tr") == tracefs &&
   $(< "$tr/current_tracer") == nop && $(< "$tr/events/enable") == 0 &&
   $(< /sys/power/pm_debug_messages) == 0 ]]
exec 8>/run/lock/mipad2-rtc-pm1-capture.lock
flock -n 8
# Profile counters are keyed by event name, not by group.
if grep -Eq '^[[:space:]]*(pm1_read|fixed_any|rtc_disable)[[:space:]]' "$tr/kprobe_profile"; then
    printf 'A PM1 probe name is already in use; left untouched\n' >&2
    exit 3
fi
capture=$(tr -d - < /proc/sys/kernel/random/uuid)
[[ $capture =~ ^[a-f0-9]{32}$ ]]
group=mp2pm1_$capture
instance="$tr/instances/$group"
[[ ! -e "$tr/events/$group" && ! -e "$instance" ]]
script=$(dirname -- "$(realpath -e -- "$0")")/mipad2-suspend-test.sh
[[ -f $script && ! -L $script ]]
mkdir -m 700 -- "$1"
out=$(realpath -e -- "$1")
cursor=$(journalctl -b -k -n 1 --show-cursor --no-pager -o cat | sed -n 's/^-- cursor: //p')
[[ -n $cursor ]]

owned=()
opened=0
finish() {
    local rc=$? event
    trap - EXIT
    if ((opened)); then
        printf '0\n' > "$instance/tracing_on" || rc=81
        cat "$instance/trace" > "$out/trace.log" || rc=82
        cat "$instance"/per_cpu/cpu*/stats > "$out/trace-stats.log" || rc=83
        awk '$1 ~ /^(pm1_read|fixed_any|rtc_disable)$/ {print}' \
            "$tr/kprobe_profile" > "$out/pm1-profile.txt" || rc=84
        rmdir -- "$instance" || rc=85
    fi
    for event in "${owned[@]}"; do
        printf -- '-:%s/%s\n' "$group" "$event" >> "$tr/kprobe_events" || rc=86
    done
    if [[ -e "$instance" || -e "$tr/events/$group" ||
          $(< /proc/sys/kernel/random/boot_id) != "$boot" ||
          $(< /sys/power/pm_debug_messages) != 0 ]]; then
        rc=87
    fi
    { uname -r; cat /proc/sys/kernel/random/boot_id; } > "$out/postflight.txt"
    journalctl -b -k --after-cursor="$cursor" -o short-monotonic --no-pager > "$out/kernel.log" || rc=88
    printf 'RESULT_MODE=rtc\nRESULT_EXIT=%s\n' "$rc" > "$out/result.txt"
    exit "$rc"
}
trap finish EXIT
trap 'exit 90' HUP INT TERM
mkdir -- "$instance"
opened=1
printf '0\n' > "$instance/tracing_on"
printf '128\n' > "$instance/buffer_size_kb"
printf 'boot\n' > "$instance/trace_clock"
grep -Fq '[boot]' "$instance/trace_clock"
add_probe() {
    local event=$1 definition=$2 filter=$3
    printf 'r:%s/%s %s\n' "$group" "$event" "$definition" >> "$tr/kprobe_events"
    owned+=("$event")
    local dir="$instance/events/$group/$event"
    if [[ -n $filter ]]; then printf '%s\n' "$filter" > "$dir/filter"; fi
    printf '1\n' > "$dir/enable"
}
# Observe only output values of existing ACPI reads; no extra PM1 register reads.
add_probe pm1_read 'acpi_hw_register_read reg_id=$arg1:u16 word=+0($arg2):x32 ret=$retval:u32' \
    '(reg_id == 1 || reg_id == 2) && ret == 0'
add_probe fixed_any 'acpi_any_fixed_event_status_set found=$retval:u32' ''
add_probe rtc_disable 'acpi_disable_event id=$arg1:u32 ret=$retval:u32' 'id == 4'
for event in power/suspend_resume rtc/rtc_set_alarm rtc/rtc_timer_enqueue rtc/rtc_timer_fired; do
    printf '1\n' > "$instance/events/$event/enable"
done
printf 'irq == 8 || irq == 9\n' > "$instance/events/irq/irq_handler_entry/filter"
printf '1\n' > "$instance/events/irq/irq_handler_entry/enable"
if [[ -w "$instance/events/pmc_atom/pmc_atom_s2idle/enable" ]]; then
    printf '1\n' > "$instance/events/pmc_atom/pmc_atom_s2idle/enable"
fi
{
    printf 'BEGIN mode=rtc release=%s boot=%s\n' "$release" "$boot"
    printf 'INFO PMC trace capture: %s\n' "$capture"
    printf '1\n' > "$instance/tracing_on"
    printf 'mipad2-pmc:%s:begin\n' "$capture" > "$instance/trace_marker"
    rc=0
    sh "$script" "$seconds" || rc=$?
    printf 'mipad2-pmc:%s:end\n' "$capture" > "$instance/trace_marker"
} > "$out/run.log" 2>&1
exit "$rc"
