#!/system/bin/sh
# gaiji 控制台 root 助手：轮询 App cache 的请求文件，执行动作并写回结果。
# 安装：/data/adb/service.d/gaiji_ctrld.sh

CACHE=/data/data/com.gaiji.ctrl/cache
KP=/data/local/tmp/kpatch
CONF_DIR=/data/adb/kp-next
CONF=$CONF_DIR/prop_area.conf
LOG=$CONF_DIR/ctrld.log
CTRL_APP=com.gaiji.ctrl/.MainActivity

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

# 用目标进程的 maps 重建 pid/range（zygote 区间放最前）
refresh_ranges() {
    pid=$1
    [ -z "$pid" ] && return 0
    awk '!/^(pid|range)=/' "$CONF" > "$CONF.tmp"
    echo "pid=$pid" >> "$CONF.tmp"
    # 所有 dalvik 映射都算：boot.art（Build 类的静态区就在这）+ main space + 各 app image
    grep -E "dalvik" /proc/$pid/maps 2>/dev/null | awk '{print "range="$1}' | head -20 >> "$CONF.tmp"
    echo "range=12c00000-32c00000" >> "$CONF.tmp"
    mv "$CONF.tmp" "$CONF"
    chmod 644 "$CONF"
    echo "ranges refreshed for pid=$pid"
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
expand_ctx() {
    f=$1
    [ -f "$f" ] || return 0
    keys="$f.keys"
    awk -F= '$1!~/^(ctx|package|uid|pid|range)$/ && $1!~/^#/ && NF>1 {print $1}' "$f" |
    while IFS= read -r k; do
        case "$k" in
            build.*)
                # build.MODEL.from 这类只取字段名再映射成属性键
                fld=${k#build.}
                fld=${fld%%.from}
                p=$(prop_of_field "$fld")
                [ -n "$p" ] && echo "$p"
                ;;
            *) echo "$k" ;;
        esac
    done | sort -u > "$keys"
    [ -s "$keys" ] || { rm -f "$keys"; return 0; }
    args=""
    while IFS= read -r k; do
        [ -n "$k" ] && args="$args -e $k"
    done < "$keys"
    rm -f "$keys"
    [ -z "$args" ] && return 0
    for area in /dev/__properties__/u:object_r:*; do
        c=$(grep -c -a $args "$area" 2>/dev/null)
        [ "$c" != "0" ] && echo "ctx=${area##*/}"
    done > "$f.found"
    {
        grep '^ctx=' "$f"
        cat "$f.found"
    } | awk -F= '!seen[$2]++' | head -16 > "$f.ctx"
    grep -v '^ctx=' "$f" > "$f.rest"
    cat "$f.ctx" "$f.rest" > "$f.tmp"
    mv "$f.tmp" "$f"
    rm -f "$f.ctx" "$f.rest" "$f.found"
    chmod 644 "$f"
}

# 重启目标应用 -> 重建 pid/range -> reload -> sync（Build 字段需要进程内改写）
restart_and_sync() {
    first=$(grep -m1 '^package=' "$CONF" 2>/dev/null | sed 's/^package=//')
    [ -z "$first" ] && return 0
    am force-stop "$first" 2>/dev/null
    # 关键：先 reload 把镜像建好，再启动 App。
    # 属性区一个进程只映射一次；如果先启动再 reload，App 已经映射了真文件，后面怎么改都没用。
    "$KP" kpm ctl0 kpm-proparea reload >/dev/null 2>&1
    monkey -p "$first" 1 >/dev/null 2>&1
    echo "restarted: $first"
    sleep 4
    newpid=$(pidof "$first" 2>/dev/null | awk '{print $1}')
    if [ -n "$newpid" ]; then
        refresh_ranges "$newpid"
        "$KP" kpm ctl0 kpm-proparea reload >/dev/null 2>&1
        "$KP" kpm ctl0 kpm-proparea sync
        echo "synced for pid=$newpid"
    else
        echo "target not running after restart"
    fi
    # 把控制台拉回前台，避免用户被切走

}

# 开机自加载 KPM（如果之前通过 App 加载过）
# 目标进程一旦变化（App 被杀/重启），Build 会回到真值 → 自动重新同步
watch_targets() {
    [ -f "$CONF" ] || return 0
    for p in $(grep '^package=' "$CONF" 2>/dev/null | sed 's/^package=//'); do
        pid=$(pidof "$p" 2>/dev/null | awk '{print $1}')
        [ -z "$pid" ] && continue
        last=$(cat "$CONF_DIR/$p.pid" 2>/dev/null)
        [ "$pid" = "$last" ] && continue
        echo "$pid" > "$CONF_DIR/$p.pid"
        now=$(date +%s); last=$(cat "$CONF_DIR/.last_restart" 2>/dev/null || echo 0)
        if [ $((now - last)) -gt 25 ]; then
            echo $now > "$CONF_DIR/.last_restart"
            restart_and_sync
            return 0
        fi
        refresh_ranges "$pid"
        "$KP" kpm ctl0 kpm-proparea reload >/dev/null 2>&1
        "$KP" kpm ctl0 kpm-proparea sync >/dev/null 2>&1
        echo "$(date) auto-sync $p pid=$pid" >> "$LOG"
    done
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
                            # 模块没加载就顺手加载，避免"点了保存却什么都没发生"
                            if ! "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
                                [ -f "$CONF_DIR/prop_area.kpm" ] && "$KP" kpm load "$CONF_DIR/prop_area.kpm" >>"$LOG" 2>&1
                            fi
                            "$KP" kpm ctl0 kpm-proparea reload
                            restart_and_sync
                        else
                            echo "no valid conf, abort"
                        fi
                    else
                        echo "no prop_area.conf in cache"
                    fi
                    ;;
                sync)
                    pid=$(grep -m1 '^pid=' "$CONF" | cut -d= -f2)
                    [ -z "$pid" ] && pid=$(pidof $(grep -m1 '^package=' "$CONF" | sed 's/^package=//') | awk '{print $1}')
                    refresh_ranges "$pid"
                    "$KP" kpm ctl0 kpm-proparea reload >/dev/null 2>&1
                    "$KP" kpm ctl0 kpm-proparea sync
                    ;;
                load)
                    if [ -f "$CACHE/prop_area.kpm" ]; then
                        cp "$CACHE/prop_area.kpm" /data/local/tmp/prop_area.kpm
                        chmod 644 /data/local/tmp/prop_area.kpm
                        cp "$CACHE/prop_area.kpm" "$CONF_DIR/prop_area.kpm"
                        chmod 644 "$CONF_DIR/prop_area.kpm"
                    fi
                    if "$KP" kpm list 2>/dev/null | grep -q kpm-proparea; then
                        # 已加载：只刷新配置，避免 unload 竞态
                        echo "already loaded"
                        "$KP" kpm ctl0 kpm-proparea reload
                    elif [ -f /data/local/tmp/prop_area.kpm ]; then
                        "$KP" kpm load /data/local/tmp/prop_area.kpm
                        "$KP" kpm ctl0 kpm-proparea reload
                    else
                        echo "no prop_area.kpm in cache"
                    fi
                    ;;
                unload)
                    # 运行时卸载 KPM 有竞态风险（hook 正在执行时模块被释放会 panic），
                    # 这里改成「停用」：hook 保留但直接放行，模块仍加载。
                    "$KP" kpm ctl0 kpm-proparea disable
                    ;;
                kpm-unload)
                    # 真卸载：仅在确认没有目标进程运行时使用，重启后模块自然不加载
                    "$KP" kpm unload kpm-proparea
                    ;;
                status)
                    "$KP" hello
                    "$KP" kpm list
                    "$KP" kpm num
                    "$KP" kpm ctl0 kpm-proparea status >/dev/null 2>&1
                    dmesg | grep "proparea: status" | tail -1
                    ;;
                getconf)
                    cat "$CONF" 2>/dev/null
                    ;;
                restart:*)
                    pkg=${cmd#restart:}
                    am force-stop "$pkg"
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
            echo "--- dmesg ---"
            dmesg | grep proparea | tail -6
        } > "$CACHE/resp.tmp" 2>&1
        mv "$CACHE/resp.tmp" "$CACHE/resp"
        chmod 644 "$CACHE/resp" 2>/dev/null
        rm -f "$CACHE/req.busy"
        echo "$(date) handled [$cmd]" >> "$LOG"
    fi
    watch_targets
    sleep 1
done
