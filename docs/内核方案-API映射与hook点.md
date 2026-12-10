# 内核方案：SDK 走了哪些内核 API，以及能动手的点

> **范围说明**：本文是全景调研（属性 / procfs / sysfs / statfs / 网络 / Binder）。
> 实际实现只做 **§3.1 属性区 fd 注入**，代码见 `src/kpm/prop_area.kpm.c`；其余章节仅作调研留存，不落地。

> 目标：回答"核心方案是什么 + 内核层到底在哪动手"。
> 结论基于 `采集分析.md`（该 SDK 的逆向结果）+ KernelPatch/KPM 的公开 API（`fp_hook_syscalln` / `hook_wrap` / `kallsyms` 符号解析）。
> 所有符号名按 arm64 GKI 5.10 / 6.1 命名，**上机前必须用 `/proc/kallsyms` 核对**（§7 给了命令）。

---

## 0. 核心方案（一句话）

**不改用户态的值，改内核的"视图"**：按 uid 在 **syscall 层**做三类重定向——

1. **属性区 fd 注入**：目标 uid 打开 `/dev/__properties__/<ctx>` 时，把 fd 换成我们预构建的 `prop_area` 镜像（`shmem` 文件）→ `getprop` 子进程看到假值；
2. **procfs/sysfs 内容改写**：`/proc/version`、`/proc/cmdline`、`/proc/stat`、`/proc/uptime`、`boot_id`、`/proc/self/maps`、`/proc/self/status`、`/sys/...`；
3. **元数据改写**：`statfs`（分区容量）、`newfstatat`（文件 size/mode）、`newuname`（os.version）、`clock_gettime`（开机时刻/时长）、`ioctl(SIOCGIFHWADDR)`（MAC）。

**内核唯一做不到的**：app 进程的属性区映射是 zygote 时 `mmap`、fork 继承的，之后是**纯内存读**，没有 syscall 可拦。这一块用一个**极小的用户态步骤**（进程内 COW，见 `docs/技术方案-v0.2-进程内.md` §3.B）补；如果坚持 100% 内核，则要在 `copy_process` 里做页表手术（§6，研究项）。

---

## 1. 为什么内核方案在这份 SDK 上特别划算

你文档里已经写明：这个 .so **把 libc 的 stdio/`fopen`/`open` 静态链接进来了，边界是 SVC 系统调用**（`0x5362bc` 的 `fopen`、`0x534ed8` 的 `popen`、`0x53357c` 的 `syscall_s`）。这句话对我们是好消息：

| SDK 的检测 | 用户态 hook | 内核 syscall hook |
|---|---|---|
| `fc`：6 个函数入口 16 字节机器码 | 会命中 | **完全不碰** |
| `dyn_feature`：任意 `[lib,sym,16]` 入口机器码 | 会命中 | **完全不碰** |
| `内置校验syscall`：对**它自己的** syscall stub 做逐字节 hash | 改它的代码才会命中 | **完全不碰**（我们改的是内核） |
| `mpls`/`frd_msg`：扫 maps + ELF 字符串 | 注入 .so 会留痕 | 无用户态 .so |
| `NativeBridgeError` | native-bridge 方案必中 | 无关 |
| `mgk`/`npn`/`spc`：扫 magisk 路径 | 模块文件可见 | 无模块文件（KPM 是 `.kpm` 内核模块） |

代价是：KPM 需要 `CONFIG_KPM=y`（APatch / SukiSU-Ultra 等基于 KernelPatch 的 root 方案），且**内核态崩了就是重启**。

---

## 2. 逐字段：SDK 走了什么内核 API

> 「可 hook 点」列给出的是 syscall 号或内核符号；符号名以目标内核 `kallsyms` 为准。

### A. 系统属性（s0–s56、s116、s135、D1/D2/D4、D-SIM）

| SDK 行为 | 内核路径 | 可 hook 点 | 方案 | 难度 |
|---|---|---|---|---|
| `popen("getprop")` → 子进程 `__system_properties_init` → `open("/dev/__properties__/<ctx>")` → `mmap` | `openat` → `do_sys_openat2` → `vfs_open` → tmpfs(`shmem`) | `__NR_openat=56`（或 `openat2=437`）；`do_sys_openat2` | **属性区 fd 注入**（§3.1） | 中高 |
| `getprop` 读到的 `properties_serial` | 同上（tmpfs） | 同上 | 不需要动（只是计数器） | 低 |
| app 内 `__system_property_find` + `read` | 无 syscall（mmap 后读内存） | — | 用户态 COW（§6） | — |
| `__system_property_read` 的 long 属性 | 同上 | — | 同上 | — |
| `System.getProperty("os.version")` | `uname(2)` → `__do_sys_newuname` | `__NR_newuname=160` | **改写 `struct new_utsname`**（§3.3） | 低 |
| `System.getenv("BOOTCLASSPATH")` | 无 syscall（进程环境块） | — | 用户态（改 `System.props`/env） | — |

### B. procfs（s109、s102、mpls、frd_msg、mg_msg、tracer_dbg）

| 文件 | 内核生产者（符号） | 可 hook 点 | 备注 |
|---|---|---|---|
| `/proc/version` | `version_proc_show`（fs/proc/version.c） | `__NR_openat` + `__NR_read=63`；或 hook `version_proc_show` | SDK 只读前 64 字节，假串 ≤64B 即可 |
| `/proc/misc` | `misc_proc_show`（drivers/char/misc.c） | 同上 | 读前 32B |
| `/proc/stat` | `show_stat`（fs/proc/stat.c） | 同上 | 首行 CPU 计数 |
| `/proc/net/arp` | `arp_seq_show`（net/ipv4/arp.c） | 同上 | 网关 MAC |
| `/proc/uptime` | `uptime_proc_show`（fs/proc/uptime.c） | 同上 | D119 |
| `/proc/sys/kernel/random/boot_id` | `proc_do_uuid`（random 子系统） | 同上 | s102 |
| `/proc/self/maps` | `proc_pid_maps` + `show_map_vma`（fs/proc/task_mmu.c） | `__NR_openat` + `read`；或 hook `show_map_vma` | 过滤我们的映射（隐藏） |
| `/proc/<pid>/status` | `proc_pid_status`（fs/proc/array.c） | 同上 | `TracerPid` 字段 |
| `/proc/<pid>/cmdline` | `proc_pid_cmdline_read` | 同上 | tracer 命令行 |
| `/proc/self/mounts` | `show_mountinfo`（fs/proc_namespace.c） | 同上 | magisk 挂载点 |
| `/proc/self/fd/*` | `proc_fd_readlink` | `__NR_readlinkat=78` | frida 特征 |
| `/proc/self/attr/prev` | `proc_pid_attr_read` | `read` | zygote 域 |
| `/proc/self/exe` | `proc_exe_link` | `readlinkat` | 注入检测 |
| `/proc/cmdline` | `cmdline_proc_show`（fs/proc/cmdline.c） | `read` | `androidboot.*` |
| `/proc/bootconfig` | `bootconfig_proc_show` | `read` | 若内核开了 `CONFIG_BOOT_CONFIG` |

**通用做法（推荐）**：在 `openat` 的 after 回调里按 `(pid, fd) → 文件类型` 建表；在 `read` 的 after 回调里，如果命中表项，就 `compat_copy_from_user` 取出用户 buffer → 改内容 → `compat_copy_to_user` 写回 → 修正 `args->ret`（新长度 ≤ 原长度最安全）。

### C. sysfs（D109、D110、D115 之外）

| 文件 | 生产者 | 可 hook 点 | 备注 |
|---|---|---|---|
| `/sys/devices/system/cpu/possible` | `show_cpumap`（drivers/base/cpu.c） | `openat` + `read`；或 `kernfs_fop_read_iter` | D109 核数拓扑 |
| `/sys/class/power_supply/battery/voltage_now`、`temp`、`capacity` | `power_supply_attr_show` → `power_supply_show_property`（drivers/power/supply/power_supply_sysfs.c） | 同上 | D110 |
| `/sys/block/*/size` | `part_size_show`（block/partitions/core.c） | 同上 | 与 D112 呼应 |
| `/sys/devices/system/cpu/cpu*/cpufreq/*` | `show_*`（drivers/cpufreq） | 同上 | 频率画像 |

### D. 文件元数据与内容（D112/D113、s120、s100）

| SDK 行为 | 内核路径 | 可 hook 点 | 方案 |
|---|---|---|---|
| `statfs("/data")`、`statfs("/sdcard")` | `vfs_statfs`（fs/statfs.c）；`/sdcard` 是 FUSE | `__NR_statfs=43`（after 改 `struct statfs`） | 直接改用户 buffer 的 `f_blocks/f_bfree/f_bavail` |
| `stat("/system/bin/app_process64")`、`framework.jar` | `vfs_statx`/`vfs_getattr` | `__NR_newfstatat=79`（after 改 `struct stat`） | 改 `st_size/st_mode` |
| `mmap("/system/framework/framework-res.apk")` + 解析签名 | `mmap_region` → `filemap_fault` | 极难（要伪造文件内容） | 不建议内核做；靠"不声称换 ROM" |
| `mmap(base.vdex)` + checksum | 同上 | 极难 | 同上 |

### E. 内核信息类

| SDK 行为 | 内核路径 | 可 hook 点 | 备注 |
|---|---|---|---|
| `uname()`（os.version） | `__do_sys_newuname`（kernel/sys.c） | `__NR_newuname=160` | 改 `release`/`version` 字段 |
| `clock_gettime(CLOCK_BOOTTIME/REALTIME)`（D118/D119） | `posix_get_timespec` / `ktime_get_boottime_ts64` | `__NR_clock_gettime=113` | after 改 `timespec` |
| `prctl(PR_GET_DUMPABLE)`（dump 字段） | `prctl_get_*` | `__NR_prctl=167` | after 改返回值 |
| `getauxval(AT_EXECFN)`（zygote 替换检测） | 无 syscall（auxv 在栈上） | — | 用户态才能改 |
| `access/stat("/sbin/")`（spc） | `vfs_statx`/`faccessat` | `newfstatat`/`faccessat2` | 返回 ENOENT/EACCES |

### F. 网络（MAC / ARP / 网卡名）

| SDK 行为 | 内核路径 | 可 hook 点 | 备注 |
|---|---|---|---|
| `NetworkInterface.getHardwareAddress()` | netlink `RTM_GETLINK` → `rtnl_fill_ifinfo` | `__NR_recvmsg=212`（改 nlmsg payload）；或 hook `rtnl_fill_ifinfo` | 改 `IFLA_ADDRESS` |
| `ioctl(SIOCGIFHWADDR)` 老路径 | `dev_ifsioc` | `__NR_ioctl=29`（after 改 `ifreq`） | 同上 |
| `/proc/net/arp` | `arp_seq_show` | `read` | 网关 MAC |
| `NetworkInterface.getNetworkInterfaces()` | netlink 枚举 | 同上 | 网卡名列表 |

### G. 其他（Binder / TEE）

| SDK 行为 | 内核路径 | 可行性 |
|---|---|---|
| `Settings.Global.getInt`（s103/105/106/118） | Binder → `binder_ioctl` → system_server | 可做（OhMyKeymint 的思路），但要解析 binder 事务，工作量极大 |
| `PackageManager` / `ApplicationInfo.flags`（dp） | Binder | 同上 |
| Key Attestation（D115/D116） | TEE 驱动 `/dev/tee*` + HAL | **不可伪造**（TEE 私钥签名），最多拦请求 |
| 传感器/GL/输入设备 | HAL/Binder | 同 Binder 类 |

---

## 3. 三个核心 hook 的实现细节

### 3.1 属性区 fd 注入（最关键）

**问题**：直接改 path 会被 SELinux 拦（`untrusted_app` 读不了 `/data/adb/...`）；直接 `filp_open` 也会走 LSM。
**解法**：**不换 path，换 fd** —— KPM 自己在内核里创建 `shmem` 文件（无路径），把真实属性区内容拷进去、打完补丁，然后 `fd_install` 给目标进程。

```c
// 1) 准备镜像（KPM init 时做一次）
static struct file *g_img[MAX_CTX];
static int build_image(const char *real_path) {
    struct file *src = filp_open(real_path, O_RDONLY, 0);
    if (IS_ERR(src)) return -1;
    loff_t sz = i_size_read(file_inode(src));       // 128KB
    struct file *img = shmem_file_setup("prop", sz, 0);   // 无路径的 tmpfs 文件
    // 2) 拷内容 + 打补丁（把 prop_info.value 改掉，serial += 2）
    // 3) 修正 inode 权限：bionic 的 map_fd_ro() 要求 uid/gid==0、无 group/other 写
    struct inode *i = file_inode(img);
    i->i_uid = GLOBAL_ROOT_UID; i->i_gid = GLOBAL_ROOT_GID;
    i->i_mode = S_IFREG | 0444;
    g_img[idx] = img;   // 自己持有一份引用
    return 0;
}

// 4) openat 的 after 回调：把返回值换成我们的 fd
void after_openat(hook_fargs4_t *args, void *udata) {
    long ret = (long)args->ret;
    if (ret < 0 || current_uid() != g_target_uid) return;
    int idx = last_props_ctx;           // before 里解析出的 ctx 下标
    if (idx < 0) return;
    ksys_close(ret);                    // 关掉真实的 fd
    int fd = get_unused_fd_flags(O_RDONLY | O_CLOEXEC);
    if (fd < 0) { args->ret = fd; return; }
    get_file(g_img[idx]);
    fd_install(fd, g_img[idx]);
    args->ret = fd;
}
```

**为什么这样可行**：
- bionic 的 `map_prop_area()` 只做 `open` → `fstat` → `mmap`，不校验路径；
- 我们的 `shmem` 文件大小/magic/version/inode 权限都合法 → `map_fd_ro` 通过；
- `mmap` 后是 `MAP_SHARED` 的 shmem 页 → 读到的就是我们的补丁值；
- 子进程退出时 fd 关闭，文件引用归零，但 KPM 自己还持有一份，可以复用。

**注意**：
- `get_unused_fd_flags` / `fd_install` / `ksys_close` / `shmem_file_setup` 需要确认是导出符号；KernelPatch 能解析未导出符号（§7 命令核对）。
- `i_uid/i_gid` 直接赋值在现代内核里可能要用 `i_uid_write()`；`i_mode` 用 `S_IFREG | 0444`。
- 只对目标 uid 生效；zygote / system_server / shell 不受影响。

### 3.2 procfs 内容改写（fd 跟踪 + read after）

```c
// openat after：登记 (pid, fd) -> 类型
void after_openat_reg(hook_fargs4_t *args, void *udata) {
    long fd = (long)args->ret;
    if (fd < 0 || current_uid() != g_target_uid) return;
    int kind = classify(last_path);          // PROC_VERSION / PROC_STAT / ...
    if (kind) track_add(current_tgid(), fd, kind);
}

// read after：改用户 buffer
void after_read(hook_fargs4_t *args, void *udata) {
    long n = (long)args->ret;
    if (n <= 0) return;
    int kind = track_lookup(current_tgid(), (int)syscall_argn(args, 0));
    if (!kind) return;
    void __user *buf = (void __user *)syscall_argn(args, 1);
    char kbuf[512];
    if (n > sizeof(kbuf)) n = sizeof(kbuf);
    compat_copy_from_user(kbuf, buf, n);
    int m = patch_content(kind, kbuf, n);    // 就地改，长度 <= n
    if (m >= 0) { compat_copy_to_user(buf, kbuf, m); args->ret = m; }
}
```

**细节**：
- `read` 可能被 libc 用 `pread64` 替代，两个都要 hook（`__NR_pread64=67`）。
- 文件偏移：procfs 的 seq_file 每次 read 都从 `m->index` 继续，改内容只影响本次返回的字节；SDK 只读固定长度（64/32 字节），够用。
- **不要改长度超过原 `n`**，否则会打乱 `seq_file` 的偏移语义。

### 3.3 元数据类（after 直接改结构体）

| syscall | 结构体 | 改什么 |
|---|---|---|
| `__NR_statfs=43` | `struct statfs` | `f_blocks/f_bfree/f_bavail/f_files`（按画像的 `/data`、`/sdcard` 容量） |
| `__NR_newfstatat=79` | `struct stat` | `st_size/st_mode`（`app_process64`、`framework.jar`） |
| `__NR_newuname=160` | `struct new_utsname` | `release`（把 `5.10.198-android13-...` 改成画像内核串）、`version` |
| `__NR_clock_gettime=113` | `struct __kernel_timespec` | `CLOCK_BOOTTIME` 的秒/纳秒（D119 开机时长） |
| `__NR_prctl=167` | 返回值 | `PR_GET_DUMPABLE` 返回 0（dump 字段） |

```c
void after_newuname(hook_fargs4_t *args, void *udata) {
    if ((long)args->ret != 0 || current_uid() != g_target_uid) return;
    struct new_utsname __user *u = (void __user *)syscall_argn(args, 0);
    struct new_utsname k;
    if (compat_copy_from_user(&k, u, sizeof(k))) return;
    strscpy(k.release, g_release, sizeof(k.release));
    compat_copy_to_user(u, &k, sizeof(k));
}
```

---

## 4. KPM 骨架（可直接编译的形态）

```c
#include <compiler.h>
#include <kpmodule.h>
#include <linux/printk.h>
#include <uapi/asm-generic/unistd.h>
#include <linux/uaccess.h>
#include <syscall.h>
#include <kputils.h>

KPM_NAME("kpm-propview");
KPM_VERSION("0.1.0");
KPM_LICENSE("GPL v2");
KPM_AUTHOR("you");
KPM_DESCRIPTION("per-uid property/procfs view virtualization");

static uid_t g_target_uid;
static char  g_release[64];

// —— openat：属性区 fd 注入 + procfs 登记 ——
static void before_openat(hook_fargs4_t *args, void *udata) {
    const char __user *fn = (typeof(fn))syscall_argn(args, 1);
    char path[256];
    if (compat_strncpy_from_user(path, fn, sizeof(path)) <= 0) return;
    if (current_uid() != g_target_uid) return;
    g_last_ctx = prop_ctx_index(path);      // /dev/__properties__/u:object_r:xxx_prop:s0
    g_last_kind = classify(path);           // /proc/version, /proc/stat, ...
}

static void after_openat(hook_fargs4_t *args, void *udata) {
    long ret = (long)args->ret;
    if (ret < 0 || current_uid() != g_target_uid) return;
    if (g_last_ctx >= 0)      ret = install_prop_fd(ret, g_last_ctx);
    else if (g_last_kind >= 0) track_add(current_tgid(), (int)ret, g_last_kind);
    args->ret = ret;
}

// —— read：procfs 内容改写 ——
static void after_read(hook_fargs4_t *args, void *udata) { /* §3.2 */ }

// —— 元数据 ——
static void after_newuname(hook_fargs4_t *args, void *udata) { /* §3.3 */ }
static void after_statfs(hook_fargs4_t *args, void *udata)   { /* 改 struct statfs */ }
static void after_newfstatat(hook_fargs4_t *args, void *udata) { /* 改 struct stat */ }

static long my_init(const char *args, const char *event, void *reserved) {
    g_target_uid = 0;                       // 从配置文件读：/data/adb/modules/<id>/kpm.conf
    load_profile();                          // 读画像 + 构建属性区镜像
    hook_syscalln(__NR_openat, 4, before_openat, after_openat, NULL);
    hook_syscalln(__NR_read,   3, NULL,          after_read,    NULL);
    hook_syscalln(__NR_newuname, 1, NULL,        after_newuname, NULL);
    hook_syscalln(__NR_statfs,  2, NULL,         after_statfs,  NULL);
    hook_syscalln(__NR_newfstatat, 4, NULL,      after_newfstatat, NULL);
    return 0;
}

static long my_exit(void *reserved) {
    unhook_syscalln(__NR_openat, 4, before_openat, after_openat);
    // ... 其余同理
    release_images();
    return 0;
}

KPM_INIT(my_init);
KPM_EXIT(my_exit);
```

编译（裸机工具链）：

```bash
# KernelPatch 官方模板
make TARGET_COMPILE=aarch64-none-elf- KP_DIR=../KernelPatch
# 产物 hello.kpm → push 到手机 → APatch「内核模块」页加载
```

---

## 5. 覆盖矩阵（内核 vs 用户态）

| 字段组 | 内核能覆盖 | 需要用户态补 |
|---|---|---|
| s0–s56、s116、s135、D1/D2/D4、D-SIM（属性） | ✅ `getprop` 子进程（fd 注入） | ✅ app 内直读（COW） |
| s108 `os.version` | ✅ `newuname` | `http.agent` 需 Java 层 |
| s109 `/proc/*` | ✅ read 改写 | — |
| s102 `boot_id`、D118/D119（时间） | ✅ `read` / `clock_gettime` | — |
| D109/D110/D112/D113（sysfs/statfs） | ✅ read/statfs | — |
| s120 `stat` 文件大小 | ✅ `newfstatat` | — |
| mpls/frd_msg/mg_msg/tracer（maps/status/mounts） | ✅ read 改写 | `getauxval(AT_EXECFN)` 只能用户态改 |
| 网络 MAC / ARP | ✅ `recvmsg`/`ioctl`/`arp_seq_show` | — |
| s100/s117/vh（APK 签名/vdex） | ❌ 文件内容不可伪造 | 不声称换 ROM |
| D115/D116（TEE attestation） | ❌ | 不碰 brand/model |
| s103/105/106/118（Settings） | ⚠️ 需 Binder 解析 | 或接受真值 |
| `BOOTCLASSPATH`/`System.props` | ❌ 进程内存 | ✅ Java 层 |

---

## 6. 唯一内核缺口：app 进程里那份"继承来的映射"

zygote 在启动时 `mmap` 了属性区，所有 app 继承同一份。要**只给目标 app** 换值，有两条路：

### 6.1 用户态 COW（推荐，1 行注入 + 30 行代码）
进程内 `MAP_FIXED` 私有副本（`docs/技术方案-v0.2-进程内.md` §3.B）。内核方案负责"子进程 + 文件 + 网络"，用户态负责"本进程属性区"。两者共用同一份画像。

### 6.2 页表手术（研究项，100% 内核）
在 `copy_process()` → `dup_mmap()` 之后，遍历子进程的 VMA，找到 `vma->vm_file` 的 `f_path` 是 `/dev/__properties__/*` 的那一段；用 `zap_page_range()` 清掉旧页，再 `vm_insert_page()` 插入我们镜像的页。
- 优点：零用户态代码、`/proc/self/maps` 里路径都不变。
- 风险：`mmap_write_lock` 在 fork 路径上的锁序、16KB 页、GKI 结构体偏移、一旦错了就是 zygote 崩溃（整机软重启）。
- 建议：作为第二阶段"研究性突破"，不要放进 MVP。

---

## 7. 上机前必须核对的内核符号

```sh
# 1) syscall 是否存在 wrapper（决定 fp vs inline hook）
adb shell su -c 'grep -E "invoke_syscall|el0_svc_common" /proc/kallsyms'

# 2) 我们要 hook 的函数在不在（static 也能查到，需 CONFIG_KALLSYMS_ALL=y）
for s in version_proc_show cmdline_proc_show show_stat arp_seq_show \
         uptime_proc_show proc_pid_maps show_map_vma power_supply_attr_show \
         show_cpumap part_size_show do_sys_openat2 vfs_read vfs_statfs \
         __do_sys_newuname rtnl_fill_ifinfo; do
  adb shell su -c "grep -w $s /proc/kallsyms | head -1"
done

# 3) 我们依赖的导出符号
for s in shmem_file_setup fd_install get_unused_fd_flags ksys_close \
         filp_open kernel_read get_file; do
  adb shell su -c "grep -w $s /proc/kallsyms | head -1"
done

# 4) 内核配置
adb shell su -c 'zcat /proc/config.gz | grep -E "CONFIG_KALLSYMS|CONFIG_KPROBES|CONFIG_MODULES|CONFIG_KPM"'
```

---

## 8. 与用户态方案的关系（建议的组合）

```
目标进程（app）
 ├─ 属性区（继承映射）   → 用户态 COW（30 行）
 ├─ Build 静态字段       → 用户态 JNI（已有）
 └─ getprop 子进程       → 内核 fd 注入（本文 §3.1）★ 比 PATH/popen hook 干净
其他一切文件/proc/sysfs  → 内核 read 改写
网络/时间/内核版本       → 内核 syscall 改写
注射                      → 自研 ptrace（docs/zygisk注入原理.md §5），可选
```

**为什么这是最优组合**：
- 检测面（`fc`/`dyn_feature`/`NativeBridgeError`）全在用户态函数；内核 hook 一个都不碰；
- 子进程问题用内核解决，**不需要 popen hook**（省掉唯一的 inline hook）；
- 文件/procfs 侧用户态本来就做不到，内核补上；
- 唯一保留的用户态代码是"进程内 COW + JNI 字段"，30~100 行，且不 hook 任何函数。

---

## 9. 工作量与落地顺序

| 阶段 | 内容 | 人日 | 验收 |
|---|---|---|---|
| K0 | APatch + KPM 模板跑通（打印 + 符号解析） | 1–2 | `dmesg` 有 KPM 日志 |
| K1 | `openat` 属性区 fd 注入（先做 1 个 context：`default_prop`） | 2–3 | 目标 app 的 `getprop` 看到假值 |
| K2 | 全部 context + 镜像由真值拷贝生成 + 补丁 | 2 | 49 个 key 全部命中 |
| K3 | `read` 改写（`/proc/version`、`/proc/stat`、`/proc/uptime`、`boot_id`） | 2–3 | s109/s102 对齐 |
| K4 | `statfs` / `newfstatat` / `newuname` | 2 | D112/D113/s120/s108 |
| K5 | 网络（`recvmsg`/`ioctl`） | 2 | MAC/ARP |
| K6 | 用户态 COW 接上（复用现有 `prop_overlay.cpp`） | 1 | app 内直读 |
| K7 | 隐藏与稳定性（maps 过滤、锁、回滚） | 3–5 | 连续 20 次启动无 panic |
| 合计 | | **15–20 人日** | |

---

## 10. 参考资料

- KernelPatch 仓库与文档：<https://github.com/bmax121/KernelPatch>（`CONFIG_KALLSYMS=y`、arm64 3.18–6.6、inline hook + syscall table hook）
- Syscall Hook API：`inline_hook_syscalln` / `fp_hook_syscalln` / `hook_syscalln_gated`、`syscall_argn`、`skip_origin` —— <https://github.com/bmax121/kernelpatch/blob/main/doc/en/syscall-hook.md>
- APatch（KPM 载体）：<https://github.com/bmax121/APatch>
- SukiSU-Ultra 的 KPM 支持（`CONFIG_KPM=y`，KernelPatch based）：<https://github.com/SukiSU-Ultra/SukiSU-Ultra>
- KPM 实战（svc 监控 / 栈回溯 / openat 追踪）：<https://bbs.kanxue.com/thread-287893-1.htm>、<https://bbs.kanxue.com/thread-290420.htm>
- Binder ioctl 拦截思路（Keystore 侧）：<https://blog.gitcode.com/2904fdf799ffc450fa6eb11261d83608.html>
- 内核 hook 的稳定性经验（syscall 表 vs inline）：<https://www.52pojie.cn/forum.php?mod=viewthread&tid=2113265>
