#pragma once

#include <jni.h>

#include "profile.hpp"

namespace gaiji {

struct JavaPatchResult {
    int build_fields = 0;
    int version_fields = 0;
    int partition_fields = 0;
    int java_props = 0;
    std::string err;
};

// L3：直接改 Java 静态字段 / System.props（JNI 不走 Java 反射的隐藏 API 限制）
JavaPatchResult apply_java_patch(JNIEnv *env, const Profile &profile);

} // namespace gaiji
