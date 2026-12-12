#!/system/bin/sh
# late_start：拉起 root 助手（控制台的请求由它处理）
MODDIR=${0%/*}
CONF_DIR=/data/adb/kp-next

# 能走到这里说明系统起来了，清零 bootloop 计数
echo 0 > "$CONF_DIR/boot_cnt" 2>/dev/null

if pgrep -f gaiji_ctrld.sh >/dev/null 2>&1; then
    exit 0
fi
if [ -f "$MODDIR/gaiji_ctrld.sh" ]; then
    cp -f "$MODDIR/gaiji_ctrld.sh" /data/local/tmp/gaiji_ctrld.sh
    chmod 755 /data/local/tmp/gaiji_ctrld.sh
fi
nohup setsid sh /data/local/tmp/gaiji_ctrld.sh >/dev/null 2>&1 &
echo "$(date) [module] daemon started" >> "$CONF_DIR/ctrld.log" 2>/dev/null
