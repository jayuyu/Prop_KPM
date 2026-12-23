<div align="center">

# Prop_KPM

**让目标 App 看到另一台设备，其他进程仍看到真实设备。**

基于 [KernelPatch](https://github.com/bmax121/KernelPatch) 的内核级 Android 系统属性伪装模块。

[![Release](https://img.shields.io/github/v/release/jayuyu/Prop_KPM?style=flat-square&logo=github&label=release)](https://github.com/jayuyu/Prop_KPM/releases/latest)
[![License](https://img.shields.io/github/license/jayuyu/Prop_KPM?style=flat-square&label=license)](LICENSE)
![Android](https://img.shields.io/badge/Android-10%2B-3DDC84?style=flat-square&logo=android&logoColor=white)
![Architecture](https://img.shields.io/badge/arch-arm64-5C6BC0?style=flat-square)

[安装](#安装) · [工作原理](#工作原理) · [配置](#配置参考) · [实测与限制](#实测与兼容性) · [构建](#从源码构建) · [排错](#常见问题与排错)

<img src="images/console.png" width="300" alt="Prop_KPM 改机控制台界面">

</div>

## 为什么是 Prop_KPM

Android 属性不只有 `getprop` 一种读法。Java `SystemProperties`、JNI `__system_property_get/find/read` 和直接解析 `/dev/__properties__/...` 的工具，最终会走向两条路径：

- 读进程从 zygote 继承下来的属性区 **mmap**
- 打开 `/dev/__properties__/<ctx>` 后直接 `read()`

Prop_KPM 把修改点放在内核，不替换用户态的读取函数，也不需要向目标 App 注入模块：

- **按进程隔离**：`scope=app` 只改变目标 UID 进程看到的属性，shell 和其他 App 保持真值。
- **整机伪装**：`scope=all` 直接改写真实属性区；开机时在 zygote 启动前完成，系统设置与 App 看到同一套值。
- **双路径覆盖**：继承的 VMA 映射与后续 `openat` 都做了处理，也能应对 App fork / exec 子进程。
- **可选 Build 改写**：`buildmem=1` 进一步同步进程内 `Build.*` / `Build.VERSION.*` 静态字段。
- **可视化控制台**：在「改机控制台」里选作用域、勾选 App、改字段，保存并重载。

效果可以简单记成：

```text
目标 App（UID 10310）  →  ro.product.model = SM-S918B
其他进程（UID 2000）   →  ro.product.model = Pixel 6
```

同一台设备、同一时刻，两种视角互不影响。

---

## 安装

### 前置条件

| 项目 | 要求 |
|---|---|
| Root 方案 | [KernelSU](https://github.com/tiann/KernelSU) 或 [APatch](https://github.com/bmax121/APatch) |
| 内核依赖 | 已安装 [KernelPatch](https://github.com/bmax121/KernelPatch)，`kpatch` 可用 |
| 设备架构 | arm64，只覆盖 64 位进程 |
| 系统版本 | 实测 Android 13；`buildmem` 依赖 Android 10+ 的 ART String 布局 |

### 快速开始

1. 前往 [Releases](https://github.com/jayuyu/Prop_KPM/releases/latest)，下载 `PropKPM-ksu-v*.zip`。
2. 在 KernelSU / APatch 中选择「从本地安装」，安装该 zip 后**重启设备**。模块自带 KPM、root 助手和控制台 APK。
3. 在 `/sdcard/Download/GaijiCtrl.apk` 安装控制台（也可以用 `adb install -r GaijiCtrl-debug.apk`）。开机早期 FUSE 未就绪时，守护进程会在系统启动后补拷 APK，稍等片刻即可。
4. 打开「改机控制台」，选择「整机」或「仅选中 App」，修改字段，点击 **保存并重载**。单 App 模式随后在应用行尾点击 ⟳ 重启目标 App。

> [!IMPORTANT]
> **单 App 模式保存后需要重启目标 App。** 属性区映射按进程建立，已经运行的进程会继续使用旧映射；整机模式会在重启设备后重新初始化 `Build.*`。

> [!TIP]
> 更新版本时，先在 KernelSU / APatch 中重新安装新的模块 zip 并重启，再安装随包分发的控制台 APK。

---

## 工作原理

核心思路：**属性读取最终会落到某一块数据上，那就让目标进程读到另一块数据。**

```mermaid
flowchart TD
    UI["改机控制台<br/>选择作用域与字段"] -->|"配置 + 请求文件"| D["root 助手<br/>校验 · 补全 ctx · 备份"]
    D -->|"kpatch ctl0 reload"| K["内核模块 Prop_KPM"]
    K --> M{"scope"}
    M -->|"app（默认）"| A["目标进程：替换继承的 VMA<br/>后续 openat：replace_fd"]
    M -->|"all"| G["直接改写真实属性区<br/>开机时先于 zygote"]
    A --> R["目标 App 读到配置值"]
    A -.->|"buildmem=1"| B["同步 Build.* 静态字段"]
    B --> R
    G --> W["所有进程读到配置值"]
```

### 两种作用域

| 作用域 | 修改对象 | 生效范围 | 生效时机 |
|---|---|---|---|
| `scope=app`（默认） | 目标 UID 进程的 VMA 与属性区 fd | 仅配置的 App | 目标 App 重启后 |
| `scope=all` | `/dev/__properties__/` 真实 tmpfs 共享页 | 整机所有进程 | 开机阶段先于 zygote；也可在控制台热重载 |

### 单 App 模式：两条读取路径都覆盖

**① 继承映射：替换 VMA**

App 由 zygote fork 而来，zygote 很早就把属性区 `mmap` 到了自己的地址空间，App 会原样继承这份只读映射。进程内 `SystemProperties`、反射和 bionic 的 `__system_property_get/find/read` 通常直接读这块内存。

模块在 `setresuid` / `setuid` / `prctl` / `openat` 返回后检查当前 UID，命中配置时：

1. 用 `find_vma` 找到 `/dev/__properties__/<ctx>` 对应的只读 VMA；
2. 用 `do_mmap(..., MAP_FIXED | MAP_SHARED)` 在**原虚拟地址**上换成改好字段的匿名 shmem 镜像；
3. App 代码和内存指针保持不变，后续读取自然落到假镜像上。

**② 新 open：替换 fd**

App 新开的 `getprop` 子进程、JNI 里直接 `open()` 的工具会重新打开属性区。`after_openat` 命中 `/dev/__properties__/<ctx>` 的只读打开后，用 `replace_fd` 把 fd 指向假镜像。

每次 open 都会新建独立镜像，让每个 `struct file` 拥有自己的 `f_pos`，避免共享读游标停在 EOF 导致后续读取失败。写模式打开以及 `properties_serial`、`property_info` 会被跳过。

**fork / exec 时**

- **fork 不 exec**：子进程继承父进程已经替换好的假 VMA，继续读到假值；`clone` 钩子在子进程侧清理模块锁，避免从父进程继承锁状态后死锁。
- **fork 后 exec**：地址空间被重建，之前的映射随之消失；新程序重新 `openat` 属性区时，按它当前的 UID 命中配置并替换 fd。
- **UID 改变**：作用域按 UID 判断，不按父子关系继承。UID 离开目标列表后再 exec，新打开的属性区按真实值读取。

**路径一致性**

`readlinkat` 和 `d_path` 的 hook 负责整理替换后的 `/proc` 视图，避免 fd 链接或 `/proc/self/maps` 里露出假 tmpfs 路径 / `(deleted)` 痕迹。

### 整机模式：直接改写真实属性区

`scope=all` 在启动早期（`post-fs-data`）直接把真实属性区共享页里的配置 key 改掉。zygote 随后读到假值，所有进程看到的结果一致，不需要 VMA 或 fd 替换。

修改前会按 key 备份原值；停用、切回单 App 模式或卸载时逐 key 还原，系统运行期间改过的其他属性保持原样。

### 为什么还要 `buildmem`

`Build.MODEL`、`Build.BRAND`、`Build.VERSION.SDK_INT` 等是 Java 启动时从属性初始化出来的静态字段，可以理解为**启动时抄进笔记的副本**：

- 只改属性区，后续 `SystemProperties.get` 会变，但已经初始化的 `Build.*` 仍保留旧值。
- `scope=all` 在 zygote 启动前完成改写时，`Build.*` 初始化也会读到假属性。
- 单 App 模式只替换目标进程的属性区映射；`Build.*` 需要 `buildmem=1`，由守护进程跟踪 pid 并调用 `ctl0 sync` 直接改写目标进程内存。

`buildmem` 默认关闭，属于实验性能力；`ro.product.*` 等属性层伪装不依赖它。

<details>
<summary><b>实现细节：镜像、字段布局与数据文件</b></summary>

### 属性区镜像

- 属性区 file 由 128 字节 header 和 `prop_info` 条目组成；条目包含 `serial`、内联 `value[92]` 和属性名。
- 镜像构造读取真实属性区，保留原结构，仅改写配置 key 的值并更新 serial；原本走长属性存储的条目会跳过。
- 每个 ctx 的缓存镜像用于 VMA 替换；真实区 `bytes_used` / `serial` 变化或约 1 秒 TTL 到期时重建。`openat` 路径按需 `build_fresh`，因此 fd 之间不共享读游标。
- `ctx` 缓存槽上限 64，属性键上限 512；Android 属性名和值还受自身格式限制。

### Build 字段动态布局

- `tools/layout/` 的小 dex 由 `app_process` 在设备上反射真实的 `Build` / `Build.VERSION`，按 ART 静态字段布局规则生成 `/data/adb/kp-next/build_layout.conf`（`FIELD <Build|VERSION> <名字> <类型> <偏移>`）。系统 SDK 变化或文件缺失时由守护进程重新生成；失败时回退内置 Android 13 表。
- `/data/adb/kp-next/build_fields.map` 维护属性 ↔ 字段映射和派生规则，例如 `ro.build.version.sdk → SDK / SDK_INT / RESOURCES_SDK_INT`、`ro.build.type → IS_*`、`abilist64 → CPU_ABI*`。
- `/data/adb/kp-next/key_rules.conf` 用 `allow <键>` / `forbid <前缀>` 控制键的放行与拦截。`persist.`、`sys.`、`ro.adb.`、`ro.secure`、`ro.crypto.` 等默认受保护。
- 映射、规则与布局都是设备侧数据文件，可以修改后 reload，无需重编 KPM。

</details>

---

## 配置参考

配置文件位于 `/data/adb/kp-next/prop_area.conf`，通常由控制台生成，无需手动维护：

```ini
# app：仅对 package 对应 UID 生效（默认）；all：整机生效
scope=app

# 守护进程会按属性键自动补全 ctx，也可显式指定，可多行
ctx=u:object_r:build_prop:s0
package=com.example.app

# 普通属性
ro.product.model=SM-S918B

# build.* 会映射到对应属性，并用于 Build 字段联动
build.MODEL=SM-S918B

# 可选：启用 Build.* 进程内存改写，默认关闭
buildmem=1
```

| 配置项 | 说明 |
|---|---|
| `scope` | `app` 或 `all`；每次 reload 重新读取 |
| `ctx` | 属性区域名，可多行；整机模式只改这里列出的区域，单 App 模式通常会预构建 |
| `package` | 可多行，通过 `/data/system/packages.list` 解析成 UID；控制台限 64 个，内核表上限 128 |
| `build.*` | `build.MODEL=值` 等字段会自动映射并补充对应属性；显式写的属性优先 |
| `buildmem` | 写 `1` 开启 Build 内存改写（实验性）；默认 `0` |

**容量上限**

| 项 | 上限 |
|---|---|
| 属性名 | 31 字符 |
| 属性值 | 91 字符 |
| 单次配置字段数 | 512（`MAX_KEYS`） |
| 配置 App 数 | 64（控制台限制；内核 `MAX_PKGS` / `MAX_UIDS` 128） |
| ctx 缓存槽 | 64（`MAX_CTX`） |

显式属性优先于 `build.*` 自动映射：同时写 `ro.product.model=SM-S918B` 与残留的 `build.MODEL=S` 时，最终值为 `SM-S918B`。

---

## 项目组成

| 组件 | 位置 | 职责 |
|---|---|---|
| 内核模块 | [`src/kpm/`](src/kpm) | 7 个 `.c` + 1 个头文件；配置解析、镜像构造、VMA/fd 替换、整机属性区改写、Build 内存改写 |
| root 助手 | [`app-ctrl/daemon/gaiji_ctrld.sh`](app-ctrl/daemon/gaiji_ctrld.sh) | 轮询控制台请求，校验/备份配置，自动补全 ctx，调用 `kpatch`，重启目标 App，按需同步 Build 字段 |
| 控制台 App | [`app-ctrl/`](app-ctrl) | WebView + 原生桥；页面在 `app/src/main/assets/console.html`，字段列表与映射从守护进程动态获取 |
| 开机脚本 | [`kpm-module/`](kpm-module) | `post-fs-data.sh` 在 zygote 前加载模块并重载配置；`service.sh` 启动守护进程、分发 APK |
| 构建脚本 | [`scripts/`](scripts) | KPM 编译与 root 助手部署辅助 |

**数据流**：控制台写入配置和请求 → root 助手校验、补全 `ctx`、备份并执行 `kpatch kpm ctl0 kpm-proparea reload` → 内核解析配置并更新镜像/真实属性区 → 目标 App 重启后读取新值。

<details>
<summary><b>目录结构</b></summary>

```text
src/kpm/
  pa_kern.c      内核符号解析、进程内存读写工具
  pa_conf.c      配置解析、包名到 UID、键规则
  pa_image.c     假镜像构造、缓存、真实属性区 patch / restore
  pa_prop.c      openat / readlinkat / d_path 等钩子
  pa_build.c     Build.* 静态字段改写
  pa_main.c      KPM 生命周期、ctl0 命令
  pa_scan.c      调试扫描工具
app-ctrl/
  app/           控制台 Android 工程
  daemon/        root 助手
kpm-module/      KernelSU / APatch 模块打包文件
tools/layout/    生成 Build 字段布局的 dex 源码
scripts/         构建与部署脚本
images/          README 截图
```

</details>

---

## 实测与兼容性

测试设备：**Pixel 6 · Android 13 · KernelPatch**。以下结果来自项目 README 记录的 v0.6.x 实测，跨机型、跨 ROM、跨内核时需要重新验证。

| 项目 | 结果 |
|---|---|
| 整机模式 | Samsung S918B / Xiaomi 14 两套配置各 34 字段：热重载与重启后均命中 34/34，设置型号和 `Build.MODEL` 同步 |
| 单 App 模式 | OnePlus 12 配置 / 34 字段，目标为 `com.termux`：热重载与重启后 34/34；shell 仍读到 `Pixel 6` |
| 安装与分发 | 仅安装一个 KSU 模块并重启即可就绪；控制台 APK 自动复制到 `Download/GaijiCtrl.apk` |
| 停用与切换 | `disable` 后恢复 `ro.product.model=Pixel 6`；`all → app` 逐 key 还原，`app → all` 重新生效；`sys.boot_completed` 等系统属性未受影响 |
| 稳定性 | 整机空闲 15 秒内属性相关 `avc denied` 为 0；开机后 `MemAvailable` 约 3.1–4.0 GB，无持续增长 |
| 性能 | 100 次 `getprop`（含进程启动）约 2–3 秒 |

<details>
<summary><b>查看 4 轮安装测试记录</b></summary>

| 轮次 | 模式 | 配置 | 结果 |
|---|---|---|---|
| 1 | 整机 | Samsung S918B / 34 字段 | 热重载 34/34；重启后 34/34；设置型号 `SM-S918B`；`Build.MODEL` 同步 |
| 2 | 整机 | Xiaomi 14 / 34 字段 | 热重载 34/34；重启后 34/34；设置型号 `23127PN0CC`；`Build` 同步 |
| 3 | 单 App | OnePlus 12 / 34 字段（`com.termux`） | 热重载 34/34；重启后 34/34；shell 仍读真值 `Pixel 6` |
| 4 | 整机 | 重装模块后 Samsung 配置 | 模块 / 助手 / APK 自动就绪；34/34；设置型号 `SM-S918B` |

</details>

### 已知限制

> [!WARNING]
> 整机模式会影响系统服务。避免修改 `ro.hardware`、`ro.board.platform`、`ro.boot.hardware` 等硬件标识；作者实测修改 `ro.hardware` 会让 Pixel 相机 HAL 反复崩溃，严重时系统卡死。也不建议把 `Build.VERSION.SDK_INT` 调得高于真实系统值，例如 Android 13 设为 34，可能让 App / WebView 调用不存在的方法而崩溃。

- 只覆盖 64 位进程，未 hook 32 位系统调用表；`buildmem` 依赖 Android 10+ ART String 布局。
- 单 App 模式保存/重载后需要重启目标 App；已映射进程继续使用旧快照，fork 但不 exec 的子进程继承该快照。
- `buildmem` 默认关闭，大范围改写并与 App 并发时可能扰动应用堆；`ro.product.*` 属性层伪装不依赖它。
- `scope=all` 影响所有进程（含系统服务）。开机只覆盖一次；被系统重新设置的非 `ro.*` 属性需要在控制台再点一次「保存并重载」。
- 整机模式开机改写时，`Build.*` 会随 zygote 初始化一起生效；系统启动后热重载只立即改变属性读取，刷新 `Build.*` 需要重启设备，或在 `buildmem=1` 时由守护进程同步前台 App。
- 当前属性区镜像处理内联存储的短属性；长属性条目不处理。`build.prop` 文本文件不在修改范围。
- 源码中的任务、`mm_struct`、VMA、`file` 等结构体偏移针对作者测试的 `5.10.149-android13` 内核；换机型或内核版本需要重新适配，实测结果不代表通用兼容性。

---

## 从源码构建

### 内核模块

需要 Android NDK（含 aarch64 clang）和 KernelPatch 源码中的头文件；脚本默认使用 `build/KernelPatch`。

```powershell
git clone --depth 1 https://github.com/bmax121/KernelPatch build/KernelPatch
pwsh scripts/build_kpm.ps1 -KpDir build/KernelPatch -clang "<NDK>/toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe"
# 输出：build/kpmbuild/prop_area_sync.kpm
```

省略 `-clang` 时，脚本会尝试作者环境中默认的 NDK 路径及 `D:\Android\AndroidStudioSDK\ndk` 下可用的 clang。

### 控制台 App

需要 JDK 17 与 Android SDK（`compileSdk = 35`）。

```powershell
cd app-ctrl
.\gradlew.bat assembleDebug
# 输出：app/build/outputs/apk/debug/app-debug.apk
```

<details>
<summary><b>手动加载 KPM（调试用）</b></summary>

```sh
adb push build/kpmbuild/prop_area_sync.kpm /data/local/tmp/prop_area.kpm
adb shell su -c 'mkdir -p /data/adb/kp-next && cp /data/local/tmp/prop_area.kpm /data/adb/kp-next/prop_area.kpm'
adb shell su -c 'kpatch kpm load /data/adb/kp-next/prop_area.kpm'
adb shell su -c 'kpatch kpm ctl0 kpm-proparea reload'
```

不同 root 方案的 `kpatch` 路径可能不同（如 `/data/adb/ksu/bin/kpatch`、`/data/adb/ap/bin/kpatch`），按本机实际路径调整。

</details>

---

## 常见问题与排错

<details>
<summary><b>保存后目标 App 为什么还是旧值？</b></summary>

- **单 App 模式**：重启目标 App；属性区是按进程映射的，旧进程不会自动切换到新镜像。
- **`Build.MODEL` 等字段**：确认配置里 `buildmem=1`，并在控制台启用 Build 内存改写；否则只靠属性区修改不会刷新已初始化的 Java 静态字段。
- **整机模式**：属性读取可以立即生效；`Build.*` 在 zygote 启动时初始化，热改配置后需要重启设备刷新。

</details>

<details>
<summary><b>如何查看运行状态与日志？</b></summary>

```sh
adb shell su -c 'kpatch kpm list'
adb shell su -c 'kpatch kpm ctl0 kpm-proparea status'
adb shell su -c 'dmesg | grep proparea | tail -n 30'
adb shell su -c 'tail -n 80 /data/adb/kp-next/ctrld.log'
```

常用 `ctl0` 命令：`reload`（重载配置）、`disable`（停用并按 key 还原真实区）、`sync`（`buildmem=1` 时同步目标进程 Build 字段）、`status`（输出状态）。

</details>

<details>
<summary><b>系统异常或开机循环时如何恢复？</b></summary>

```sh
# 立即停用：已映射过的 App 在重启后恢复真值
adb shell su -c 'kpatch kpm ctl0 kpm-proparea disable'

# 写入禁用标志并重启；开机脚本会跳过加载
adb shell su -c 'touch /data/adb/kp-next/disable'
adb reboot
```

</details>

---

## 参与贡献

欢迎提交 [Issue](https://github.com/jayuyu/Prop_KPM/issues) 或 Pull Request。反馈问题时附上设备型号、Android 版本、内核版本、复现步骤，以及 `dmesg | grep proparea` 和 `/data/adb/kp-next/ctrld.log` 中的相关日志。

## 致谢

- [KernelPatch](https://github.com/bmax121/KernelPatch) —— KPM 模块格式与加载器
- [AOSP](https://source.android.com/) —— `bionic/libc/bionic/system_properties.cpp`、`system/core/init/property_service.cpp`
- [KernelSU](https://github.com/tiann/KernelSU)、[APatch](https://github.com/bmax121/APatch) —— 模块安装与 root 方案

## License

[GPL-2.0](LICENSE) © jayuyu
