#pragma once

#include <android/log.h>

#define GAJI_TAG "gaiji"

#define LOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, GAJI_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, GAJI_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  GAJI_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  GAJI_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, GAJI_TAG, __VA_ARGS__)
