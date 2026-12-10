// D2：PATH 劫持 + app 私有画像文件（零 hook）
//
// 目标进程里：
//   PATH=/system/etc/sysinfo/bin:...   → `sh -c getprop` 命中我们的 stub
//   SYSINFO_CONF=<app cache>/...       → stub 读它拿到本进程的画像
//
// 为什么写在 app 自己的 cache：
//   * postAppSpecialize 已经做过 setcon，进程就是 app uid，只能写自己的目录；
//   * 子进程 sh/getprop 继承同一个 uid，能读；
//   * 不写 /data/local/tmp、不写 /system、不写属性，满足"只影响目标进程"。

#include "shell_spoof.hpp"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "log.hpp"

namespace gaiji {

namespace {

constexpr const char *kStubDir = "/system/etc/sysinfo/bin";
constexpr const char *kConfName = ".pconf";
constexpr const char *kEnvConf = "SYSINFO_CONF";

bool ensure_dir(const std::string &path) {
    if (mkdir(path.c_str(), 0700) == 0) return true;
    return errno == EEXIST;
}

} // namespace

int configure_shell_spoof(const Profile &profile, const std::string &app_data_dir) {
    if (app_data_dir.empty()) {
        LOGW("shell_spoof: empty app_data_dir, skip");
        return -1;
    }
    if (profile.props.empty()) return 0;

    std::string cache = app_data_dir + "/cache";
    if (!ensure_dir(cache)) {
        LOGW("shell_spoof: cannot create %s (%s)", cache.c_str(), strerror(errno));
        return -1;
    }
    std::string conf = cache + "/" + kConfName;

    FILE *f = fopen(conf.c_str(), "we");
    if (!f) {
        LOGW("shell_spoof: cannot write %s (%s)", conf.c_str(), strerror(errno));
        return -1;
    }
    int n = 0;
    for (const auto &kv : profile.props) {
        fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
        n++;
    }
    fclose(f);
    chmod(conf.c_str(), 0600);

    setenv(kEnvConf, conf.c_str(), 1);

    const char *old_path = getenv("PATH");
    std::string path = std::string(kStubDir) + ":" + (old_path ? old_path : "/system/bin");
    setenv("PATH", path.c_str(), 1);

    LOGI("shell_spoof: %d keys -> %s (PATH prefix %s)", n, conf.c_str(), kStubDir);
    return n;
}

} // namespace gaiji
