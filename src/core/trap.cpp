#include "core/trap.hpp"

#include <android/log.h>
#include <cstdlib>

extern "C" void orionvk_trap() {
    __android_log_write(ANDROID_LOG_FATAL, "OrionVK",
                        "trap: unimplemented GL entry point called (see docs/gl_exports.txt)");
    std::abort();
}
