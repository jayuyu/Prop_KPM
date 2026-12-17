#!/system/bin/sh
# gaiji 控制台 root 助手：轮询 App cache 的请求文件，执行动作并写回结果。
# 安装：/data/adb/service.d/gaiji_ctrld.sh
#
# 设计要点（v0.6.0）：
#   - 保存配置后不再自动 force-stop / monkey 拉起 App。属性区一个进程只映射一次，
#     生效需要重启目标 App，但这必须由用户点「重启」触发，不能后台反复拉起。
#   - 只在 Build 字段需要同步时才跟踪 pid；app 模式看配置里的包，整机模式只跟前台包。
#   - expand_ctx 用一次 grep 扫完所有属性区，不再 key × area 双重循环。

CACHE=/data/data/com.gaiji.ctrl/cache
CONF_DIR=/data/adb/kp-next
CONF=$CONF_DIR/prop_area.conf
LOG=$CONF_DIR/ctrld.log
CTRL_APP=com.gaiji.ctrl/.MainActivity

# kpatch 位置因 KernelSU/APatch/KernelPatch 安装方式不同而不同，逐个找
KP=""
for p in /data/local/tmp/kpatch /data/adb/ksu/bin/kpatch /data/adb/ap/bin/kpatch /data/adb/kp/bin/kpatch; do
    [ -x "$p" ] && KP=$p && break
done
[ -z "$KP" ] && KP=$(command -v kpatch 2>/dev/null)
[ -z "$KP" ] && echo "$(date) kpatch not found" >> "$LOG"

# 开机早期 /sdcard 的 FUSE 还没就绪，由 daemon 稍后把控制台 APK 复制到 Download
apk_copied=0
last_apk=0

mkdir -p "$CONF_DIR"

# 配置是否可用的最小校验：非空、不是全 NUL、至少有一个 key=value
conf_ok() {
    f=$1
    [ -s "$f" ] || return 1
    [ "$(tr -d '\000' < "$f" | wc -c)" -ge 8 ] || return 1
    grep -q '=' "$f" 2>/dev/null || return 1
    return 0
}

# 内核 panic 后 ext4 可能把文件内容清零（大小保留），这里自动从备份恢复
if ! conf_ok "$CONF"; then
    if conf_ok "$CONF.bak"; then
        cp "$CONF.bak" "$CONF"
        chmod 644 "$CONF"
        echo "$(date) conf was zeroed, restored from .bak" >> "$LOG"
    fi
fi

scope_of() {
    s=$(grep -m1 '^scope=' "$CONF" 2>/dev/null | cut -d= -f2)
    [ "$s" = "all" ] && echo all || echo app
}

pkg_list() {
    grep '^package=' "$CONF" 2>/dev/null | sed 's/^package=//'
}

# 用目标进程的 maps 重建 pid/range（zygote 区间放最前）
refresh_ranges() {
    pid=$1
    [ -z "$pid" ] && return 0
    awk '!/^(pid|range)=/' "$CONF" > "$CONF.tmp"
    echo "pid=$pid" >> "$CONF.tmp"
    grep -E "dalvik" /proc/$pid/maps 2>/dev/null | awk '{print "range="$1}' | head -20 >> "$CONF.tmp"
    echo "range=12c00000-32c00000" >> "$CONF.tmp"
    mv "$CONF.tmp" "$CONF"
    chmod 644 "$CONF"
}

# build.FIELD -> 属性键（与 KPM 里的 g_bmap 保持一致）
prop_of_field() {
    case "$1" in
        MODEL)        echo ro.product.model ;;
        MANUFACTURER) echo ro.product.manufacturer ;;
        BRAND)        echo ro.product.brand ;;
        DEVICE)       echo ro.product.device ;;
        PRODUCT)      echo ro.product.name ;;
        BOARD)        echo ro.product.board ;;
        HARDWARE)     echo ro.hardware ;;
        ID)           echo ro.build.id ;;
        DISPLAY)      echo ro.build.display.id ;;
        FINGERPRINT)  echo ro.build.fingerprint ;;
        TAGS)         echo ro.build.tags ;;
        TYPE)         echo ro.build.type ;;
        HOST)         echo ro.build.host ;;
        USER)         echo ro.build.user ;;
        BOOTLOADER)   echo ro.bootloader ;;
        RADIO)        echo gsm.version.baseband ;;
        SOC_MODEL)    echo ro.soc.model ;;
        SOC_MANUFACTURER) echo ro.soc.manufacturer ;;
        VERSION.RELEASE)        echo ro.build.version.release ;;
        VERSION.INCREMENTAL)    echo ro.build.version.incremental ;;
        VERSION.CODENAME)       echo ro.build.version.codename ;;
        VERSION.SECURITY_PATCH) echo ro.build.version.security_patch ;;
    esac
}

# 自动发现字段所在的属性区域，补进 ctx=（属性分散在几百个 u:object_r:* 文件里）
# 一次 grep -l 扫完所有区域；key 集合没变就直接复用上次结果。
expand_ctx() {
    f=$1
    [ -f "$f" ] || return 0
    keys="$f.keys"
    awk -F= '$1!~/^(ctx|package|uid|pid|range|scope)$/ && $1!~/^#/ && NF>1 {print $1}' "$f" |
    while IFS= read -r k; do
        case "$k" in
            build.*)
                fld=${k#build.}
                fld=${fld%%.from}
                p=$(prop_of_field "$fld")
                [ -n "$p" ] && echo "$p"
                ;;
            *) echo "$k" ;;
        esac
    done | sort -u > "$keys"
    [ -s "$keys" ] || { rm -f "$keys"; return 0; }

    sig=$(cksum < "$keys" | awk '{print $1}')
    if [ -f "$f.sig" ] && [ "$(cat "$f.sig" 2>/dev/null)" = "$sig" ] && [ -f "$f.found" ]; then
        rm -f "$keys"
        found=$(cat "$f.found")
    else
        args=""
        while IFS= read -r k; do
            [ -n "$k" ] && args="$args -e $k"
        done < "$keys"
        rm -f "$keys"
        [ -z "$args" ] && return 0
        found=$(grep -al $args /dev/__properties__/u:object_r:* 2>/dev/null |
                sed 's#.*/##' | sort -u | head -24)
        echo "$found" > "$f.found"
        echo "$sig" > "$f.sig"
    fi

    # 用户显式写的 ctx 放前面，自动发现的补后面，去重
    {
        grep '^ctx=' "$f"
        echo "$found" | while IFS= read -r c; do [ -n "$c" ] && echo "ctx=$c"; done
    } | awk -F= '!seen[$2]++' | head -32 > "$f.ctx"
    grep -v '^ctx=' "$f" > "$f.rest"
    cat "$f.ctx" "$f.rest" > "$f.tmp"
    mv "$f.tmp" "$f"
    rm -f "$f.ctx" "$f.rest"
    chmod 644 "$f"
}

# 生成/刷新 ART 静态字段布局（Build / VERSION 字段名、类型、相对静态存储偏移）。
# 小工具的 dex 在 tools/layout/，由 app_process 反射设备上的 framework 现场算，
# 不同 Android/ART 版本不需要改模块里的表。
ensure_layout() {
    dex=$CONF_DIR/build_layout.dex
    [ -f "$dex" ] || dex=/data/adb/modules/prop_kpm/build_layout.dex
    [ -f "$dex" ] || return 0
    sdk=$(getprop ro.build.version.sdk 2>/dev/null)
    if [ ! -s "$CONF_DIR/build_layout.conf" ] || ! grep -q "^SDK $sdk" "$CONF_DIR/build_layout.conf" 2>/dev/null; then
        CLASSPATH="$dex" app_process /system/bin com.gaiji.layout.Main > "$CONF_DIR/build_layout.conf.new" 2>/dev/null
        if grep -q '^FIELD Build MODEL ref' "$CONF_DIR/build_layout.conf.new" 2>/dev/null; then
            mv "$CONF_DIR/build_layout.conf.new" "$CONF_DIR/build_layout.conf"
            echo "$(date) layout generated sdk=$sdk" >> "$LOG"
        else
            rm -f "$CONF_DIR/build_layout.conf.new"
        fi
    fi
}

# 真正触发内核重载（配置已就位）
kpm_reload() {
    ensure_layout
    if ! "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
        [ -f "$CONF_DIR/prop_area.kpm" ] && "$KP" kpm load "$CONF_DIR/prop_area.kpm" >>"$LOG" 2>&1
    fi
    "$KP" kpm ctl0 kpm-proparea reload
}

# 只给某个进程做 Build 同步（属性区不需要 pid）
sync_pid() {
    p=$1
    pid=$2
    [ -z "$pid" ] && return 0
    last=$(cat "$CONF_DIR/$p.pid" 2>/dev/null)
    [ "$pid" = "$last" ] && return 0
    echo "$pid" > "$CONF_DIR/$p.pid"
    refresh_ranges "$pid"
    kpm_reload >/dev/null 2>&1
    "$KP" kpm ctl0 kpm-proparea sync >/dev/null 2>&1
    echo "$(date) sync $p pid=$pid" >> "$LOG"
}

# Build 字段同步：换了进程才需要重做（Build.* 是进程内存里的 String）
# 默认关闭：ART 各版本 String 布局不一致，写坏一个对象就是随机崩溃。
# 只有配置里显式 buildmem=1 才跟踪 pid / reload / sync。
watch_targets() {
    [ -f "$CONF" ] || return 0
    grep -q '^buildmem=1' "$CONF" 2>/dev/null || return 0
    if [ "$(scope_of)" = "all" ]; then
        # 整机模式没法同步所有进程，只跟前台那个 App，够用且不打扰
        fg=$(dumpsys activity activities 2>/dev/null | grep -m1 'mResumedActivity' |
             sed -n 's/.*u0 \([^/ ]*\)\/.*/\1/p')
        [ -n "$fg" ] && sync_pid "$fg" "$(pidof "$fg" 2>/dev/null | awk '{print $1}')"
        return 0
    fi
    # 一次 ps + 一次 awk 解析出所有在跑的包，别对 70 个包各 fork 一次 pidof
    pkg_list > "$CONF_DIR/.pkgs" 2>/dev/null
    [ -s "$CONF_DIR/.pkgs" ] || return 0
    ps -A -o PID,NAME > "$CONF_DIR/.ps" 2>/dev/null
    awk 'NR==FNR{p[$0]=1;next} ($2 in p){print $2, $1}' \
        "$CONF_DIR/.pkgs" "$CONF_DIR/.ps" > "$CONF_DIR/.pids" 2>/dev/null
    while read -r p pid; do
        [ -n "$p" ] && sync_pid "$p" "$pid"
    done < "$CONF_DIR/.pids"
}

if [ -f "$CONF_DIR/prop_area.kpm" ]; then
    if [ ! -f "$CONF_DIR/disable" ]; then
        if ! "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
            "$KP" kpm load "$CONF_DIR/prop_area.kpm" >/dev/null 2>&1
            [ -f "$CONF" ] && expand_ctx "$CONF"
            "$KP" kpm ctl0 kpm-proparea reload >/dev/null 2>&1
        fi
    fi
fi

# 能执行到这里说明系统已经起来，清零启动计数（配合 post-fs-data 的 bootloop 保护）
echo 0 > "$CONF_DIR/boot_cnt" 2>/dev/null

tick=0
while true; do
    if [ -f "$CACHE/req" ]; then
        if ! mv "$CACHE/req" "$CACHE/req.busy" 2>/dev/null; then
            sleep 1
            continue
        fi
        cmd=$(cat "$CACHE/req.busy" 2>/dev/null)
        {
            echo "=== $(date) cmd=[$cmd] ==="
            case "$cmd" in
                reload)
                    if [ -f "$CONF_DIR/disable" ]; then
                        echo "disabled by flag: $CONF_DIR/disable"
                    elif [ -f "$CACHE/prop_area.conf" ]; then
                        old_pkgs=$(pkg_list)
                        if conf_ok "$CACHE/prop_area.conf"; then
                            cp "$CACHE/prop_area.conf" "$CONF"
                            chmod 644 "$CONF"
                        else
                            echo "cache conf invalid, keep existing"
                        fi
                        if conf_ok "$CONF"; then
                            expand_ctx "$CONF"
                            cp "$CONF" "$CONF.bak" 2>/dev/null
                            chmod 644 "$CONF.bak" 2>/dev/null
                            kpm_reload
                            new_pkgs=$(pkg_list)
                            # 取消勾选的 App：强停旧进程，别让它继续用旧快照映射/Build 内存补丁
                            echo "$old_pkgs" | while IFS= read -r op; do
                                [ -z "$op" ] && continue
                                if echo "$new_pkgs" | grep -qx "$op"; then continue; fi
                                am force-stop "$op" 2>/dev/null
                                rm -f "$CONF_DIR/$op.pid" 2>/dev/null
                                echo "unselected target stopped: $op"
                            done
                            risk=$(grep -E '^ro\.(hardware|board\.platform|boot\.hardware)=' "$CONF" 2>/dev/null | cut -d= -f1 | tr '\n' ' ')
                            if [ -n "$risk" ]; then
                                echo "⚠ 风险字段：$risk"
                                echo "   实测 ro.hardware 改动会让 Pixel 相机 HAL 反复 abort（整机模式可能卡死/重启）。"
                                echo "   确认要改再保留；只想改机型的话删掉这一行即可。"
                            fi
                            echo "已重载（scope=$(scope_of)）；属性区一个进程只映射一次："
                            echo "目标 App 需要重启才会看到新值（设置页「重启目标应用」）。"
                            # 用户明确要求过「保存时顺便重启目标」时才做
                            if [ -f "$CACHE/autorestart" ]; then
                                first=$(grep -m1 '^package=' "$CONF" | sed 's/^package=//')
                                if [ -n "$first" ]; then
                                    am force-stop "$first" 2>/dev/null
                                    monkey -p "$first" 1 >/dev/null 2>&1
                                    echo "restarted: $first"
                                fi
                            fi
                        else
                            echo "no valid conf, abort"
                        fi
                    else
                        echo "no prop_area.conf in cache"
                    fi
                    ;;
                sync)
                    if ! grep -q '^buildmem=1' "$CONF" 2>/dev/null; then
                        echo "buildmem=0：Build 内存改写已关闭（属性层照常生效）"
                    else
                        pid=$(grep -m1 '^pid=' "$CONF" | cut -d= -f2)
                        [ -z "$pid" ] && pid=$(pidof $(grep -m1 '^package=' "$CONF" | sed 's/^package=//') | awk '{print $1}')
                        refresh_ranges "$pid"
                        kpm_reload >/dev/null 2>&1
                        "$KP" kpm ctl0 kpm-proparea sync
                    fi
                    ;;
                load)
                    if [ -f "$CACHE/prop_area.kpm" ]; then
                        cp "$CACHE/prop_area.kpm" /data/local/tmp/prop_area.kpm
                        chmod 644 /data/local/tmp/prop_area.kpm
                        cp "$CACHE/prop_area.kpm" "$CONF_DIR/prop_area.kpm"
                        chmod 644 "$CONF_DIR/prop_area.kpm"
                    fi
                    if [ -f "$CACHE/build_layout.dex" ]; then
                        cp "$CACHE/build_layout.dex" "$CONF_DIR/build_layout.dex"
                        chmod 644 "$CONF_DIR/build_layout.dex"
                        rm -f "$CONF_DIR/build_layout.conf"
                    fi
                    if [ -f "$CACHE/build_fields.map" ]; then
                        cp "$CACHE/build_fields.map" "$CONF_DIR/build_fields.map"
                        chmod 644 "$CONF_DIR/build_fields.map"
                    fi
                    if [ -f "$CACHE/key_rules.conf" ]; then
                        cp "$CACHE/key_rules.conf" "$CONF_DIR/key_rules.conf"
                        chmod 644 "$CONF_DIR/key_rules.conf"
                    fi
                    if "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
                        # 已加载：只刷新配置，避免 unload 竞态
                        echo "already loaded"
                        kpm_reload
                    elif [ -f /data/local/tmp/prop_area.kpm ]; then
                        "$KP" kpm load /data/local/tmp/prop_area.kpm
                        kpm_reload
                    else
                        echo "no prop_area.kpm in cache"
                    fi
                    ;;
                unload)
                    # 运行时卸载 KPM 有竞态风险（hook 正在执行时模块被释放会 panic），
                    # 这里改成「停用」：hook 保留但直接放行，模块仍加载。
                    "$KP" kpm ctl0 kpm-proparea disable
                    echo "已停用（已映射过的进程仍保留旧映射，重启 App 后恢复真值）"
                    ;;
                kpm-unload)
                    "$KP" kpm unload kpm-proparea
                    ;;
                status)
                    echo "scope=$(scope_of)"
                    "$KP" kpm list
                    "$KP" kpm ctl0 kpm-proparea status >/dev/null 2>&1
                    dmesg | grep "proparea: ready=" | tail -1
                    ;;
                getconf)
                    cat "$CONF" 2>/dev/null
                    ;;
                fieldmap)
                    cat "$CONF_DIR/build_fields.map" 2>/dev/null || cat /data/adb/modules/prop_kpm/build_fields.map 2>/dev/null
                    ;;
                realprops)
                    # 整机模式下 App 自己 getprop 也会被伪装；控制台要显示「原值」，
                    # 只能让 root 助手（uid 0，整机模式里被排除）来读。
                    getprop
                    ;;
                restart:*)
                    pkg=${cmd#restart:}
                    am force-stop "$pkg" 2>/dev/null
                    monkey -p "$pkg" 1 >/dev/null 2>&1
                    echo "restarted $pkg"
                    ;;
                reboot)
                    echo "rebooting in 1s..."
                    ( sleep 1; reboot ) >/dev/null 2>&1 &
                    ;;
                *)
                    echo "unknown cmd: $cmd"
                    ;;
            esac
            case "$cmd" in
                reload|sync|load|unload|kpm-unload)
                    echo "--- dmesg ---"
                    dmesg | grep proparea | tail -6
                    ;;
            esac
        } > "$CACHE/resp.tmp" 2>&1
        mv "$CACHE/resp.tmp" "$CACHE/resp"
        chmod 644 "$CACHE/resp" 2>/dev/null
        rm -f "$CACHE/req.busy"
        echo "$(date) handled [$cmd]" >> "$LOG"
        continue
    fi

    tick=$((tick + 1))
    if [ $((tick % 20)) -eq 0 ]; then
        watch_targets
    fi

    # 把模块自带的控制台 APK 放到 Download（开机后 FUSE 就绪才能写）
    if [ $apk_copied -eq 0 ] && [ $((tick % 100)) -eq 0 ]; then
        if [ -f /data/local/tmp/gaiji.apk ]; then
            if cp -f /data/local/tmp/gaiji.apk /sdcard/Download/GaijiCtrl.apk 2>/dev/null; then
                chmod 644 /sdcard/Download/GaijiCtrl.apk 2>/dev/null
                apk_copied=1
                echo "$(date) apk copied to /sdcard/Download/GaijiCtrl.apk" >> "$LOG"
            fi
        fi
    fi
    sleep 0.2
done
