#!/usr/bin/env bash
set -Eeuo pipefail
umask 077
root=$1
boot=$2
release=$3
kernel_sha=$4
[[ $release == 7.2.15-mipad2-integrated-r91 && $kernel_sha =~ ^[a-f0-9]{64}$ ]]
[[ $root =~ ^/run/mipad2-pm1-shipping\.[A-Za-z0-9]{8}$ ]]
[[ $EUID == 0 && ! -L $root && $(stat -c '%u:%a' -- "$root") == 0:700 ]]
[[ -f $root/mipad2-suspend-test.sh && ! -L $root/mipad2-suspend-test.sh ]]
printf '%s  %s\n' e9ae41df698f120b8395f5ae5827b31003ba030e425300c01987af79d95b4fca "$root/mipad2-suspend-test.sh" | sha256sum -c --status -
[[ $(uname -r) == "$release" &&
    $(< /proc/sys/kernel/random/boot_id) == "$boot" ]]
python3 -B "$root/collect-r91-single.py" --verify-live "$release" "$boot" "$kernel_sha"
exec 7>/run/lock/mipad2-rtc-perf-witness.lock
flock -n 7
param=/sys/module/pmc_atom/parameters/mipad2_pss_read_probe
[[ $(< "$param") == N && $(< /sys/module/module/parameters/sig_enforce) == Y ]]
[[ $(< /sys/class/power_supply/bq25890-charger-0/usb_type) == *'[SDP]'* ]]
camera_graph_present() {
    [[ $(readlink -e -- /sys/bus/i2c/devices/i2c-INT33BE:00/driver) == /sys/bus/i2c/drivers/ov5693 &&
       $(readlink -e -- /sys/bus/i2c/devices/i2c-TOSB0001:01/driver) == /sys/bus/i2c/drivers/t4ka3 ]]
}
camera_graph_present
[[ $(< /sys/class/udc/dwc3.0.auto/state) == configured ]]
svc=mipad2-test-no-idle.service
systemctl is-active --quiet "$svc"
systemctl show "$svc" -p ExecStart --value | grep -Fq -- '--why=MiPad2-test-no-idle'
[[ $(< /sys/class/power_supply/bq25890-charger-0/online) == 1 &&
   $(< /sys/class/power_supply/bq27520-0/capacity) -ge 50 ]]
[[ -z $(< /sys/class/rtc/rtc0/wakealarm) && ! -e /var/lib/pacman/db.lck ]]
[[ $(systemctl is-system-running) == running ]]
if systemctl is-active --quiet waydroid-container.service; then exit 31; fi
if ps -u user -o comm= | grep -Eq '^[[:space:]]*(brave|firefox|chromium|chrome|snapshot|mpv|qemu[^ ]*|libreoffice|gedit|kate|code|foot|konsole|wezterm[^ ]*|wireshark)[[:space:]]*$'; then exit 32; fi
if fuser -s /dev/video0 /dev/media0; then exit 33; else [[ "$?" == 1 ]]; fi
finish() {
    local rc=$?
    trap - EXIT
    local own="/sys/kernel/tracing/instances/$(basename "$root")"
    if [[ -d "$own" ]]; then printf '0\n' > "$own/tracing_on" && rmdir -- "$own" || rc=90; fi
    if [[ $(< /proc/sys/kernel/random/boot_id) == "$boot" && $(< "$param") == Y ]]; then
        printf 'N\n' > "$param" || rc=90
    fi
    [[ $(< "$param") == N ]] || rc=90
    camera_graph_present || rc=92
    [[ $(< /sys/class/udc/dwc3.0.auto/state) == configured ]] || rc=92
    systemctl start "$svc" || rc=91
    [[ $(< /proc/sys/kernel/random/boot_id) == "$boot" &&
       -z $(ls -A /sys/kernel/tracing/instances) &&
       $(< /sys/kernel/tracing/events/enable) == 0 &&
       $(< /sys/power/pm_debug_messages) == 0 &&
       -z $(< /sys/class/rtc/rtc0/wakealarm) ]] || rc=92
    printf 'SUPERVISOR_EXIT=%s\nINHIBITOR=%s\n' "$rc" "$(systemctl is-active "$svc" || true)" > "$root/supervisor.pending"
    mv -T -- "$root/supervisor.pending" "$root/supervisor.status"
    exit "$rc"
}
trap finish EXIT
trap 'exit 93' HUP INT TERM
[[ -z $(ls -A /sys/kernel/tracing/instances) &&
    $(< /sys/kernel/tracing/events/enable) == 0 &&
    $(< /sys/power/pm_debug_messages) == 0 ]]
[[ $(< /sys/class/dmi/id/product_name) == Mipad2 &&
   $(findmnt -rn -o FSTYPE --mountpoint /sys/kernel/tracing) == tracefs ]]
[[ $(< /sys/power/pm_async) == 1 ]]
durable=$(python3 -B "$root/allocate-r91-witness.py" "$boot")
[[ "$durable" == "/var/lib/mipad2-kernel/r91-witness/$boot" ]]
printf 'PERSISTENT_WITNESS_PATH=%s\n' "$durable"
systemctl stop "$svc"
python3 -B "$root/collect-r91-single.py" "$root" "$release" "$boot" "$kernel_sha" "$durable"
