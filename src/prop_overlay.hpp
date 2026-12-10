#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "profile.hpp"

namespace gaiji {

struct AreaInfo {
    uintptr_t start = 0;
    uintptr_t end = 0;
    std::string path;
};

struct OverlayResult {
    bool ok = false;
    int areas = 0;       // 命中的属性区数量
    int patched = 0;     // 成功改写的 key 数
    int missing = 0;     // 本 ROM 里不存在的 key（需 L1 resetprop 预建）
    int skipped = 0;     // 长属性/超长值等跳过
    std::string mode;    // anon / file
    std::string err;
};

// 扫描 /proc/self/maps 里的 /dev/__properties__/* 映射
std::vector<AreaInfo> scan_prop_areas();

// L2 核心：原地把属性区换成"带补丁的私有副本"。
// 必须在 postAppSpecialize（进程单线程）里调用。
OverlayResult apply_prop_overlay(const Profile &profile);

// 读取当前进程里某个属性的值（用于自检）
std::string read_property(const std::string &name);

} // namespace gaiji
