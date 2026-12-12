#!/system/bin/sh
# KSU/APatch 模块安装脚本：把 KPM 放到约定目录，控制台/助手都从这里读
SKIPUNZIP=0
MODDIR=${0%/*}

mkdir -p /data/adb/kp-next
if [ -f "$MODPATH/prop_area.kpm" ]; then
    cp -f "$MODPATH/prop_area.kpm" /data/adb/kp-next/prop_area.kpm
    chmod 644 /data/adb/kp-next/prop_area.kpm
fi
if [ -f "$MODPATH/gaiji_ctrld.sh" ]; then
    cp -f "$MODPATH/gaiji_ctrld.sh" /data/local/tmp/gaiji_ctrld.sh
    chmod 755 /data/local/tmp/gaiji_ctrld.sh
fi
echo "prop_kpm installed: $(ls -l /data/adb/kp-next/prop_area.kpm 2>/dev/null)"
