#!/system/bin/sh
# 开机早期（post-fs-data，早于 zygote）加载 KPM
MODDIR=${0%/*}
CONF_DIR=/data/adb/kp-next
LOG=$CONF_DIR/ctrld.log

log() { echo "$(date) [module-boot] $*" >> "$LOG" 2>/dev/null; }

# 找 kpatch（KernelPatch 运行时提供）
KP=$(command -v kpatch 2>/dev/null)
for p in /data/local/tmp/kpatch /data/adb/ap/bin/kpatch /data/adb/kp/bin/kpatch; do
    [ -x "$p" ] && KP=$p && break
done
[ -n "$KP" ] || { log "kpatch not found, skip"; exit 0; }

[ -f "$CONF_DIR/disable" ] && { log "disable flag, skip"; exit 0; }

KPM=$CONF_DIR/prop_area.kpm
[ -f "$KPM" ] || KPM=$MODDIR/prop_area.kpm
[ -f "$KPM" ] || { log "no kpm file"; exit 0; }

# bootloop 保护：连续 3 次没走到 service.sh 就自动禁用
CNT=$(cat "$CONF_DIR/boot_cnt" 2>/dev/null || echo 0)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
if [ "$CNT" -ge 3 ]; then
    touch "$CONF_DIR/disable"
    log "bootloop guard triggered (cnt=$CNT), disabled"
    exit 0
fi
echo $((CNT + 1)) > "$CONF_DIR/boot_cnt"

if ! "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
    "$KP" kpm load "$KPM" >>"$LOG" 2>&1
fi
[ -f "$CONF_DIR/prop_area.conf" ] && "$KP" kpm ctl0 kpm-proparea reload >>"$LOG" 2>&1
log "loaded (cnt=$CNT)"
