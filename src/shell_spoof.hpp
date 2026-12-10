#pragma once

#include <string>

#include "profile.hpp"

namespace gaiji {

// 层 2（D2 方案）：让目标进程里 fork/exec 出来的 getprop 子进程看到同样的画像。
//
// 做法：
//   1) 把画像写进 app 自己的 cache 目录（app uid 可写、可读，进程退出不清理也无害）；
//   2) setenv(SYSINFO_CONF, 该文件)；
//   3) setenv(PATH, /system/etc/sysinfo/bin:<原 PATH>)，让 `sh -c getprop`
//      命中模块提供的 stub（见 tools/getprop_stub）。
//
// 注意：
//   * 只在目标进程里调用，环境变量是 per-process 的，不影响其他进程；
//   * 依赖模块的 system/ overlay 在目标进程的 mount namespace 里可见
//     （因此默认不要开 FORCE_DENYLIST_UNMOUNT）；
//   * 若不想暴露 module 文件，改用 D1（popen hook）或 D3（KPM）。
int configure_shell_spoof(const Profile &profile, const std::string &app_data_dir);

} // namespace gaiji
