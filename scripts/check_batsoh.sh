#!/system/bin/sh
# Validate the model without mounting it over a real sysfs attribute.
set -eu
BS=/sys/kernel/batsoh
OP=/sys/devices/virtual/oplus_chg/battery
PS=/sys/class/power_supply/battery
PCT=$1
cap=$(cat "$PS/capacity")
design=$(cat "$OP/design_capacity")
fcc=$((design * PCT / 100))
rm=$((fcc * cap / 100))
qmax=$((fcc * 1043 / 1000))
check() {
	if [ "$2" != "$3" ]; then
		echo "FAIL $1: expected $3, observed $2" >&2
		exit 1
	fi
	echo "PASS $1=$2"
}
check battery_soh "$(cat "$BS/battery_soh")" "$PCT"
check battery_fcc "$(cat "$BS/battery_fcc")" "$fcc"
check battery_qmax "$(cat "$BS/battery_qmax")" "$qmax"
check battery_rm "$(cat "$BS/battery_rm")" "$rm"
check charge_counter "$(cat "$BS/charge_counter")" "$((rm*1000))"
check charge_full "$(cat "$BS/charge_full")" "$((fcc*1000))"
log=$(cat "$BS/battery_log_content")
awk -F, -v pct="$PCT" -v f="$fcc" -v q="$qmax" -v r="$rm" '
	NR==1 { for (i=1;i<=NF;i++) field[$i]=i; next }
	NR==2 {
		ok=($(field["batt_qmax"])==q && $(field["batt_soh"])==pct &&
		    $(field["batt_rm"])==r && $(field["batt_fcc"])==f)
	}
	END {exit !ok}' "$OP/battery_log_head" - <<EOF
$log
EOF
echo "PASS battery_log_content"
check bcc_parms "$(awk -F, 'NF==19{print $4+$5}' "$BS/bcc_parms")" "$qmax"
check uevent_counter "$(awk -F= '$1=="POWER_SUPPLY_CHARGE_COUNTER"{print $2}' "$BS/uevent")" "$((rm*1000))"
check uevent_full "$(awk -F= '$1=="POWER_SUPPLY_CHARGE_FULL"{print $2}' "$BS/uevent")" "$((fcc*1000))"
check uevent_design "$(awk -F= '$1=="POWER_SUPPLY_CHARGE_FULL_DESIGN"{print $2}' "$BS/uevent")" "$(cat "$PS/charge_full_design")"
check stable_capacity "$(cat "$PS/capacity")" "$cap"
echo "PASS nine model attributes at $cap% capacity"
