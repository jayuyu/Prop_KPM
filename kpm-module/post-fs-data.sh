#!/system/bin/sh
# 开机早期（post-fs-data，早于 zygote）加载 KPM 并应用配置。
# 整机模式必须在这里完成属性区改写，zygote 启动后才能读到假值。
MODDIR=${0%/*}
CONF_DIR=/data/adb/kp-next
LOG=$CONF_DIR/ctrld.log

log() { echo "$(date) [module-boot] $*" >> "$LOG" 2>/dev/null; }

# kpatch 位置因安装方式不同而不同
KP=$(command -v kpatch 2>/dev/null)
for p in /data/local/tmp/kpatch /data/adb/ksu/bin/kpatch /data/adb/ap/bin/kpatch /data/adb/kp/bin/kpatch; do
    [ -x "$p" ] && KP=$p && break
done
[ -n "$KP" ] || { log "kpatch not found, skip"; exit 0; }

[ -f "$CONF_DIR/disable" ] && { log "disable flag, skip"; exit 0; }

# 动态布局/映射/键规则：配置目录缺失时从模块目录补一份
for f in build_layout.dex build_fields.map key_rules.conf; do
    if [ ! -f "$CONF_DIR/$f" ] && [ -f "$MODDIR/$f" ]; then
        cp -f "$MODDIR/$f" "$CONF_DIR/$f" 2>/dev/null
        chmod 644 "$CONF_DIR/$f" 2>/dev/null
    fi
done

KPM=$CONF_DIR/prop_area.kpm
[ -f "$KPM" ] || KPM=$MODDIR/prop_area.kpm
[ -f "$KPM" ] || { log "no kpm file"; exit 0; }

# bootloop 保护：连续 3 次没走到 service.sh 就自动停用
CNT=$(cat "$CONF_DIR/boot_cnt" 2>/dev/null || echo 0)
case "$CNT" in ''|*[!0-9]*) CNT=0 ;; esac
if [ "$CNT" -ge 3 ]; then
    touch "$CONF_DIR/disable"
    log "bootloop guard triggered (cnt=$CNT), disabled"
    exit 0
fi
echo $((CNT + 1)) > "$CONF_DIR/boot_cnt"

# 配置校验：被清零/写坏时用备份
if [ -f "$CONF_DIR/prop_area.conf" ]; then
    if ! grep -q '=' "$CONF_DIR/prop_area.conf" 2>/dev/null && [ -f "$CONF_DIR/prop_area.conf.bak" ]; then
        cp -f "$CONF_DIR/prop_area.conf.bak" "$CONF_DIR/prop_area.conf"
        log "conf empty, restored from bak"
    fi
fi

if ! "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
    "$KP" kpm load "$KPM" >>"$LOG" 2>&1
fi
[ -f "$CONF_DIR/prop_area.conf" ] && "$KP" kpm ctl0 kpm-proparea reload >>"$LOG" 2>&1
log "loaded (cnt=$CNT)"
