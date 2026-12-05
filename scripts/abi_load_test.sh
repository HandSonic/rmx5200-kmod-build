#!/system/bin/sh
# 临时验收：加载 CI 产物，记录内核返回值，完成后卸载。
# 用法: sh abi_load_test.sh /sdcard/Download/DSH-Go/abi-test/cvchg.ko [uv2800.ko]
set -u

DIR=$(dirname "$0")
STAMP=$(date '+%Y%m%d-%H%M%S')
LOG="$DIR/abi-load-$STAMP.log"

for KO in "$@"; do
	[ -f "$KO" ] || { echo "找不到 $KO" | tee -a "$LOG"; continue; }
	echo "===== $(basename "$KO") =====" | tee -a "$LOG"
	echo "sha256: $(sha256sum "$KO" | cut -d' ' -f1)" | tee -a "$LOG"
	modinfo "$KO" 2>&1 | grep -E '^(name|vermagic|license):' | tee -a "$LOG"

	echo "--- insmod ---" | tee -a "$LOG"
	OUT=$(insmod "$KO" 2>&1)
	RC=$?
	printf 'rc=%s output=%s\n' "$RC" "$OUT" | tee -a "$LOG"

	BASE=$(basename "$KO" .ko)
	if [ "$RC" = "0" ]; then
		echo "--- 已加载，读取参数/状态 ---" | tee -a "$LOG"
		ls -l "/sys/module/$BASE/parameters" 2>/dev/null | head -12 | tee -a "$LOG"
		rmmod "$BASE" 2>&1 | tee -a "$LOG"
		echo "rmmod rc=$?" | tee -a "$LOG"
	fi

	echo "--- 最新内核日志 ---" | tee -a "$LOG"
	dmesg 2>/dev/null | tail -35 | tee -a "$LOG"
	echo | tee -a "$LOG"
done

echo "日志: $LOG"
