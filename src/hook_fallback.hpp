#pragma once

#include <string>

#include "profile.hpp"

namespace gaiji {

// 当 MAP_FIXED 私有替换失败（厂商加固 / mseal / 非标准 bionic）时的兜底。
// 只在 -DGAJI_USE_DOBBY=ON 且 third_party/dobby 存在时真正生效；否则返回 false。
//
// 关键点：不要 hook 导出函数入口（会被 fc / dyn_feature 取前 16 字节机器码发现），
// 而是解析 __system_property_find 这类 thunk 的 B 目标，hook 非导出的内部实现。
bool install_prop_hook_fallback(const Profile &profile, std::string *err);

} // namespace gaiji
