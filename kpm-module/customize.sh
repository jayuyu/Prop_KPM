#!/system/bin/sh
# KernelSU / APatch 模块安装脚本
# 模块目录里已经带好：prop_area.kpm（内核模块）、gaiji_ctrld.sh（root 助手）、gaiji.apk（控制台）
# 这里只做一次性初始化，重启后由 post-fs-data.sh / service.sh 负责加载和启动。
SKIPUNZIP=0
MODDIR=${0%/*}
CONF_DIR=/data/adb/kp-next

mkdir -p "$CONF_DIR"
chmod 755 "$MODDIR" 2>/dev/null

if [ -f "$MODDIR/prop_area.kpm" ]; then
    cp -f "$MODDIR/prop_area.kpm" "$CONF_DIR/prop_area.kpm"
    chmod 644 "$CONF_DIR/prop_area.kpm"
fi
if [ -f "$MODDIR/gaiji_ctrld.sh" ]; then
    cp -f "$MODDIR/gaiji_ctrld.sh" /data/local/tmp/gaiji_ctrld.sh
    chmod 755 /data/local/tmp/gaiji_ctrld.sh
fi
if [ -f "$MODDIR/gaiji.apk" ]; then
    cp -f "$MODDIR/gaiji.apk" /data/local/tmp/gaiji.apk
    chmod 644 /data/local/tmp/gaiji.apk
fi
for f in build_layout.dex build_fields.map key_rules.conf; do
    if [ -f "$MODDIR/$f" ]; then
        cp -f "$MODDIR/$f" "$CONF_DIR/$f"
        chmod 644 "$CONF_DIR/$f"
    fi
done

echo "prop_kpm installed: $(ls -l "$CONF_DIR/prop_area.kpm" 2>/dev/null)"