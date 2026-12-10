// Zygisk 入口（v0.2：只对目标进程生效）
//
// 生命周期（Zygisk API v5）：
//   onLoad(api, env)                 模块被加载进目标进程
//   preAppSpecialize(args)           fork 之后、setcon 之前（zygote 权限，可读模块目录）
//   postAppSpecialize(args)          setcon 之后（app 沙箱内，进程单线程，可安全改内存）
//
// 本模块只做三件事，全部发生在目标进程的私有地址空间里：
//   L2 = apply_prop_overlay()      属性区私有替换（纯数据，不碰任何 .so 的代码）
//   L3 = apply_java_patch()        Build / VERSION / Partition / System.props
//   L4 = configure_shell_spoof()   让 getprop 子进程看到同一份画像（PATH + 私有配置）
//
// 不写全局属性、不改系统文件、不写 Settings —— 见 docs/技术方案-v0.2-进程内.md

#include <fcntl.h>
#include <unistd.h>

#include <string>

#include "java_patch.hpp"
#include "log.hpp"
#include "profile.hpp"
#include "prop_overlay.hpp"
#include "shell_spoof.hpp"
#include "zygisk.hpp"

using namespace gaiji;

namespace {

std::string read_all(int fd) {
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > (1u << 20)) break;  // 1MB 上限，防跑偏
    }
    return out;
}

std::string jstring_to_std(JNIEnv *env, jstring s) {
    if (!env || !s) return std::string();
    const char *c = env->GetStringUTFChars(s, nullptr);
    if (!c) return std::string();
    std::string out(c);
    env->ReleaseStringUTFChars(s, c);
    return out;
}

std::string process_package(const std::string &proc) {
    size_t pos = proc.find(':');
    return pos == std::string::npos ? proc : proc.substr(0, pos);
}

} // namespace

class GaiJiModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        enabled_ = false;
        text_.clear();
        data_dir_.clear();
        proc_.clear();
        profile_ = Profile();

        proc_ = jstring_to_std(env_, args->nice_name);
        data_dir_ = jstring_to_std(env_, args->app_data_dir);

        int dirfd = api_->getModuleDir();
        if (dirfd >= 0) {
            int fd = openat(dirfd, "profile.conf", O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                text_ = read_all(fd);
                close(fd);
            }
            close(dirfd);
        }
        if (text_.empty()) {
            LOGW("no profile.conf in module dir, skip (%s)", proc_.c_str());
            return;
        }

        profile_.parse(text_);
        if (profile_.empty()) {
            LOGW("profile.conf parsed empty, skip");
            return;
        }
        enabled_ = profile_.matchesProcess(proc_);

        // 默认不 unmount 模块文件：D2（PATH + stub）需要 /system/etc/sysinfo/bin 可见。
        // 若要隐藏模块痕迹，把 profile 里 app.denylist_unmount 改成 1，并改用 D1/D3。
        if (profile_.get("app.denylist_unmount", "0") == "1") {
            api_->setOption(zygisk::FORCE_DENYLIST_UNMOUNT);
        }

        LOGI("pre: proc=%s pkg=%s enabled=%d props=%zu build=%zu", proc_.c_str(),
             process_package(proc_).c_str(), static_cast<int>(enabled_), profile_.props.size(),
             profile_.build.size());
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *args) override {
        (void)args;
        if (!enabled_) return;

        OverlayResult pr = apply_prop_overlay(profile_);
        if (!pr.ok) {
            LOGE("L2 overlay not clean: err=%s patched=%d missing=%d skipped=%d", pr.err.c_str(),
                 pr.patched, pr.missing, pr.skipped);
        }

        JavaPatchResult jr = apply_java_patch(env_, profile_);
        if (!jr.err.empty()) LOGE("L3 partial: %s", jr.err.c_str());

        if (profile_.get("app.shell_spoof", "1") == "1") {
            int n = configure_shell_spoof(profile_, data_dir_);
            if (n < 0) LOGW("L4 shell spoof failed (getprop 子进程将返回真值)");
        }

        // 纯数据方案可以把自己从内存里摘掉：maps 里不再有模块 .so。
        // 一旦启用任何 hook/trampoline（例如 D1 的 popen hook），必须关掉这个选项。
        if (profile_.close_after) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
        }
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool enabled_ = false;
    std::string text_;
    std::string proc_;
    std::string data_dir_;
    Profile profile_;
};

REGISTER_ZYGISK_MODULE(GaiJiModule)
