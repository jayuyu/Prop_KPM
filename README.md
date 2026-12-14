# Prop_KPM

> 用 KernelPatch 模块（KPM）在内核层做「按进程」的 Android 属性伪装：只让配置过的 App 看到假属性，其他进程完全不受影响。

> **下载**：[Releases](https://github.com/jayuyu/Prop_KPM/releases/latest) —— `PropKPM-ksu-vX.Y.Z.zip`（KernelSU/APatch 模块，自带控制台）+ `GaijiCtrl-debug.apk`

![控制台](images/console.png)

## 它解决什么问题

风控 SDK 读设备信息不止一条路：`getprop` 子进程、Java `SystemProperties`、JNI 的 `__system_property_get/find`、直接 `open("/dev/__properties__/...")` 自己解析……

传统方案（Magisk `resetprop`、各类 Zygisk 模块）要么**全局生效**，要么**只在用户态 hook 读函数**，覆盖不全，而且会留下注入痕迹。

本项目的做法是：**不 hook 读函数，只在所有读取路径的公共入口 `openat` 上换文件句柄**。

```
App 读属性
  → open("/dev/__properties__/u:object_r:build_prop:s0")
     → 内核模块在 open 返回后，把 fd 换成一份改好字段的匿名 shmem
        → App mmap 到的是假数据，它自己不知道
```

## 效果

```
目标 App（uid 10310）  → ro.product.model = SM-S918B
普通进程（uid 2000）   → ro.product.model = Pixel 6
```

同一时刻、同一台机器，互不影响。

两种作用域（控制台里直接切）：

| scope | 生效方式 |
|---|---|
| `scope=app`（默认） | 目标 App 进程内替换从 zygote 继承的属性区 VMA（`setresuid/prctl/openat` 钩子触发，`find_vma` + `do_mmap(MAP_FIXED)`）；后续 open 属性区走 `replace_fd` 换每次新建的假镜像；`Build.*` 静态 String 另由 `buildmem=1` 改内存 |
| `scope=all` | **直接改写真实属性区**（tmpfs 共享页）：设置、App 内部、`Build.*` 全部生效；停用/切回单 App 时按 key 还原 |

> 整机模式在 post-fs-data（约 3.6s）把真实属性区改掉，zygote（约 4.2s）再读就是假值，
> 所以「关于本机 → 型号」会变成配置的机型，App 里的 `Build.MODEL` 也一致。
> 不是替换 fd，不会出现 tmpfs 上下文导致的 avc 刷屏。
>
> 单 App 模式：App 从 zygote fork，属性区 mmap 是继承来的。进程第一次进
> `setresuid` / `prctl` / `openat` 钩子时，把该进程里继承的属性区 VMA 换成假镜像，
> 所以进程内的反射、`__system_property_get/find/read/read_callback` 也读假值；
> `Build.*` 是 zygote 启动时就定型的静态 String，由 `buildmem=1` 的槽位内存改写负责。

## 整条链路

![流程](images/flow.png)

1. **控制台**：勾选 App、改字段，写成配置文件，留一个请求文件。
2. **root 助手**：常驻脚本，把配置搬到系统目录、自动补上字段所在的属性区域，再 `kpatch kpm ctl0 … reload`。
3. **内核模块（整机模式）**：开机 post-fs-data 阶段把**真实属性区**里配置过的 key 改掉（tmpfs 共享页），zygote/所有进程随后读到的就是假值；停用时按 key 还原。
4. **内核模块（单 App 模式）**：目标进程第一次进 `setresuid/prctl/openat` 钩子时，把继承的属性区 VMA 换成假镜像；之后 open 属性区时 `replace_fd` 换成每次新建的假镜像。
5. **重启目标 App**：控制台保存后**不会**自动拉起 App，需要重启时点应用行尾的 ⟳（或设置页「重启已选应用」）。整机模式改写的是共享页，已运行进程也能立刻读到；`Build.*` 这类启动时定型的常量要重启一次才刷新。

## 组成

| 组件 | 位置 | 说明 |
|---|---|---|
| 内核模块 | [`src/kpm/`](src/kpm) | 7 个 `.c` + 1 个头文件，编译成一个 `.kpm` |
| root 助手 | [`app-ctrl/daemon/gaiji_ctrld.sh`](app-ctrl/daemon/gaiji_ctrld.sh) | 轮询 App 的请求文件，执行 `kpatch`、重启目标、备份配置 |
| 控制台 App | [`app-ctrl/`](app-ctrl) | WebView + 原生桥，字段来自 `getprop` 全量列表 |

### 内核模块做了什么

- **整机模式：直接改写真实属性区**（`/dev/__properties__/<ctx>` 的 tmpfs 共享页）。
  `zygote` 启动前写完，所有进程（含设置、App 内部、`Build.*`）立刻看到假值；
  改之前按 key 备份真值，`disable` / 切回单 App / unload 时还原，不会回滚系统运行期改的其它属性
- **单 App 模式**：
  - `setresuid` / `setuid` / `prctl` / `openat` 的 after 钩子：对目标 uid 进程用 `find_vma` 找到继承的 `/dev/__properties__/<ctx>` 只读 VMA，以 `do_mmap(MAP_FIXED|MAP_SHARED)` 换成假镜像。进程内反射、`__system_property_get/find/read/read_callback` 都读到假值；
  - `openat` after 钩子：命中属性区时 `replace_fd` 换成**每次新建**的假镜像（各自独立的 `struct file` / `f_pos`），getprop 子进程、直接 `open()` 的工具也读到假值
- **镜像缓存**：每个 ctx 一份模板用于 VMA 替换；模板在真实区 header 变化或 TTL（约 1s）到期时重建。
  早期版本「每次 open 现造一份共享缓存」，`f_pos` 被用完停在末尾导致后续 `read()` 读到 EOF，已改为 open 路径按需新建
- **hook `__NR_readlinkat`（before）**：把 `(deleted)` 的假路径改回原路径
- **inline hook `d_path`**：`/proc/self/maps` 这类内核自己拼路径的场合也做同样伪装
- **`ctl0 sync`（`buildmem=1`）**：`Build.*` / `Build.VERSION.*` 静态字段的进程内存改写。
  **字段布局是动态生成的**：`tools/layout` 的小 dex 由 `app_process` 在设备上反射真实 `Build` 类，
  按 ART 静态字段布局规则（引用字段 → 8 字节对齐 long → int → short → bool，组内按 dex 字段名序）
  生成 `/data/adb/kp-next/build_layout.conf`（每行：`FIELD <Build|VERSION> <名字> <类型> <偏移>`），
  模块按它算槽位，不依赖设备 ROM 的字段表；没有清单文件时才回退内置的 Android 13 表。
  守护进程在系统 SDK 变化/清单缺失时会自动重新生成。
  **属性 ↔ 字段映射 / 派生规则也是数据文件**：`/data/adb/kp-next/build_fields.map`
  （`MAP <属性> <字段> [raw|bool|first|second|eq:<值>|codename_active]`、`ANCHOR <Build|VERSION> <属性>`），
  覆盖 `ro.build.version.sdk → SDK/SDK_INT/RESOURCES_SDK_INT`、`ro.build.type → IS_*`、`abilist64 → CPU_ABI*` 等全部派生；
  属性键放行/禁止表在 `/data/adb/kp-next/key_rules.conf`（`allow <键>` / `forbid <前缀>`）。
  两个文件都由模块/控制台资产部署、可直接改文件后 reload，无需重编 KPM；缺失时才回退内置表。
  控制台的字段↔属性联动表也改为向守护进程请求 `fieldmap` 动态获取。
  **默认关闭**，配置里显式 `buildmem=1` 才启用（控制台有开关），同时守护进程才会跟踪 target pid 做 reload/sync。
  整机模式不需要它——属性区在 zygote 启动前就改好了

属性区域采用「预构建 + 按需现造」：配置里的区域预构建成模板，其它区域在目标进程首次 open 时现场生成，**区域数量没有上限**。

## 目录

```
src/kpm/            内核模块（pa_kern / pa_conf / pa_image / pa_prop / pa_build / pa_scan / pa_main）
app-ctrl/           控制台 App（Android）+ root 助手
  app/src/main/assets/console.html   前端页面
  app/src/main/java/...              WebView + JS 桥
  daemon/gaiji_ctrld.sh              root 助手
scripts/            构建与部署脚本
images/             README 用图
```

## 构建

### 内核模块

需要 NDK（脚本里默认指向 `D:\Android\AndroidStudioSDK\ndk\26.1.10909125`，可在脚本顶部修改）和 [KernelPatch](https://github.com/bmax121/KernelPatch) 头文件（默认在 `build/KernelPatch`）。

```powershell
pwsh scripts/build_kpm.ps1
# 输出：build/kpmbuild/prop_area_sync.kpm
```

### 控制台 App

```powershell
$env:JAVA_HOME='<你的 JDK>'
cd app-ctrl
.\gradlew.bat assembleDebug
# 输出：app-ctrl/app/build/outputs/apk/debug/app-debug.apk
```

## 部署（只装一个模块 + 一个 App）

前提：设备已 root（KernelSU / APatch）并装好 KernelPatch，`kpatch` 可用。

1. **装模块**：从 [Releases](https://github.com/jayuyu/Prop_KPM/releases/latest) 下载 `PropKPM-ksu-v0.6.8.zip`，
   KernelSU → 模块 → 从本地安装 → 重启。
   模块自带内核模块、root 助手和控制台 APK；开机脚本自动加载 KPM、启动助手，
   并把 APK 复制到 `/sdcard/Download/GaijiCtrl.apk`（另存一份 `/data/local/tmp/gaiji.apk`）。
2. **装控制台**：文件管理器打开 Download 里的 `GaijiCtrl.apk` 安装一次
   （用 `adb install` 也行）。Android 13 的 SELinux 不允许开机脚本把 /sdcard 上的 APK
   交给 system_server，所以这一步必须由用户/安装器完成，模块不做 `pm install`。
3. **使用**：打开「改机控制台」→ 选「整机」或「仅选中 App」→ 改字段 → 保存并重载。
   整机模式改完建议重启一次，让 zygote 重新初始化 `Build.*`。

不需要再手动推任何脚本；`/data/adb/post-fs-data.d`、`/data/adb/service.d` 都不用碰。

<details>
<summary>手动部署（调试用，可选）</summary>

```sh
adb push build/kpmbuild/prop_area_sync.kpm /data/local/tmp/prop_area_sync.kpm
adb shell su -c 'mkdir -p /data/adb/kp-next && cp /data/local/tmp/prop_area_sync.kpm /data/adb/kp-next/prop_area.kpm'
adb shell su -c '/data/local/tmp/kpatch kpm load /data/adb/kp-next/prop_area.kpm'
adb shell su -c '/data/local/tmp/kpatch kpm ctl0 kpm-proparea reload'
```
</details>

## 配置格式

```
scope=app                         # app（默认，fd 替换）| all（整机，改写真实属性区）
ctx=u:object_r:build_prop:s0      # 可多行；整机模式只改这里列出的区域
package=com.example.app           # 可多行，最多 64（内核表 128）
ro.product.model=SM-S918B        # 属性键 = 值
build.MODEL=SM-S918B             # build.* 会自动映射到对应属性键（显式属性优先）
buildmem=1                        # 可选：启用 Build.* 进程内存改写（实验性，默认关）
```

字段限制来自 Android 属性格式本身：

| 项 | 上限 |
|---|---|
| 属性名 | 31 字符 |
| 属性值 | 91 字符 |
| 单次配置字段数 | 512（`MAX_KEYS`，可调） |
| 配置 App 数 | 64（控制台限制；内核 `MAX_PKGS/MAX_UIDS` 128） |

显式写的属性优先于 `build.*` 自动映射：配置里同时存在 `ro.product.model=SM-S918B` 和残留的
`build.MODEL=S` 时，最终是 `SM-S918B`（旧版本会被后者覆盖成 `S`）。

## 实测（Pixel 6 / Android 13 / KernelPatch）

2026-12 这轮按「一个 KSU 模块 + 一个控制台 APK」的方式重装后测了 4 轮，每轮 34 个字段：

| 轮次 | 模式 | 配置 | 结果 |
|---|---|---|---|
| 1 | 整机 | Samsung S918B / 34 字段 | 热重载 34/34；重启后 34/34；设置型号 `SM-S918B`；`Build.MODEL` 同步 |
| 2 | 整机 | Xiaomi 14 / 34 字段 | 热重载 34/34；重启后 34/34；设置型号 `23127PN0CC`；`Build` 同步 |
| 3 | 单 App | OnePlus 12 / 34 字段（com.termux） | 热重载 34/34；重启后 34/34；shell 仍读真值 `Pixel 6`（隔离正确） |
| 4 | 整机 | 重装模块后 Samsung 配置 | 模块/助手/APK 全自动就绪；34/34；设置型号 `SM-S918B` |

其他：

| 项目 | 结果 |
|---|---|
| 模块独立部署 | 删掉 `post-fs-data.d` / `service.d` 手动脚本后，只靠 KSU 模块安装 + 重启即可工作 |
| APK 分发 | 模块开机把 APK 复制到 `Download/GaijiCtrl.apk`（FUSE 就绪后由助手补拷），用户点一次安装 |
| 停用还原 | `ctl0 disable` 后 `ro.product.model` 回到 `Pixel 6`，`sys.boot_completed` 等系统属性不受影响 |
| 作用域切换 | `all → app` 逐 key 还原；`app → all` 立即重新生效 |
| AVC / 日志 | 整机空闲 15 秒：属性相关 `avc denied` **0** 条 |
| 内存 | 整机开机后 `MemAvailable` 约 3.1–4.0 GB，无持续增长 |
| 性能 | 100 次 `getprop`（含进程启动）约 2–3s |

## 已知限制

1. 只 hook 了 64 位 syscall 表，32 位进程不覆盖；
2. `Build.*` 字段布局默认由设备上生成的 `build_layout.conf` 提供（`tools/layout` 的 app_process 小工具）；生成失败时才回退内置 Android 13 表；
   String 布局按 Android 10+ 的 `count_=(length<<1)|flag` 处理（UTF-16 串跳过，改写时清 `hash_code_`）；
3. 整机模式改的是真实属性区：**所有**进程都会看到假值（包括系统服务）；停用/重启会恢复；
4. 单 App 模式在目标进程第一次进 `setresuid/prctl/openat` 钩子时换 VMA；模块重载/保存配置前已经启动的 App 需要重启一次才生效；
5. `Build.*` 进程内存改写默认关闭（`buildmem=1` 才开）；大范围 retarget/数组改写与 App 线程并发时可能扰动应用堆，建议只在需要时开；
6. `build.prop` 文件是另一份数据源，不在本方案范围内；
7. 直接 `read()` 属性区的工具：每次 open 都是独立镜像，`f_pos` 互不影响；VMA 替换给继承映射用的是共享模板镜像，Android 自己读属性走 mmap 不受影响；
8. 整机模式下 `getprop` 读到的也是假值（真实值只存在内核的 key 备份里），控制台的「原值」会显示当前值；
9. 整机改写在开机时做一次：之后被系统重新 set 的非 `ro.*` 属性（实测 `gsm.version.baseband`）会回到真值；
   需要时在控制台再点一次「保存并重载」即可重新覆盖；
10. **不要改 `ro.hardware` / `ro.board.platform` 这类硬件标识**。实测把 `ro.hardware` 改成 `qcom` 后，
    Pixel 相机 HAL 每次启动都 abort（`OrioleDeviceContext does not support current device qcom`），
    整机模式下会反复崩溃、把系统拖到卡死/触摸无响应。模块只告警不阻止，删掉这一行即可恢复；
    已经卡死时：`touch /data/adb/kp-next/disable` 后重启，或 `kpatch kpm ctl0 kpm-proparea disable` 立即还原；
11. `Build.VERSION.SDK_INT` 等 int/bool/long 字段现在也会被 `buildmem` 改写（按布局清单偏移）；
    把 `SDK_INT` 改得比系统真实值高可能让 App 按更高 API 调不存在的方法（实测 Android 13 上设 34 会让 WebView `NoSuchMethodError`），这种值请谨慎设。

## 致谢

- [KernelPatch](https://github.com/bmax121/KernelPatch) —— KPM 模块格式与加载器
- [AOSP](https://source.android.com/) —— `bionic/libc/bionic/system_properties.cpp`、`system/core/init/property_service.cpp`

## License

GPL-2.0（内核模块需与 GPL 内核代码交互）。
