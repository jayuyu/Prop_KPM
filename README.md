# Prop_KPM

> 用 KernelPatch 模块（KPM）在内核层做「按进程」的 Android 属性伪装：只让配置过的 App 看到假属性，其他进程完全不受影响。

![控制台](docs/images/console.png)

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

## 整条链路

![流程](docs/images/flow.png)

1. **控制台**：勾选 App、改字段，写成配置文件，留一个请求文件。
2. **root 助手**：常驻脚本，把配置搬到系统目录、自动补上字段所在的属性区域，再 `kpatch kpm ctl0 … reload`。
3. **内核模块**：读配置（包名 → uid、字段、区域），逐个区域「读真文件 → 改字段 → 存成假镜像」。
4. **重启目标 App**：属性区一个进程只映射一次，必须让它重新读。
5. **目标 App 首次 open 属性文件**：模块把 fd 换成假镜像，读到假值。

## 组成

| 组件 | 位置 | 说明 |
|---|---|---|
| 内核模块 | [`src/kpm/`](src/kpm) | 7 个 `.c` + 1 个头文件，编译成一个 `.kpm` |
| root 助手 | [`app-ctrl/daemon/gaiji_ctrld.sh`](app-ctrl/daemon/gaiji_ctrld.sh) | 轮询 App 的请求文件，执行 `kpatch`、重启目标、备份配置 |
| 控制台 App | [`app-ctrl/`](app-ctrl) | WebView + 原生桥，字段来自 `getprop` 全量列表 |

### 内核模块做了什么

- **hook `__NR_openat`（after）**：命中 `/dev/__properties__/<ctx>` 时 `replace_fd` 换成假镜像
- **hook `__NR_readlinkat`（before）**：把 `(deleted)` 的假路径改回原路径
- **inline hook `d_path`**：`/proc/self/maps` 这类内核自己拼路径的场合也做同样伪装
- **`ctl0 sync`**：`Build.*` 是 zygote 里定型的 String，改属性不会变，用 `access_process_vm` 直接改进程内存

属性区域采用「预构建 + 按需现造」：配置里的区域预构建成模板，其它区域在目标进程首次 open 时现场生成，**区域数量没有上限**。

## 目录

```
src/kpm/            内核模块（pa_kern / pa_conf / pa_image / pa_prop / pa_build / pa_scan / pa_main）
app-ctrl/           控制台 App（Android）+ root 助手
  app/src/main/assets/console.html   前端页面
  app/src/main/java/...              WebView + JS 桥
  daemon/gaiji_ctrld.sh              root 助手
scripts/            构建与部署脚本
docs/               设计文档、使用教程、踩坑记录
docs/images/        README 用图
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

## 部署

前提：设备已 root（KernelSU / APatch）并装好 KernelPatch，`kpatch` 可用。

```sh
# 1. 放模块
adb push build/kpmbuild/prop_area_sync.kpm /data/local/tmp/prop_area_sync.kpm
adb shell su -c 'mkdir -p /data/adb/kp-next && cp /data/local/tmp/prop_area_sync.kpm /data/adb/kp-next/prop_area.kpm'

# 2. 放 root 助手（开机自启）
adb push app-ctrl/daemon/gaiji_ctrld.sh /data/local/tmp/gaiji_ctrld.sh
adb shell su -c 'sh /data/local/tmp/deploy_daemon.sh'   # scripts/deploy_daemon.sh

# 3. 写一份配置并加载
adb shell su -c 'cat > /data/adb/kp-next/prop_area.conf <<EOF
ctx=u:object_r:build_prop:s0
package=com.example.app
ro.product.model=SM-S918B
build.MODEL=SM-S918B
EOF'
adb shell su -c '/data/local/tmp/kpatch kpm load /data/adb/kp-next/prop_area.kpm'
adb shell su -c '/data/local/tmp/kpatch kpm ctl0 kpm-proparea reload'
```

之后安装并打开控制台 App，勾选应用、改字段、保存即可。

## 配置格式

```
ctx=u:object_r:build_prop:s0      # 可多行；不写也能用（其它区域按需生成）
package=com.example.app           # 可多行
ro.product.model=SM-S918B        # 属性键 = 值
build.MODEL=SM-S918B             # build.* 会自动映射到对应属性键
```

字段限制来自 Android 属性格式本身：

| 项 | 上限 |
|---|---|
| 属性名 | 31 字符 |
| 属性值 | 91 字符 |
| 单次配置字段数 | 512（`MAX_KEYS`，可调） |

## 实测

| 项目 | 结果 |
|---|---|
| 四种读取方式一致性 | `getprop` / libc API / 直接 open 自解析 / 子进程 → 同一个假值 |
| 隔离 | 目标 uid 假值，shell 真值 |
| 区域广度 | 20 个不同区域、34 个字段，配置只写 3 个 ctx，34/34 生效 |
| Build 字段 | 14 个字段中 12 个可改（`PRODUCT`/`BOARD` 共享同一 interned 字符串，只能保一个） |
| 稳定性 | 800 次并发 open + 400 次 maps/mountinfo + reload×10 + 停用×10，无 panic |

## 已知限制

1. 只 hook 了 64 位 syscall 表，32 位进程不覆盖；
2. `Build.PRODUCT` / `Build.BOARD` 真值相同，ART 里是同一个 String，只能改一个；
3. 改配置要重启目标 App（属性区一个进程只映射一次）；
4. 假映射的 `dev` 与真文件不同（shmem vs tmpfs），细粒度检测可以比对；
5. `build.prop` 文件是另一份数据源，不在本方案范围内。

## 文档

- [使用教程](docs/使用教程.md)
- [项目说明](docs/项目说明.md)
- [控制台 App 与 root 助手](docs/控制台App与root助手.md)
- [KPM 上机安全手册](docs/KPM-上机安全手册.md)
- [看雪检测项-内核可行性分析](docs/看雪检测项-内核可行性分析.md)

## 致谢

- [KernelPatch](https://github.com/bmax121/KernelPatch) —— KPM 模块格式与加载器
- [AOSP](https://source.android.com/) —— `bionic/libc/bionic/system_properties.cpp`、`system/core/init/property_service.cpp`

## License

GPL-2.0（内核模块需与 GPL 内核代码交互）。
