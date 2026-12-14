#!/system/bin/sh
# 开机早期加载 KPM（post-fs-data 阶段，早于 zygote）
#
# 为什么放这里：属性区一个进程只映射一次；只有在 zygote/system_server 启动前
# 把镜像建好，"整机模式"才能让所有进程从出生就映射到假属性区。
#
# 安全：/data/adb/kp-next/disable 存在 → 完全不加载；
#       连续 3 次开机都没能走到 service.d（bootloop）→ 自动打上 disable。

CONF_DIR=/data/adb/kp-next
LOG=$CONF_DIR/ctrld.log
KP=/data/local/tmp/kpatch
[ -x "$KP" ] || KP=/data/adb/ap/bin/kpatch
[ -x "$KP" ] || KP=$(command -v kpatch)

log() { echo "$(date) [boot] $*" >> "$LOG" 2>/dev/null; }

[ -f "$CONF_DIR/disable" ] && { log "disable flag present, skip load"; exit 0; }
[ -f "$CONF_DIR/prop_area.kpm" ] || { log "no kpm file"; exit 0; }
[ -n "$KP" ] || { log "kpatch not found"; exit 0; }

# bootloop 保护：上一次没走到 service.d 就计数 +1，超过 3 次自动禁用
CNT=$(cat "$CONF_DIR/boot_cnt" 2>/dev/null || echo 0)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
if [ "$CNT" -ge 3 ]; then
    touch "$CONF_DIR/disable"
    log "bootloop guard triggered (cnt=$CNT), disabled"
    exit 0
fi
echo $((CNT + 1)) > "$CONF_DIR/boot_cnt"

# 已经加载过就不重复 load（reload 刷新镜像）
if ! "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
    "$KP" kpm load "$CONF_DIR/prop_area.kpm" >>"$LOG" 2>&1
fi
[ -f "$CONF_DIR/prop_area.conf" ] && "$KP" kpm ctl0 kpm-proparea reload >>"$LOG" 2>&1
log "loaded, cnt=$CNT"
