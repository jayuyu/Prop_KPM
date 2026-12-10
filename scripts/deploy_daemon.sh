#!/system/bin/sh
pkill -f gaiji_ctrld 2>/dev/null
sleep 1
cp /data/local/tmp/gaiji_ctrld.sh /data/adb/service.d/gaiji_ctrld.sh
chmod 755 /data/adb/service.d/gaiji_ctrld.sh
nohup setsid sh /data/adb/service.d/gaiji_ctrld.sh >/dev/null 2>&1 &
sleep 2
echo "== script check =="
grep -n "resp.tmp" /data/adb/service.d/gaiji_ctrld.sh
echo "== proc =="
pgrep -f gaiji_ctrld
