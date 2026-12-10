# KPM 上机安全手册（防砖）

> **实测更新（2026-12-04）**：原版 KernelSU 自身不能加载 KPM，但装 **KPatch-Next-Module**
> 给 boot 镜像打补丁（注入 KernelPatch 运行时）后，KPM 就能用 `kpatch kpm load` 加载了。
> 这台 Pixel 6（KSU 3.2.4 / 内核 5.10.149 / arm64 / KALLSYMS_ALL=y）已实测成功：
> `kpatch hello` → `hello2026`，demo 与自写探针 KPM 均加载成功。
> 关键前提：**bootloader 必须解锁**（本机 bootconfig 显示 `vbmeta.device_state="unlocked"`、
> `verifiedbootstate="orange"`；`getprop` 看到的 `locked/green` 是 Shamiko 伪造的，不可信）。
> 回滚：`fastboot flash boot <备份的 boot_a.img>`。
>
> **另一个实测教训**：不要在设备上**原地覆盖**已加载的 Zygisk/KPM 模块文件。Zygisk Next 会把模块映射进 zygote，
> 覆盖会让代码页不一致 → 应用启动 SIGILL。更新方式只有两种：**重启**，或写到新文件名/新目录（rename 也只能救新进程，zygote 仍需重启）。

> 适用：`src/kpm/prop_area.kpm.c`（Android GKI 5.10 / 6.1 / 6.6，APatch / SukiSU-Ultra KPM）
> 一句话：**这个模块不会真砖，最坏是内核 panic 重启；唯一会变严重的情况是"开机自动加载 + 反复 panic"。所以：手动加载、先在测试 app 上验证。**

---

## 1. 先分清三种"坏"

| 类型 | 会不会发生 | 说明 |
|---|---|---|
| **真砖**（刷不回来、要换硬件） | **不会** | KPM 只改**运行时内核内存**，不写分区、不刷 boot、不改内核镜像文件。最坏一次 panic 重启，内核镜像原样还在 |
| **bootloop**（开机循环重启） | 只在你**把它做成开机自动加载**时可能 | 手动加载 → panic → 重启后模块不在了，自动恢复 |
| **局部崩溃** | 可能，且**只影响目标 app** | 代码里 VMA 替换失败会回滚；回滚也失败只 `SIGKILL` 当前进程，不碰别的进程 |

> KernelPatch 的做法是"运行时 patch 内存"，不是刷机；APatch 的 KPM 也是加载到内存里的 `.kpm` 文件。所以"变砖"这个担心可以从"分区损坏"降级为"bootloop 管理"。

---

## 2. 代码里的 7 道保险（已实现）

| # | 保险 | 位置 |
|---|---|---|
| 1 | **fail-closed**：配置缺 / ctx 建不出 / 任一 hook 失败 → 不置 `g_ready`，模块空转 | `proparea_init()` |
| 2 | **永不写真实属性区**：镜像在 `shmem_file_setup` 的匿名文件里 | `build_image()` |
| 3 | **只处理目标 uid + 要求父进程是 zygote** | `after_setresuid()` / `before_openat()` |
| 4 | **不用 WARN/BUG/panic**；分配全查 NULL；不在原子上下文睡眠 | 全文件 |
| 5 | **替换失败就地回滚**（真文件同地址 `vm_mmap`） | `swap_props_vmas()` |
| 6 | **回滚也失败 → 只杀当前进程**（`send_sig(SIGKILL)`） | 同上 |
| 7 | **最多 8 个 VMA**，超出跳过；长度不一致跳过 | `MAX_HITS` / 长度检查 |

另外：`proparea_exit()` 只 unhook + `fput`，**不还原映射**——VMA 自己持有文件引用，不会 UAF；卸载后已换过的 app 继续读镜像（无害），新进程不再被换。

---

## 3. 上机前检查清单（10 分钟）

```sh
# 1) 内核版本（你的 Pixel 6 是 5.10）
adb shell uname -r

# 2) 符号是否都在（缺一个就说明这个内核不能跑，直接别加载）
for s in vm_mmap vm_munmap file_inode shmem_file_setup filp_open kernel_read \
         kernel_write get_unused_fd_flags fd_install find_vma send_sig; do
  printf '%-22s ' "$s"; adb shell su -c "grep -w $s /proc/kallsyms | head -1"
done

# 3) hook 能力
adb shell su -c 'grep -E "invoke_syscall|el0_svc_common" /proc/kallsyms | head'

# 4) KPM 支持
adb shell su -c 'zcat /proc/config.gz | grep -E "CONFIG_KALLSYMS|CONFIG_KPM"'
```

任何一项缺失 → **不要加载**，先解决（换 APatch/SukiSU 版本、换内核、或者放弃内核路线）。

---

## 4. 加载协议（第一次务必这样走）

### 第 1 步：只对"测试 APK"生效

写一个最小测试 app（或改一个你自己的 debug app），里面做三件事并显示结果：

```java
// 1) Java 层
android.os.SystemProperties.get("ro.build.host", "?")
// 2) 子进程
Runtime.getRuntime().exec(new String[]{"getprop", "ro.build.host"})
// 3) native（JNI 调 __system_property_get，或直接看 Build.HOST）
```

配 `kpm.conf`：

```ini
uid=10345                       # 测试 app 的 uid（adb shell dumpsys package <pkg> | grep userId）
ctx=u:object_r:build_prop:s0    # 只列一个
ro.build.host=canary-xyz        # 只改一个 key
```

### 第 2 步：手动加载，看 dmesg

```
APatch → 内核模块 → 加载 prop_area.kpm
adb shell su -c 'dmesg | grep proparea'
# 期望：cfg uid=... ctx=1 keys=1  →  ready uid=... ctx=1 keys=1
```

### 第 3 步：打开测试 app

- app 里三项都应显示 `canary-xyz`；
- `adb shell getprop ro.build.host` 仍是真值（隔离性）；
- `adb shell cat /proc/$(pidof 测试包)/maps | grep properties` 会看到 shmem 名（预期痕迹）。

### 第 4 步：卸载验证可逆

```
APatch → 内核模块 → 卸载
adb shell su -c 'dmesg | grep proparea'   # unloaded
重启测试 app → 应恢复真值
```

### 第 5 步：逐步扩大

通过后再按顺序加：多个 ctx → 多个 key → 最后把 `uid` 换成抖音。
**每一步都重复第 2–4 步。** 不要一次全上。

---

## 5. 出问题怎么救

| 症状 | 处理 |
|---|---|
| 加载后 `dmesg` 有 `hook ... failed` / `inert` | 模块没生效，直接卸载即可，无风险 |
| 测试 app 一打开就闪退 | 卸载 KPM → 看 `dmesg | grep proparea`：`swap failed` = 镜像/长度不匹配；`rollback failed` = 该进程被杀（只影响它） |
| 加载后系统卡死/重启 | 重启即恢复（模块只在内存里）。**不要把它设成开机自动加载** |
| 开机循环（只有你自动加载了才会） | 进 APatch/KernelSU 安全模式（一般是开机按住**音量下**，具体看你的管理器版本）→ 删除/禁用该 KPM；或 `adb` 可用时删掉 `/data/adb/...` 里的 kpm 文件 |
| 彻底不放心 | fastboot 刷回原 `boot.img`（KPM 不在 boot 里，通常不需要） |

---

## 6. 绝不做的事（安全边界）

- 不写 `/dev/__properties__/*`、不 `resetprop`、不改 `build.prop`
- 不碰 zygote / init / system_server 的内存
- 不用 `WARN_ON` / `BUG_ON` / `panic`
- 不在中断/原子上下文睡眠
- 不 ptrace、不改内核代码段（只用 KernelPatch 的 syscall hook）
- 不设开机自动加载

---

## 7. 常见失败模式

| 日志 | 原因 | 处理 |
|---|---|---|
| `no config ... inert` | 路径不对 / APatch 的 SELinux 限制 | 确认 `/data/adb/modules/sysinfo_prof/kpm.conf` 可被 kpatchd 读 |
| `not a prop_area, skip` | `ctx` 名字写错，或该文件不是属性区 | `adb shell ls /dev/__properties__` 对照 |
| `vma len ... > img` | 镜像大小与真实文件不一致（不同 ROM 的 `PA_SIZE`） | 重新从该机读文件生成镜像（代码已按真实 size 建） |
| app 读到真值 | uid 写错 / ctx 少列 / 该进程不是 zygote 子进程 | 看 `dmesg` 有没有 `swapped`；确认 `uid` |
| app 闪退 | swap 失败且回滚失败 | 卸载；检查 ctx 与 magic |

---

## 8. 你的设备（Pixel 6 / Android 13 / GKI 5.10）的额外提示

- 内核 5.10 → `vm_mmap`、`shmem_file_setup`、`find_vma` 都稳定存在；
- `setresuid` 号是 **147**，`openat` 是 **56**（arm64），KPM 里已用 `__NR_*` 宏；
- `/dev/__properties__` 下通常有 10+ 个 context 文件，第一次只列 `build_prop` 一个即可；
- 如果 APatch 版本较老，`hook_syscalln` 可能只有 `fp_hook_syscalln`，把 `hook_syscalln` 换成 `fp_hook_syscalln` 即可。

---

## 9. 诚实的边界

- 这份 KPM **没有在真机上编译/运行过**（本机无 `aarch64-none-elf` 工具链），可行性来自源码证据与 API 语义；
- 所以第一次上机必须按 §4 的"测试 app → 单个 key → 再扩大"走；
- 一旦 `dmesg` 出现 `rollback failed`，说明该内核的 `vm_mmap` 行为与预期不同，**先停用**再研究，不要在抖音上继续试。
