// L2：进程内属性区私有替换
//
// 思路：
//   1) 从 /proc/self/maps 找到 bionic 映射的 /dev/__properties__/<context> 区；
//   2) 先用真 API (__system_property_find) 定位每个要改的 key 在区内的偏移；
//   3) 把整个区"读出来 -> 在相同地址 mmap 一份私有副本 -> 写回 -> 就地改值 -> 恢复只读"。
//      地址不变 => SystemProperties 里所有 prop_area* / prop_info* 继续有效，无需改指针、无需 hook。
//
// 注意：
//   * prop_info 布局（bionic mainline）：serial(u32)@0, value[92]@4, name@96，sizeof==96
//   * serial 偶数=稳定、奇数=写入中；改完 +2，不要动 bit16(kLongFlag)
//   * 值长度必须 < PROP_VALUE_MAX(92)；长属性直接跳过
//   * 不存在的 key 无法安全新增（需要往 trie 插节点），交给 L1 的 resetprop 预建

#include "prop_overlay.hpp"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <vector>

#include "log.hpp"

namespace gaiji {

namespace {

constexpr uint32_t kPropAreaMagic = 0x504f5250;  // "PROP"
constexpr uint32_t kLongFlag = 1u << 16;
constexpr size_t kPropInfoSize = 96;
constexpr size_t kSerialOff = 0;
constexpr size_t kValueOff = 4;

struct Patch {
    uintptr_t off;
    std::string key;
    std::string value;
};

struct AreaPatches {
    int area_index;
    std::vector<Patch> patches;
};

bool ends_with(const std::string &s, const char *suffix) {
    size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

} // namespace

std::string hex_preview(const std::string &s, size_t max = 24) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    size_t n = s.size() < max ? s.size() : max;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0xf]);
        out.push_back(' ');
    }
    return out;
}

std::vector<AreaInfo> scan_prop_areas() {
    std::vector<AreaInfo> out;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return out;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        unsigned long start = 0, end = 0;
        int path_off = 0;
        if (sscanf(line, "%lx-%lx %*4s %*x %*x:%*x %*lu %n", &start, &end, &path_off) != 2) continue;
        if (path_off <= 0) continue;
        std::string path(line + path_off);
        while (!path.empty() && (path.back() == '\n' || path.back() == '\r')) path.pop_back();
        if (path.find("/dev/__properties__/") == std::string::npos) continue;
        if (ends_with(path, "properties_serial")) continue;  // 这是 u32 序列页，不是 prop_area
        if (end <= start) continue;
        out.push_back({static_cast<uintptr_t>(start), static_cast<uintptr_t>(end), path});
    }
    fclose(f);
    return out;
}

std::string read_property(const std::string &name) {
    char buf[PROP_VALUE_MAX] = {0};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    int n = __system_property_get(name.c_str(), buf);
#pragma GCC diagnostic pop
    if (n <= 0) return std::string();
    return std::string(buf, static_cast<size_t>(n));
}

OverlayResult apply_prop_overlay(const Profile &profile) {
    OverlayResult r;
    if (profile.props.empty()) {
        r.ok = true;
        r.err = "no prop.* entries";
        return r;
    }

    std::vector<AreaInfo> areas = scan_prop_areas();
    r.areas = static_cast<int>(areas.size());
    if (areas.empty()) {
        r.err = "no /dev/__properties__ mapping found";
        LOGE("apply_prop_overlay: %s", r.err.c_str());
        return r;
    }

    // ---- phase 1: 用真 API 解析每个 key 的落点（此时区里还是真值）----
    std::vector<AreaPatches> jobs;
    std::vector<std::string> missing_keys;
    std::vector<std::string> skipped_keys;
    for (const auto &kv : profile.props) {
        const prop_info *pi = __system_property_find(kv.first.c_str());
        if (!pi) {
            r.missing++;
            missing_keys.push_back(kv.first);
            LOGW("prop missing in this ROM (pre-create with resetprop): %s", kv.first.c_str());
            continue;
        }
        uintptr_t p = reinterpret_cast<uintptr_t>(pi);
        int idx = -1;
        for (size_t i = 0; i < areas.size(); i++) {
            if (p >= areas[i].start && p + kPropInfoSize <= areas[i].end) {
                idx = static_cast<int>(i);
                break;
            }
        }
        if (idx < 0) {
            r.skipped++;
            skipped_keys.push_back(kv.first);
            continue;
        }
        uint32_t serial = 0;
        memcpy(&serial, pi, sizeof(serial));
        if (serial & kLongFlag) {
            r.skipped++;
            skipped_keys.push_back(kv.first);
            LOGW("long property skipped: %s", kv.first.c_str());
            continue;
        }
        if (kv.second.size() >= PROP_VALUE_MAX) {
            r.skipped++;
            skipped_keys.push_back(kv.first);
            LOGW("value too long (%zu >= %d): %s", kv.second.size(), PROP_VALUE_MAX, kv.first.c_str());
            continue;
        }
        bool merged = false;
        for (auto &j : jobs) {
            if (j.area_index == idx) {
                j.patches.push_back({p - areas[idx].start, kv.first, kv.second});
                merged = true;
                break;
            }
        }
        if (!merged) {
            AreaPatches j;
            j.area_index = idx;
            j.patches.push_back({p - areas[idx].start, kv.first, kv.second});
            jobs.push_back(std::move(j));
        }
    }

    if (jobs.empty()) {
        r.ok = (r.missing == 0);
        r.err = "nothing to patch";
        return r;
    }

    // ---- phase 2: 逐区原地替换 ----
    bool use_file = profile.remap_file;
    for (auto &job : jobs) {
        const AreaInfo &a = areas[static_cast<size_t>(job.area_index)];
        size_t len = a.end - a.start;

        // 2.0 校验确实是一个 prop_area（magic 在 +8）
        uint32_t magic = 0;
        memcpy(&magic, reinterpret_cast<const void *>(a.start + 8), sizeof(magic));
        if (magic != kPropAreaMagic) {
            LOGW("skip non prop_area mapping: %s (magic=0x%08x)", a.path.c_str(), magic);
            continue;
        }

        // 2.1 先保存原内容（必须在 MAP_FIXED 之前）
        std::vector<uint8_t> old(len);
        memcpy(old.data(), reinterpret_cast<const void *>(a.start), len);

        // 2.2 在相同地址放一份私有映射
        void *p = MAP_FAILED;
        if (use_file) {
            int fd = open(a.path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                p = mmap(reinterpret_cast<void *>(a.start), len, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_FIXED, fd, 0);
                close(fd);
            }
            if (p == MAP_FAILED) {
                LOGW("file remap failed (%s), fallback to anon", a.path.c_str());
                use_file = false;
            }
        }
        if (p == MAP_FAILED) {
            p = mmap(reinterpret_cast<void *>(a.start), len, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        }
        if (p == MAP_FAILED) {
            r.err = std::string("mmap MAP_FIXED failed: ") + strerror(errno);
            LOGE("apply_prop_overlay: %s (area %s)", r.err.c_str(), a.path.c_str());
            return r;
        }

        // 2.3 内容回填
        memcpy(p, old.data(), len);

        // 2.4 就地打补丁
        uint8_t *base = reinterpret_cast<uint8_t *>(p);
        for (const auto &pt : job.patches) {
            uint8_t *pi = base + pt.off;
            uint32_t serial = 0;
            memcpy(&serial, pi + kSerialOff, sizeof(serial));
            memset(pi + kValueOff, 0, PROP_VALUE_MAX);
            memcpy(pi + kValueOff, pt.value.data(), pt.value.size());
            // Android 13+ bionic：值长度编码在 serial 的高 8 位（SERIAL_VALUE_LEN = serial >> 24），
            // 读取时按它拷贝并作为 __system_property_get/read 的返回值。
            // 必须同步更新，否则新值会被截断成旧长度。
            uint32_t new_serial = (static_cast<uint32_t>(pt.value.size()) << 24) |
                                  ((serial + 2u) & 0x00FFFFFFu);
            memcpy(pi + kSerialOff, &new_serial, sizeof(new_serial));
            r.patched++;
        }

        // 2.5 恢复只读（贴合 bionic 自己的映射权限）
        mprotect(p, len, PROT_READ);
        LOGI("area remapped: %s (%zu bytes, %zu patches)", a.path.c_str(), len, job.patches.size());
    }

    // ---- phase 3: 自检（跳过本 ROM 不存在的 key）----
    int bad = 0;
    for (const auto &kv : profile.props) {
        bool was_missing = false;
        for (const auto &m : missing_keys) {
            if (m == kv.first) {
                was_missing = true;
                break;
            }
        }
        if (was_missing) continue;
        bool was_skipped = false;
        for (const auto &m : skipped_keys) {
            if (m == kv.first) {
                was_skipped = true;
                break;
            }
        }
        if (was_skipped) continue;
        std::string got = read_property(kv.first);
        if (got != kv.second) {
            bad++;
            LOGE("self-check mismatch: %s => '%s'(len=%zu hex=%s) want '%s'(len=%zu hex=%s)",
                 kv.first.c_str(), got.c_str(), got.size(), hex_preview(got).c_str(),
                 kv.second.c_str(), kv.second.size(), hex_preview(kv.second).c_str());
        }
    }
    r.mode = use_file ? "file" : "anon";
    r.ok = (bad == 0);
    if (!r.ok) r.err = "self-check failed for " + std::to_string(bad) + " key(s)";
    LOGI("overlay done: patched=%d missing=%d skipped=%d mode=%s ok=%d", r.patched, r.missing,
         r.skipped, r.mode.c_str(), static_cast<int>(r.ok));
    return r;
}

} // namespace gaiji
