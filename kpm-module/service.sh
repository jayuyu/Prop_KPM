#!/system/bin/sh
# late_start：把控制台 APK 放到用户可见目录，并拉起 root 助手。
MODDIR=${0%/*}
CONF_DIR=/data/adb/kp-next
LOG=$CONF_DIR/ctrld.log

echo 0 > "$CONF_DIR/boot_cnt" 2>/dev/null
log() { echo "$(date) [module] $*" >> "$LOG" 2>/dev/null; }
mkdir -p "$CONF_DIR"

# 控制台 APK：模块里带了一份，复制到 Download 和 /data/local/tmp，用户点一下即可安装
if [ -f "$MODDIR/gaiji.apk" ]; then
    cp -f "$MODDIR/gaiji.apk" /data/local/tmp/gaiji.apk 2>/dev/null
    chmod 644 /data/local/tmp/gaiji.apk 2>/dev/null
    mkdir -p /sdcard/Download 2>/dev/null
    cp -f "$MODDIR/gaiji.apk" /sdcard/Download/GaijiCtrl.apk 2>/dev/null
    chmod 644 /sdcard/Download/GaijiCtrl.apk 2>/dev/null
    log "apk copied to Download/GaijiCtrl.apk"
fi

# ---- root 助手 ----
if pgrep -f gaiji_ctrld.sh >/dev/null 2>&1; then
    exit 0
fi
if [ -f "$MODDIR/gaiji_ctrld.sh" ]; then
    cp -f "$MODDIR/gaiji_ctrld.sh" /data/local/tmp/gaiji_ctrld.sh
    chmod 755 /data/local/tmp/gaiji_ctrld.sh
fi
DAEMON=/data/local/tmp/gaiji_ctrld.sh
[ -f "$DAEMON" ] || DAEMON="$MODDIR/gaiji_ctrld.sh"
nohup setsid sh "$DAEMON" >/dev/null 2>&1 &
log "daemon started"