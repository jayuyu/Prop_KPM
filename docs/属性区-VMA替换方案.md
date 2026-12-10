# 属性区 VMA 替换方案（纯内核，只影响目标进程）

> 目标：让**目标 app 进程自己**的 `__system_property_read` 也读到假值，且不改 zygote、不影响其他进程。
> 结论：**可以实现**。核心只有两个 hook：`setresuid`（判断身份）+ 一次 `vm_mmap(MAP_FIXED)`（换掉属性区映射）。
> 范围：只做属性区；procfs/sysfs/statfs/网络不在本文。

---

## 0. 三条源码证据（决定方案能不能成立）

### 证据 1：zygote 子进程一定会调 `setresuid(uid,uid,uid)`

`frameworks/base/core/jni/com_android_internal_os_Zygote.cpp` 的 `SpecializeCommon`：

```cpp
if (setresgid(gid, gid, gid) == -1) { fail_fn(CREATE_ERROR(...)); }
...
if (setresuid(uid, uid, uid) == -1) { fail_fn(CREATE_ERROR(...)); }
```

来源：[AOSP Zygote.cpp](https://android.googlesource.com/platform/frameworks/base/+/e7d357e89d57c6dabd6281bd95218f5677044dd6/core/jni/com_android_internal_os_Zygote.cpp)

**意义**：这是一个**内核可见、且带目标 uid** 的确定时点，比 `fork` 好——fork 时内核还不知道子进程是哪个 app。

### 证据 2：fork 时属性区映射是"复制 VMA + COW 页面"

`kernel/fork.c` 的 `copy_process()` → `copy_mm()` → `dup_mm()` → `dup_mmap()`，后者遍历父进程 VMA 并调用 `copy_page_range()`（`mm/memory.c`）复制 PTE、把可写页标成只读 COW。

**意义**：子进程的 VMA 是**自己的一份**（`vm_file` 各自持引用），改子进程的映射不会影响 zygote 和兄弟进程。

### 证据 3：缺页时内核读的是 `vma->vm_file`

Android common kernel `mm/shmem.c`：

```c
static vm_fault_t shmem_fault(struct vm_fault *vmf)
{
    struct vm_area_struct *vma = vmf->vma;
    struct inode *inode = file_inode(vma->vm_file);   // ★ 内容来自这个 file
    ...
}
```

来源：[kernel/common mm/shmem.c](https://android.googlesource.com/kernel/common.git/+/eacb139b77ff75b973cb99573b33a7adb1f4ca38/mm/shmem.c)

**意义**：只要把 VMA 的 `vm_file` 换成我们的镜像文件，后续缺页就读我们的内容。而 `mmap(MAP_FIXED)` 本身就会完成"拆旧 VMA + 建新 VMA"，不需要额外的 `zap_page_range`。

---

## 1. 结论：两个 hook，一次 mmap 覆盖

| # | hook 点 | 时机 | 判断 | 动作 |
|---|---|---|---|---|
| H1 | `__NR_setresuid`（arm64 **147**） | after（`args->ret == 0`） | `__kuid_val(current_uid()) == 目标 uid` 且父进程 comm 是 `zygote64`/`zygote` | 收集本进程所有属性区 VMA，逐个 `vm_mmap(镜像, 同地址, PROT_READ, MAP_SHARED\|MAP_FIXED, 0)` |
| H2 | `__NR_openat`（56） | before | 目标 uid 且 path 是 `/dev/__properties__/<ctx>` | 直接返回镜像 fd（已有实现） |

H1 解决 **app 进程自己**（继承来的映射）；H2 解决 **它后面 exec 出来的 `getprop` 子进程**。两者共用同一份镜像文件。

#### 覆盖矩阵（"能不能防住 getprop / system_property_read"）

| 读取方 | 具体形态 | 谁覆盖 | 原理 |
|---|---|---|---|
| `getprop` 子进程 | `popen("getprop")`、`getprop --all`、`getprop <key>` | **H2** | 子进程 bionic `open("/dev/__properties__/<ctx>")` → 换 fd |
| `__system_property_read` | SDK `0x4b1ad4`、`0x5053a8` | **H1** | 进程内读映射，映射已被换成镜像 |
| `__system_property_get` | libbase / 三方库 | H1 | 同一块区 |
| `__system_property_read_callback` | `android::base::GetProperty` | H1 | 同上 |
| `__system_property_foreach` | `getprop` 全量的真实实现 | H2（子进程）/ H1（本进程） | 同上 |
| `__system_property_find_nth` | 少见 | H1 | 同上 |
| 本进程 fork 出、未 exec 的子进程 | 多进程 app 内部 | 继承 H1 | 地址空间复制 |
| `adb shell getprop` / 其他 app / system_server | — | **不覆盖** | 这正是"只影响目标进程"的要求 |

**一致性铁律**：H1 与 H2 必须**同开同关**。只做一个会让同一个 key 出现两个值（你 doc 里 `s0` 走 getprop、`s37` 走直读），比完全不做更容易被抓。建议两者共用一个 `enabled` 标志，任一初始化失败就整体禁用（fail-closed）。

#### 明确不覆盖的边界

- **`setresuid` 之前的读**：specialize 过程中 libselinux 等内部读属性发生在 H1 之前，拿到真值——不影响 SDK（app 代码在 specialize 之后才跑）。
- **共享 uid 的 app**：如果目标 app 与其他包共用 uid（`sharedUserId`），它们都会被换（内核此时还分不出包名）。
- **`__system_property_wait` / `__system_property_area_serial`**：serial 文件没换，watcher 不会被我们的镜像唤醒；本 SDK 不用这两个。
- **没列进 `kpm.conf` 的 context 文件**：那些区仍是真值。要把该 app 读到的 key 所在 context 全列上（或用 `ctx=*` 让 KPM 在 init 时枚举 `/dev/__properties__`）。


### 为什么不需要 `zap_page_range` / 不需要改 `vm_file`

`vm_mmap(file, addr, len, PROT_READ, MAP_SHARED|MAP_FIXED, 0)` 内部就是 `do_mmap → mmap_region → do_munmap(旧) + 新 VMA`：

- 旧 VMA 连同 PTE 一起被拆掉（**天然完成 zap**）；
- 新 VMA 的 `vm_file` 就是我们的 shmem 镜像，`vm_ops` 仍是 `shmem_vm_ops`；
- 下次访问缺页 → `shmem_fault` → 读镜像 → 假值；
- 地址不变 → bionic 里缓存的 `prop_area*` / `prop_info*` 全部继续有效。

对比两个更麻烦的做法：

| 做法 | 问题 |
|---|---|
| 改 `vma->vm_file` + `zap_page_range` | `zap_page_range` 签名随版本变（部分版本带 `zap_details`，6.1 有 `zap_page_range_single`）；要自己处理 `fput/get_file` |
| `vm_insert_page` 插自己的页 | 需要 VMA 有 `VM_MIXEDMAP`；anon 页挂在文件 VMA 上的 rmap/reclaim 语义很脆 |

---

## 2. 替换算法（伪码）

```c
// 初始化：对每个 ctx 建一份镜像（复用 prop_area.kpm.c 的 build_image 逻辑）
//   img_file[ctx] = shmem_file_setup(ctx, size, 0) + 写入打补丁后的内容
//   img_ino[ctx]  = file_inode(img_file[ctx])
//   orig_file[ctx] = filp_open("/dev/__properties__/<ctx>", O_RDONLY, 0)   // 回滚用

static void swap_props_vmas(void)
{
    struct mm_struct *mm = current->mm;
    struct vm_area_struct *vma;
    struct { unsigned long start, len; int ctx; } hits[16];
    int n = 0;

    // 1) 只读扫描，收集命中（不能边遍历边改 VMA 树）
    mmap_read_lock(mm);
    for (vma = mm->mmap; vma && n < 16; vma = vma->vm_next) {
        int ctx;
        if (!vma->vm_file) continue;
        ctx = match_inode(file_inode(vma->vm_file));   // 对比 orig_file 的 inode
        if (ctx < 0) continue;
        hits[n].start = vma->vm_start;
        hits[n].len   = vma->vm_end - vma->vm_start;
        hits[n].ctx   = ctx;
        n++;
    }
    mmap_read_unlock(mm);

    // 2) 逐个覆盖（vm_mmap 内部自己拿 mmap_write_lock）
    for (int i = 0; i < n; i++) {
        unsigned long ret = vm_mmap(img_file[hits[i].ctx], hits[i].start, hits[i].len,
                                    PROT_READ, MAP_SHARED | MAP_FIXED, 0);
        if (IS_ERR_VALUE(ret)) {
            // 3) 回滚：把真文件映射回去（同一地址）
            vm_mmap(orig_file[hits[i].ctx], hits[i].start, hits[i].len,
                    PROT_READ, MAP_SHARED | MAP_FIXED, 0);
            pr_err("proparea: swap failed at %lx (%ld)\n", hits[i].start, (long)ret);
        }
    }
}
```

关键点：

- **先收集再动手**：`vm_mmap` 会改 VMA 树，边遍历边改会踩坏 `vm_next`。
- **地址必须一致**：`MAP_FIXED` 传 `vma->vm_start`，长度传原 VMA 长度（就是文件大小 128KB）。
- **失败必须回滚**：属性区没了进程会立刻崩；用 `orig_file` 映射回去。
- **只对目标 uid**：`setresuid` 的 after 里判断，其他进程一个字节都不碰。
- **幂等**：同一进程只换一次（记 `mm->mmap` 里已无原 inode 即完成）。
- **不要在这里睡眠太久**：128KB×N 的 `mmap` 是 O(1) 的 VMA 操作，不拷贝数据，成本可忽略。

---

## 3. 触发点选择：`setresuid` 还是 `commit_creds`？

| 触发 | 优点 | 缺点 |
|---|---|---|
| **`__NR_setresuid` after**（推荐） | 参数里直接有 uid；syscall 返回时已成功；进程上下文可安全 `vm_mmap`（会拿 `mmap_write_lock`，可睡眠） | 只覆盖 `setresuid` 这一条路径（zygote 就是它） |
| `commit_creds` | 覆盖 setuid/setreuid/setresuid 所有路径，拿 `new->euid` | 可能在不可睡眠的上下文被调用；稳妥做法是 `task_work_add()` 推迟到返回用户态 |
| `security_task_fix_setuid`（LSM） | 语义最正 | 要改 LSM hook 链表，KPM 里更重 |

zygote 的子进程只会走 `setresuid`，所以 **H1 用 `setresuid` 就够**。如果以后要覆盖 `su`/`run-as` 之类，再加 `commit_creds`。

判父进程：

```c
static bool is_zygote_child(struct task_struct *t)
{
    struct task_struct *p = rcu_dereference(t->real_parent);
    return p && (!strncmp(p->comm, "zygote", 6));
}
```

（可选再加一层：检查 `current->mm` 里确实存在属性区 VMA，避免误伤。）

---

## 4. 上机前必须核对的符号（按目标内核）

```sh
# 1) hook 能力
adb shell su -c 'grep -E "invoke_syscall|el0_svc_common" /proc/kallsyms'

# 2) 替换所需
for s in vm_mmap vm_munmap file_inode shmem_file_setup filp_open kernel_read \
         kernel_write get_unused_fd_flags fd_install do_mprotect_pkey; do
  adb shell su -c "grep -w $s /proc/kallsyms | head -1"
done

# 3) 内核源码侧核对（本地有内核源码时）
grep -n "vm_fault_t shmem_fault" mm/shmem.c
grep -n "file_inode(vma->vm_file)" mm/shmem.c
grep -n "dup_mmap" kernel/fork.c
grep -n "copy_page_range" mm/memory.c
grep -n "unsigned long vm_mmap" mm/mmap.c
```

版本差异备忘：

| 内核 | 备注 |
|---|---|
| 5.10（GKI android12/13） | `vm_mmap`/`vm_munmap` 签名稳定；`zap_page_range` 系列签名随版本不同（本方案不用它） |
| 5.15 | 同上 |
| 6.1（GKI android14） | `vm_mmap` 仍在；`vma_set_file()` 可用（本方案不用） |
| 6.6 | 同上；注意 `VM_` 标志位与 `mmap_lock` API 改名（`mmap_read_lock` 仍可用） |

---

## 5. 痕迹与规避

| 痕迹 | 说明 | 处理 |
|---|---|---|
| `/proc/self/maps` 里属性区那几行从 `/dev/__properties__/<ctx>` 变成 shmem 名（`/<ctx> (deleted)` 之类） | `MAP_FIXED` 换文件后 `d_path` 变了 | ① 接受（本 SDK 的 `mpls` 只扫 frida/lsposed 关键字，不核对属性区路径）；② 要更干净就 hook `show_map_vma`，把这几行打回原路径（多一个 hook，二期再做） |
| 映射权限 `r--p` 不变 | 我们传的就是 `PROT_READ` | 无需处理 |
| `smaps` 里 inode 变了 | 文件换了必然变 | 同上 |
| `TracerPid` | 本方案不 ptrace | 无 |
| 内核 hook 本身 | syscall 表/入口 hook 对用户态不可见 | 无（但内核完整性检测另说） |

---

## 6. 验证步骤（金丝雀）

1. `kpm.conf` 里把 `ro.build.host` 设成 `canary-xyz`；
2. 载入 KPM，`dmesg | grep proparea` 看到 `ready` + 每条 `swap`；
3. 打开目标 app，抓 `s0`/`s37`（同一 `ro.build.flavor` 的两条路径：getprop 与直读）——**必须相等**且等于画像；
4. `adb shell getprop ro.build.host` → 真值（隔离性）；
5. 另一个 app / system_server 读同 key → 真值；
6. `adb shell cat /proc/<app_pid>/maps | grep properties` → 应看到 shmem 名（这是本方案的代价）；
7. 连续冷启 20 次，无 SIGSEGV/ANR。

---

## 7. 风险表

| 风险 | 影响 | 缓解 |
|---|---|---|
| `vm_mmap` 失败后属性区丢失 | app 立刻 SIGSEGV | 立即用 `orig_file` 同地址回滚；失败则 `send_sig(SIGKILL)` 让该进程干净退出，不影响系统 |
| 在错误的上下文调用 `vm_mmap`（持锁/原子上下文） | 死锁/panic | 只在 `setresuid` syscall after 里调用；不在 `commit_creds` 里直接调 |
| 多线程 | setresuid 时子进程只有主线程 | 无需额外加锁；仍建议 `mmap_read_lock` 收集、`vm_mmap` 自带写锁 |
| GKI 符号被裁 | `vm_mmap`/`shmem_file_setup` 找不到 | 上机前 §4 核对；KPM 可用 kallsyms 兜底 |
| 目标 app 有多进程 | 每个进程各触发一次 `setresuid` | 天然覆盖 |
| app 在 `setresuid` 前读过属性（如 libselinux 内部） | 那几次读到真值 | 不影响 SDK：app 代码在 specialize 之后才开始跑 |
| maps 痕迹 | 见 §5 | 二期 hook `show_map_vma` |

---

## 8. 与现有代码的关系

| 文件 | 作用 | 本方案改动 |
|---|---|---|
| `src/kpm/prop_area.kpm.c` | H2：`openat` fd 注入（getprop 子进程） | 复用它的镜像构建与配置解析 |
| 新增 `src/kpm/vma_swap.c`（约 120 行） | H1：`setresuid` + `vm_mmap` 覆盖 | 新文件，不碰现有模块 |
| `src/prop_overlay.cpp`（用户态 COW） | 兜底/对照实验 | 可保留，用于对比"内核 vs 用户态"两种实现的检测面 |

工作量：K0 环境 1–2 天；H1 实现 2–3 天；回滚与稳定性 2–3 天；验证 1 天。**合计 6–9 人日**。

---

## 9. 一句话总结

**可行**：zygote 子进程在 specialize 时会调 `setresuid(uid,uid,uid)`（AOSP 证据），fork 后它的 VMA 是自己的一份（`dup_mmap`），缺页时内核只认 `vma->vm_file`（`shmem_fault` 证据）。
所以在 `setresuid` 的 after 里，对目标 uid 的进程执行 `vm_mmap(我们的 shmem 镜像, 原地址, PROT_READ, MAP_SHARED|MAP_FIXED, 0)`，属性区就被换成假值——**地址不变、不需要 zap、不需要改 vm_file、不碰 zygote、不影响其他进程**。配套再用 `openat` fd 注入覆盖 `getprop` 子进程，两条路共用同一份镜像。
