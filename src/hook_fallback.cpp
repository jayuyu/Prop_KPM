// 兜底路径：inline hook（默认不启用）
//
// 为什么默认不用：
//   采集器会取任意导出符号入口前 16 字节机器码（dyn_feature ver2），并判断首指令是否是 B。
//   Dobby 默认就在入口写 B —— 等于自报家门。
//   所以这里只 hook "thunk 之后的内部实现"（非导出，dlsym 拿不到，服务端无法点名），
//   入口 16 字节保持原样。
//
// 启用方式：
//   1) 把 Dobby 源码/静态库放到 third_party/dobby
//   2) cmake -DGAJI_USE_DOBBY=ON -DGAJI_DOBBY_DIR=<path>
//   3) 在 module.cpp 的 apply_prop_overlay 失败分支里调用 install_prop_hook_fallback()

#include "hook_fallback.hpp"

#include <sys/system_properties.h>

#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "log.hpp"

#ifdef GAJI_USE_DOBBY
#include <dobby.h>
#endif

namespace gaiji {

namespace {

std::map<std::string, std::string> g_overrides;
std::mutex g_lock;

#ifdef GAJI_USE_DOBBY
const char *lookup_override(const char *name) {
    if (!name) return nullptr;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_overrides.find(name);
    return it == g_overrides.end() ? nullptr : it->second.c_str();
}

using FindFn = const prop_info *(*)(const char *);
FindFn g_orig_find = nullptr;

// 拿到 pi 之后交给原实现读值；对我们要改的 key 返回一个"假 prop_info"。
// 假 prop_info 必须满足：serial 偶数、value[92]、name 紧跟其后、整体可读。
const prop_info *my_find(const char *name) {
    const prop_info *pi = g_orig_find ? g_orig_find(name) : nullptr;
    if (!pi) return nullptr;
    const char *v = lookup_override(name);
    if (!v) return pi;

    // 每线程一块，避免并发覆盖；长度受 PROP_VALUE_MAX 限制
    thread_local struct {
        uint32_t serial;
        char value[PROP_VALUE_MAX];
        char name[PROP_NAME_MAX];
    } fake;

    fake.serial = 0;
    memset(fake.value, 0, sizeof(fake.value));
    strncpy(fake.value, v, sizeof(fake.value) - 1);
    strncpy(fake.name, name, sizeof(fake.name) - 1);
    return reinterpret_cast<const prop_info *>(&fake);
}

// 解析 arm64 thunk：adrp/add + b <target>。返回 B 的目标；失败返回 nullptr。
void *thunk_target(void *fn) {
    if (!fn) return nullptr;
    const uint32_t *insn = reinterpret_cast<const uint32_t *>(fn);
    for (int i = 0; i < 4; i++) {
        uint32_t w = insn[i];
        if ((w & 0xFC000000u) == 0x14000000u) {  // B imm26
            int32_t imm = static_cast<int32_t>(w & 0x03FFFFFFu);
            if (imm & 0x02000000) imm |= 0xFC000000;  // 符号扩展
            return reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(fn) + i * 4 + imm * 4);
        }
    }
    return nullptr;
}
#endif  // GAJI_USE_DOBBY

} // namespace

bool install_prop_hook_fallback(const Profile &profile, std::string *err) {
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_overrides = profile.props;
    }
#ifdef GAJI_USE_DOBBY
    void *fn = reinterpret_cast<void *>(__system_property_find);
    void *target = thunk_target(fn);
    if (!target) {
        if (err) *err = "cannot resolve thunk target of __system_property_find";
        return false;
    }
    if (DobbyHook(target, reinterpret_cast<void *>(my_find),
                  reinterpret_cast<void **>(&g_orig_find)) != 0) {
        if (err) *err = "DobbyHook failed";
        return false;
    }
    LOGI("fallback hook installed (behind public thunk)");
    return true;
#else
    (void)err;
    LOGE("fallback hook not compiled in (build with -DGAJI_USE_DOBBY=ON)");
    return false;
#endif
}

} // namespace gaiji
