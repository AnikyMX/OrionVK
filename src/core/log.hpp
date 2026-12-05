#pragma once
// Logging for slow paths only (init, errors). Android: logcat tag "OrionVK". Host builds: stderr.
#if defined(__ANDROID__)
#include <android/log.h>
#define ORIONVK_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OrionVK", __VA_ARGS__)
#define ORIONVK_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "OrionVK", __VA_ARGS__)
#define ORIONVK_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "OrionVK", __VA_ARGS__)
#define ORIONVK_LOGF(...) __android_log_print(ANDROID_LOG_FATAL, "OrionVK", __VA_ARGS__)
#else
#include <cstdio>
#define ORIONVK_LOG_(lvl, ...) \
    (std::fputs("OrionVK " lvl ": ", stderr), std::fprintf(stderr, __VA_ARGS__), std::fputc('\n', stderr))
#define ORIONVK_LOGI(...) ORIONVK_LOG_("I", __VA_ARGS__)
#define ORIONVK_LOGW(...) ORIONVK_LOG_("W", __VA_ARGS__)
#define ORIONVK_LOGE(...) ORIONVK_LOG_("E", __VA_ARGS__)
#define ORIONVK_LOGF(...) ORIONVK_LOG_("F", __VA_ARGS__)
#endif
