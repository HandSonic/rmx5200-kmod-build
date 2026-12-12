#!/system/bin/sh
# Feed a complete frame to the independent model. No writes to battery controls.
set -eu
OP=/sys/devices/virtual/oplus_chg/battery
PS=/sys/class/power_supply/battery
BS=/sys/kernel/batsoh
case "${1:-once}" in
	once|run) ;;
	*) echo "usage: sh $0 [once|run]" >&2; exit 2 ;;
esac
[ -w "$BS/sample" ] || { echo 'batsoh is not loaded or not writable' >&2; exit 1; }
design=$(cat "$OP/design_capacity")
head=$(cat "$OP/battery_log_head")
exec 6< "$OP/battery_qmax" 7< "$OP/battery_log_content" 8< "$OP/bcc_parms" 9< "$PS/uevent"
while [ -w "$BS/sample" ]; do
	qmax=$(cat /proc/self/fd/6 6<&6)
	log=$(cat /proc/self/fd/7 7<&7)
	bcc=$(cat /proc/self/fd/8 8<&8)
	event=$(cat /proc/self/fd/9 9<&9)
	printf '%s\n%s\n%s\n%s\n%s\n%s\n' "$design" "$qmax" "$head" "$log" "$bcc" "$event" > "$BS/sample"
	[ "${1:-once}" = run ] || exit 0
	sleep 5
done
