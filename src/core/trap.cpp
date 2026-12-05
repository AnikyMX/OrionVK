#include "core/trap.hpp"

#include <cstdlib>

#include "core/log.hpp"

extern "C" void orionvk_trap() {
    ORIONVK_LOGF("trap: unimplemented GL entry point called (see docs/gl_exports.txt)");
    std::abort();
}
