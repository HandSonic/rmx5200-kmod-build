#!/system/bin/sh
# Run in a root shell from the extracted GitHub artifact. No mounts or reboot.
set -eu
cd "$(dirname "$0")"
BS=/sys/kernel/batsoh
OP=/sys/devices/virtual/oplus_chg/battery
[ "$(id -u)" = 0 ] || { echo "root required" >&2; exit 1; }
[ "$(getprop ro.product.model)" = RMX5200 ] || { echo "wrong device" >&2; exit 1; }
[ "$(uname -r)" = 6.12.69-android16-6-g5fd39602326e-ab16372235-4k ] ||
	{ echo "unexpected kernel release" >&2; exit 1; }
[ ! -e "$BS" ] && [ ! -e /sys/module/batsoh ] ||
	{ echo "model already loaded" >&2; exit 1; }
sha256sum -c SHA256SUMS
original=$(cat "$OP/battery_soh")
cleanup() {
	result=$?
	trap - EXIT HUP INT TERM
	rmmod batsoh || exit 1
	[ ! -e "$BS" ] && [ ! -e /sys/module/batsoh ] || exit 1
	if [ -n "${sampler:-}" ]; then wait "$sampler" || :; fi
	echo "Module removed. Driver SOH: $(cat "$OP/battery_soh")% (before $original%)"
	exit "$result"
}
insmod ./batsoh.ko percent=75
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
if cat "$BS/battery_soh" >/dev/null 2>&1; then exit 1; fi
sh ./sample_batsoh.sh once
if printf 'invalid\n' > "$BS/sample" 2>/dev/null; then exit 1; fi
sh ./check_batsoh.sh 75
echo "Driver SOH: $(cat "$OP/battery_soh")%, separate model: $(cat "$BS/battery_soh")%"
sleep 17
if cat "$BS/battery_soh" >/dev/null 2>&1; then exit 1; fi
echo "PASS stale sample rejected"
sh ./sample_batsoh.sh run &
sampler=$!
sleep 2
sh ./check_batsoh.sh 75
sleep 16
sh ./check_batsoh.sh 75
echo "PASS continuous sampling"
