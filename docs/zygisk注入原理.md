# Zygisk 注入原理（源码级）与自研注入器设计

> 目的：把 Magisk 内置 Zygisk 的注入链路拆到"可以直接抄进简历/面试讲 20 分钟"的粒度，
> 并给出**不走 native-bridge** 的自研 ptrace 注入器设计（避开这份采集器已有的 `NativeBridgeError` 检测）。
>
> 全部结论来自 Magisk master 源码：
> `native/src/core/zygisk/{entry.cpp,hook.cpp,module.cpp,zygisk.hpp}`、
> `native/src/core/zygisk/jni_hooks.hpp`、`native/src/core/zygisk/daemon.cpp`（zygiskd）。

---

## 1. 一句话概括

**Magisk 的 Zygisk 不是 ptrace 注入，而是"伪装成 native bridge"**：
改 `ro.dalvik.vm.native.bridge` → zygote 主动 `dlopen("libzygisk.so")` → 在 `isCompatibleWith()` 回调里用 PLT hook 抢到控制权 → 再用 `RegisterNatives` 换掉 `Zygote` 的三个 JNI native 方法 → 之后每次 fork 都在自己的实现里加载模块。

---

## 2. 启动时序（源码注释里的图，翻成人话）

```
libnativebridge                libandroid_runtime                 zygisk                    libart
      │                               │                              │                          │
      │                               │  AndroidRuntime::start       │                          │
      │                               ├─────────────────────────────►│                          │
      │                               │                        LoadNativeBridge                 │
      │◄──────────────────────────────┼──────────────────────────────┘                          │
      │                               │                              │                          │
      │  dlopen("libzygisk.so")        │                              │                          │
      ├──────────────────────────────►│  NativeBridgeItf             │                          │
      │                               │  → isCompatibleWith()        │                          │
      │                               │        └──► hook_entry()     │                          │
      │                               │               └──► hook_plt()│                          │
      │                               │                              │                          │
      │  dlclose(libzygisk)            │                              │                          │
      ├──────────────────────────────►│  (PLT hook 截住)              │                          │
      │                               │      post_native_bridge_load()                          │
      │                               │        ├─ 回溯栈拿 LoadNativeBridge + RuntimeCallbacks  │
      │                               │        └─ 必要时加载"真正的" native bridge              │
      │                               │                              │                          │
      │                               │  strdup("ZygoteInit")        │                          │
      │                               ├─────────────────────────────►│ hook_zygote_jni()        │
      │                               │                              │  RegisterNatives 换 3 个  │
      │                               │                              │  Zygote native 方法       │
      │                               │                              │                          │
      │                               │        JVM 启动，ZygoteInit.main                          │
      │                               │                              │                          │
      │                               │  nativeForkAndSpecialize     │                          │
      │                               ├─────────────────────────────►│ fork_pre / run_modules_pre│
      │                               │                              │  android_dlopen_ext(fd)  │
      │                               │                              │  onLoad/preAppSpecialize │
      │                               │                              │                          │
      │                               │  pthread_attr_destroy        │                          │
      │                               ├─────────────────────────────►│ restore_plt_hook         │
      │                               │                              │  dlclose(self)           │
```

---

## 3. 逐阶段拆解

### 阶段 0：magiskd 准备好"桥"

- 常量 `NBPROP` = `ro.dalvik.vm.native.bridge`，值形如 `"libzygisk.so"`（`ZYGISKLDR`）。
- 这个属性必须**在 zygote 启动前**设好（Magisk 在 `post-fs-data` 阶段用 `resetprop` 写，因为 `ro.*` 只能那时改）。
- 于是 zygote 的 `AndroidRuntime::start()` 会走 `LoadNativeBridge()` 分支 —— **这是整个方案的前提，也是它最大的特征**。

### 阶段 1：zygote 主动加载我们

`LoadNativeBridge()` 用 `dlopen` 打开桥库，`dlsym("NativeBridgeItf")` 拿到一个 `NativeBridgeCallbacks` 结构体。Magisk 在桥库里定义：

```cpp
// entry.cpp
extern "C" NativeBridgeCallbacks NativeBridgeItf {
    .version = 2,
    .isCompatibleWith = [](auto) {
        zygisk_logging();
        hook_entry();      // ★ 全部注入逻辑的入口
        return false;      // ★ 故意返回 false：让 ART 认为桥不兼容 → CloseNativeBridge(true)
    },
};
```

`return false` 是刻意设计：
- 让 ART 不再尝试把 app 的 dex 交给 native bridge 翻译（Android 本来也不需要）；
- 代价是 `had_error = true` → `NativeBridgeError()` 永久为真 —— **这正是你采集文档里 `mg_msg` 段在查的东西**。

### 阶段 2：`hook_entry()` → `hook_plt()`

```cpp
void hook_entry() { default_new(g_hook); g_hook->hook_plt(); }
```

`hook_plt()` 扫描 `/proc/self/maps`，拿到 `libandroid_runtime.so` 与 `libnativebridge.so` 的 `(dev, inode)`，用 **LSPlt** 给 6 个符号打 PLT hook：

| 符号 | 所在库 | 用途 |
|---|---|---|
| `dlclose` | libnativebridge.so | `LoadNativeBridge` 的最后一步；在这里**回溯调用栈**，拿到 `LoadNativeBridge` 函数地址与 `NativeBridgeRuntimeCallbacks*`（用于后面 `getNativeMethods`）；顺带恢复"被我们顶掉的真正桥"（x86 设备上的 ARM 翻译层） |
| `fork` | libandroid_runtime.so | 让 Zygote 的 fork 走我们的实现（缓存 pid，把原 fork 短路） |
| `unshare` | libandroid_runtime.so | 应用进程 `CLONE_NEWNS` 后执行 denylist unmount |
| `selinux_android_setcontext` | libandroid_runtime.so | 进程进入 app 域之前的最后一刻（预取 logd） |
| `strdup` | libandroid_runtime.so | 卡时机：运行时 `strdup("com.android.internal.os.ZygoteInit")` 时调 `hook_zygote_jni()` |
| `__android_log_close` | libandroid_runtime.so | fork 后关闭 logd fd，防止子进程写坏 |

> 为什么用 PLT 而不用 inline hook？因为 PLT 只改调用方的 GOT，不动被调函数入口字节 —— 和我们在 v0.2 里"不碰 `.text`"的思路一致，能过入口机器码采样。

### 阶段 3：`hook_zygote_jni()` —— 换 JNI 方法

```cpp
jclass clazz = env->FindClass("com/android/internal/os/Zygote");
// 1) 备份原方法表（通过 NativeBridgeRuntimeCallbacks::getNativeMethods）
auto old = get_jni_methods(env, clazz);
// 2) 用 RegisterNatives 覆盖
hook_jni_methods(env, clazz, fork_app_methods);        // nativeForkAndSpecialize
hook_jni_methods(env, clazz, specialize_app_methods);  // nativeSpecializeAppProcess
hook_jni_methods(env, clazz, fork_server_methods);     // nativeForkSystemServer
```

细节：
- 不能用 `RegisterNatives` 的返回值判断签名，因为 `getNativeMethods` 返回的签名格式非标准 → 代码里的做法是"逐个 `RegisterNatives` 一次，再对比新方法表里的 `fnPtr` 找到对应的旧 `fnPtr`"。
- 备份的 `fnPtr` 存进 `fork_app_methods[i].fnPtr`，原函数通过它调用。
- 这一步只能在"Zygote natives 注册完成、`ZygoteInit.main` 之前"做，所以用 `strdup` 卡点（`post_native_bridge_load` 里做会被 runtime 覆盖，源码注释明确说了）。

### 阶段 4：每次 fork 的 pre/post

```cpp
void ZygiskContext::nativeForkAndSpecialize_pre() {
    process = env->GetStringUTFChars(args.app->nice_name, nullptr);   // 进程名
    flags |= APP_FORK_AND_SPECIALIZE;
    fork_pre();                    // 自己 fork（PLT 的 fork 钩子把原 fork 短路）
    if (is_child()) app_specialize_pre();   // 子进程里加载模块
    sanitize_fds();                // 关掉除白名单外的所有 fd
}
void ZygiskContext::nativeForkAndSpecialize_post() {
    if (is_child()) app_specialize_post();  // postAppSpecialize + tryUnload
    fork_post();
}
```

`app_specialize_pre()` → `run_modules_pre()`：

```cpp
// 从 magiskd 收模块 .so 的 fd（不是路径！）
owned_fd fd = get_module_info(args.app->uid, module_fds);
for (int i = 0; i < fds.size(); ++i) {
    android_dlextinfo info{ .flags = ANDROID_DLEXT_USE_LIBRARY_FD, .library_fd = fd };
    void* h = android_dlopen_ext("/jit-cache", RTLD_LAZY, &info);   // ★ 从 fd 加载
    void* e = dlsym(h, "zygisk_module_entry");
    modules.emplace_back(i, h, e);
}
for (auto& m : modules) m.onLoad(env);          // 模块拿到 Api + JNIEnv
for (auto& m : modules) m.preAppSpecialize(args.app);
```

**关键**：`android_dlopen_ext` 的第一个参数只是"名字"，真正的内容来自 fd。所以 **Magisk 的 Zygisk 模块在 maps 里通常显示为 `/jit-cache`**（不同 linker 版本也可能是 `/jit-cache` 之外的匿名名），不是 `/data/adb/modules/...`。
（你采集文档里出现 `/data/adb/modules/zygisk_lsposed/zygisk/arm64-v8a.so`，说明那是 **Zygisk Next** 之类按路径加载的实现，不是 Magisk 内置 Zygisk。）

### 阶段 5：卸载

```cpp
ZygiskContext::~ZygiskContext() {
    g_ctx = nullptr;
    if (!is_child()) return;
    g_hook->should_unmap = true;
    g_hook->restore_zygote_hook(env);   // 还回原来的 JNI 方法
    g_hook->hook_unloader();            // hook libart.so 的 pthread_attr_destroy
}

// 为什么不能直接 dlclose 自己：
// dlclose 返回时会回到"已经被 unmap 的代码"，直接段错误。
// 所以钩 pthread_attr_destroy（VM 起线程时会被调用），
// 在里面 restore_plt_hook() 之后用 [[clang::musttail]] dlclose(self_handle)，
// 让 dlclose 直接返回到 pthread_attr_destroy 的调用者。
```

---

## 4. 这条路线为什么会被抓（对应你的采集字段）

| 痕迹 | 为什么躲不掉 | 你 doc 里的检测 |
|---|---|---|
| `ro.dalvik.vm.native.bridge` 非空 | 不设它，zygote 就不会加载桥库 | `dyn_feature` 的 props 列表里就有这一项 |
| `NativeBridgeError() == true` | `isCompatibleWith` 必须返回 false，否则 ART 会继续用桥 | `mg_msg` 段：`dlopen("libnativebridge.so")` + 符号 `NativeBridgeError` |
| `libzygisk.so` 相关符号 | 库名/导出符号固定 | `xp_msg`/`mpls` 的 ELF 字符串扫描 |
| 模块 .so 在 maps 里（Zygisk Next 路径加载时） | 按路径 dlopen | `mpls` → `/data/adb/modules/zygisk_lsposed/...` |

**结论**：想在"注入"这一层拿分，就要**换掉 native-bridge 这条腿**。这就是下面 ptrace 方案的动机。

---

## 5. 自研 ptrace 注入器设计（避开 native bridge）

### 5.1 与三条路线对比

| | Magisk Zygisk | Zygisk Next / OnyxZygisk | 自研 ptrace |
|---|---|---|---|
| 进 zygote 的方式 | native bridge（`ro.dalvik.vm.native.bridge`） | ptrace | ptrace |
| 是否改 `ro.*` | **是** | 否 | 否 |
| `NativeBridgeError` | **命中** | 不命中 | 不命中 |
| 模块在 maps | `/jit-cache`（fd 加载） | 常见为模块路径 | 可做到 `/memfd:...` + 尽早 unmap |
| 兼容性风险 | 低（官方维护） | 中 | 中高（时序/ABI/ROM 差异） |
| 简历价值 | 低（用 API） | 中（别人实现） | **高（自己实现）** |

### 5.2 注入流程（arm64）

```
前置：读 /proc/<zygote_pid>/maps 找 libc.so 基址；读 /proc/<pid>/exe 确认是 app_process64
1. 等 zygote 就绪：扫描 /proc 找 cmdline == "zygote64"（或 "zygote"）
2. PTRACE_ATTACH + waitpid(WUNTRACED) → PTRACE_GETREGSET(NT_PRSTATUS)
3. 注入引导：
   a. 远程 syscall mmap(0, 0x4000, RWX, MAP_PRIVATE|MAP_ANON, -1, 0)   // 引导页
   b. PTRACE_POKEDATA 写入两段：path 字符串 + 引导 shellcode（或直接用 PTRACE_SETREGS 调函数）
   c. 远程调用 __loader_dlopen(memfd_path, RTLD_NOW) 或 android_dlopen_ext
      实现：把 libc 里 __loader_dlopen 地址 + 参数按 AAPCS64 摆到 x0..x3，
            pc 设为该函数，lr 设为 0 或一个"陷阱地址"，PTRACE_CONT 后等 SIGSEGV 停住
   d. 从 x0 读回 so handle；远程调用 dlsym(handle, "gaiji_entry")；再调用它
4. 引导 .so 的 gaiji_entry 里：
   - 找 JNIEnv（JNI_GetCreatedJavaVMs）
   - RegisterNatives 替换 Zygote.nativeForkAndSpecialize / nativeSpecializeAppProcess
     （与 Zygisk 阶段 3 相同，但不需要 native bridge 的 RuntimeCallbacks，
       直接用 env->RegisterNatives + 自己保存旧 fnPtr）
5. 恢复 regs → PTRACE_DETACH（确保 TracerPid 归零）
6. 之后每次 fork：pre 阶段读 nice_name → 命中目标包名 → dlopen 我们的 runtime（memfd）→ 打补丁
```

### 5.3 必须处理的坑（面试会问）

1. **32/64 位两个 zygote**：`zygote64` 与 `zygote` 都要注入，模块 .so 各编一份。
2. **注入时机**：必须在 `Zygote.nativeForkAndSpecialize` 被 `register_jni_procs` 注册之后、`ZygoteInit.main` fork 之前。太早拿不到方法表，太晚第一个 app 已经 fork 出去了。
3. **远程调用约定（AAPCS64）**：x0-x7 传参，`sp` 要 16 字节对齐，`lr` 设成一个"返回即崩"的地址，靠 `waitpid` 捕获 SIGSEGV 判断返回。
4. **SELinux**：注入器跑在 root 域（magiskd/ksu），zygote 是 `u:r:zygote:s0`；`PTRACE_ATTACH` 需要 `ptrace` 权限 + 目标未被其他 tracer 占用。
5. **memfd**：`memfd_create("jit-cache", MFD_CLOEXEC)` + `write` + `android_dlopen_ext("/proc/self/fd/N")`，避免文件路径进 maps；注意 `MFD_CLOEXEC` 会让 exec 后 fd 消失，但我们已经 dlopen 了。
6. **unmap**：打补丁是纯数据操作（属性区 COW / JNI 字段），所以可以在 post 之后 `dlclose` 自己，maps 干净；一旦留了 inline hook（如 D1 的 popen），就不能 unmap。
7. **TracerPid**：注入期间 zygote 的 `/proc/<pid>/status` 里 `TracerPid` 非 0；窗口越短越好，且不要注入目标 app 本身。
8. **崩溃隔离**：引导页/远程调用出错会带走 zygote → 整个系统重启（soft reboot）。所有远程调用都要有"超时 + 回滚寄存器"。

### 5.4 验证清单

| 检查 | 期望 |
|---|---|
| `adb shell ps -A \| grep zygote` | 注入后 zygote 仍存活 |
| `adb shell cat /proc/<zygote>/status \| grep Tracer` | `0` |
| `adb shell cat /proc/<zygote>/maps \| grep -i gaiji` | 无（用 memfd + unmap） |
| `adb logcat -s gaiji` | `preAppSpecialize: proc=... enabled=1` |
| 目标 app 的 `mg_msg` | 不含 `NativeBridgeError` |
| `adb shell getprop ro.dalvik.vm.native.bridge` | 空（证明没走 native bridge） |

---

## 6. 自研注入器 vs 直接用 Zygisk API：怎么在简历里讲

- 直接用 Zygisk API：你能讲"模块生命周期"，但讲不了"怎么进 zygote"。
- 自研 ptrace 注入：你能讲**进程内存注入（PTRACE_POKEDATA / 远程调用约定）**、**JNI 方法表替换**、**memfd 加载**、**注入痕迹消除**，以及**为什么 native-bridge 方案必然被 `NativeBridgeError` 抓到** —— 这四点正好覆盖面试官对"底层能力"的追问。
- 加分：把两种注入方式跑同一份采集 APK，给出"检测项命中数 5 → 1"的对比数据（这就是工程结论，不是"我做了个模块"）。
