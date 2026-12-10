// L3：android.os.Build / Build$VERSION / Build$Partition / System.props
//
// 为什么需要：
//   android.os.Build 在 zygote 预加载（preloaded-classes）时就完成了 <clinit>，
//   此后 fork 出来的 app 里 Build.MODEL 等字段是"冻结"的。
//   L2 改的是属性区，只能影响之后发生的读取；要找齐 Java 静态字段必须单独改。
//
// 注意：
//   * static final 字段可以用 JNI SetStaticObjectField 改（JNI 不受 Java 反射隐藏 API 限制）
//   * SDK_INT 默认不要改：跨 API 会让 framework 行为错乱
//   * Build$Partition 只有 Android 13+ 存在，找不到就跳过（要 ExceptionClear）

#include "java_patch.hpp"

#include <cstdlib>
#include <cstring>

#include "log.hpp"

namespace gaiji {

namespace {

void clear(JNIEnv *env) {
    if (env->ExceptionCheck()) env->ExceptionClear();
}

jclass find_class(JNIEnv *env, const char *name) {
    jclass c = env->FindClass(name);
    if (!c) {
        clear(env);
        LOGW("class not found: %s", name);
    }
    return c;
}

bool set_static_string(JNIEnv *env, jclass c, const char *field, const std::string &value) {
    jfieldID id = env->GetStaticFieldID(c, field, "Ljava/lang/String;");
    if (!id) {
        clear(env);
        return false;
    }
    jstring s = env->NewStringUTF(value.c_str());
    if (!s) {
        clear(env);
        return false;
    }
    env->SetStaticObjectField(c, id, s);
    env->DeleteLocalRef(s);
    return true;
}

bool set_static_int(JNIEnv *env, jclass c, const char *field, int value) {
    jfieldID id = env->GetStaticFieldID(c, field, "I");
    if (!id) {
        clear(env);
        return false;
    }
    env->SetStaticIntField(c, id, value);
    return true;
}

bool set_static_long(JNIEnv *env, jclass c, const char *field, long long value) {
    jfieldID id = env->GetStaticFieldID(c, field, "J");
    if (!id) {
        clear(env);
        return false;
    }
    env->SetStaticLongField(c, id, static_cast<jlong>(value));
    return true;
}

// System.props.setProperty(k, v)
bool set_system_property(JNIEnv *env, const char *key, const std::string &value) {
    jclass sys = find_class(env, "java/lang/System");
    if (!sys) return false;
    jfieldID props_id = env->GetStaticFieldID(sys, "props", "Ljava/util/Properties;");
    if (!props_id) {
        clear(env);
        env->DeleteLocalRef(sys);
        return false;
    }
    jobject props = env->GetStaticObjectField(sys, props_id);
    env->DeleteLocalRef(sys);
    if (!props) {
        clear(env);
        return false;
    }
    jclass pc = env->GetObjectClass(props);
    jmethodID set = env->GetMethodID(pc, "setProperty",
                                     "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/Object;");
    bool ok = false;
    if (set) {
        jstring jk = env->NewStringUTF(key);
        jstring jv = env->NewStringUTF(value.c_str());
        jobject old = env->CallObjectMethod(props, set, jk, jv);
        if (env->ExceptionCheck()) {
            clear(env);
        } else {
            ok = true;
        }
        if (old) env->DeleteLocalRef(old);
        if (jk) env->DeleteLocalRef(jk);
        if (jv) env->DeleteLocalRef(jv);
    } else {
        clear(env);
    }
    env->DeleteLocalRef(pc);
    env->DeleteLocalRef(props);
    return ok;
}

} // namespace

JavaPatchResult apply_java_patch(JNIEnv *env, const Profile &profile) {
    JavaPatchResult r;
    if (!env) {
        r.err = "null JNIEnv";
        return r;
    }

    // ---- Build 静态字段 ----
    if (!profile.build.empty()) {
        jclass b = find_class(env, "android/os/Build");
        if (b) {
            for (const auto &kv : profile.build) {
                // 数值字段走 long，其余按字符串
                if (kv.first == "TIME") {
                    if (set_static_long(env, b, kv.first.c_str(), atoll(kv.second.c_str())))
                        r.build_fields++;
                    continue;
                }
                if (set_static_string(env, b, kv.first.c_str(), kv.second)) r.build_fields++;
            }
            env->DeleteLocalRef(b);
        } else {
            r.err += "Build;";
        }
    }

    // ---- Build$VERSION ----
    if (!profile.version.empty()) {
        jclass v = find_class(env, "android/os/Build$VERSION");
        if (v) {
            for (const auto &kv : profile.version) {
                if (kv.first == "SDK_INT" || kv.first == "PREVIEW_SDK_INT") {
                    if (set_static_int(env, v, kv.first.c_str(), atoi(kv.second.c_str())))
                        r.version_fields++;
                    continue;
                }
                if (kv.first == "SDK" || kv.first == "CODENAME") {
                    if (set_static_string(env, v, kv.first.c_str(), kv.second)) r.version_fields++;
                    continue;
                }
                if (set_static_string(env, v, kv.first.c_str(), kv.second)) r.version_fields++;
            }
            env->DeleteLocalRef(v);
        } else {
            r.err += "VERSION;";
        }
    }

    // ---- Build$Partition（Android 13+）----
    if (!profile.partition.empty()) {
        jclass p = find_class(env, "android/os/Build$Partition");
        if (p) {
            for (const auto &kv : profile.partition) {
                if (set_static_string(env, p, kv.first.c_str(), kv.second)) r.partition_fields++;
            }
            env->DeleteLocalRef(p);
        }
    }

    // ---- System.props ----
    for (const auto &kv : profile.java) {
        if (set_system_property(env, kv.first.c_str(), kv.second)) r.java_props++;
    }

    LOGI("java patch: build=%d version=%d partition=%d sysprops=%d", r.build_fields,
         r.version_fields, r.partition_fields, r.java_props);
    return r;
}

} // namespace gaiji
