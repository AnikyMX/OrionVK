# OrionVK — decisions D5 (NDK r30, CMake, minSdk 26, arm64-v8a, C++23, no exceptions/RTTI,
# c++_static), D8a/D8b (one library: liborionvk.so), D27 (host tests with Mesa lavapipe).
# Android:
#   cmake -G Ninja -B build \
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DANDROID_STL=c++_static \
#     -DCMAKE_BUILD_TYPE=Release
# Host tests (no toolchain file):
#   cmake -G Ninja -B build-host -DCMAKE_BUILD_TYPE=Debug && cmake --build build-host
#   ctest --test-dir build-host --output-on-failure
cmake_minimum_required(VERSION 3.22)
project(orionvk LANGUAGES CXX)

if(ANDROID AND NOT ANDROID_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "OrionVK builds arm64-v8a only (D5); got '${ANDROID_ABI}'")
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# ---- EGL headers (D31: NDK r30 sysroot, pinned by SHA1) ----------------------------------------
set(ORIONVK_EGL_HEADERS
  "EGL/egl.h=76ae5221880976a0e2537b661357be047e3f87a5"
  "EGL/eglplatform.h=6b20816833691bd308e9b912fd07b41c31c54f6f"
  "KHR/khrplatform.h=f9a24ab3515e37463267c465126a84f499c30fc1")
if(ANDROID)
  set(EGL_SRC_INC ${CMAKE_SYSROOT}/usr/include)
else()
  # Host tests take the same three headers from the NDK (only these, not its libc headers).
  set(ORIONVK_NDK "$ENV{NDK}" CACHE PATH "Android NDK r30 root (EGL headers for host tests)")
  set(EGL_SRC_INC ${ORIONVK_NDK}/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include)
  set(EGL_INC ${CMAKE_BINARY_DIR}/egl-include)
endif()
foreach(entry ${ORIONVK_EGL_HEADERS})
  string(REPLACE "=" ";" kv ${entry})
  list(GET kv 0 rel)
  list(GET kv 1 want)
  if(NOT EXISTS ${EGL_SRC_INC}/${rel})
    message(FATAL_ERROR "${EGL_SRC_INC}/${rel} not found (set ORIONVK_NDK to the NDK r30 root)")
  endif()
  file(SHA1 ${EGL_SRC_INC}/${rel} got)
  if(NOT got STREQUAL want)
    message(FATAL_ERROR "${rel}: SHA1 ${got}, expected ${want} (D31 pins NDK r30)")
  endif()
  if(NOT ANDROID)
    configure_file(${EGL_SRC_INC}/${rel} ${EGL_INC}/${rel} COPYONLY)
  endif()
endforeach()

# ---- generated sources ------------------------------------------------------------------------
set(GEN_DIR ${CMAKE_BINARY_DIR}/generated)
set(VK_INC ${CMAKE_SOURCE_DIR}/third_party/vulkan/include)
add_custom_command(
  OUTPUT ${GEN_DIR}/gl_proc_table.inc
  COMMAND ${CMAKE_COMMAND} -E make_directory ${GEN_DIR}
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/gen_proc_table.py
          ${CMAKE_SOURCE_DIR}/docs/gl_exports.txt ${GEN_DIR}/gl_proc_table.inc
  DEPENDS ${CMAKE_SOURCE_DIR}/tools/gen_proc_table.py ${CMAKE_SOURCE_DIR}/docs/gl_exports.txt
  COMMENT "Generating glXGetProcAddress perfect hash table")
add_custom_command(
  OUTPUT ${GEN_DIR}/vk_dispatch.inc
  COMMAND ${CMAKE_COMMAND} -E make_directory ${GEN_DIR}
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/gen_vk_dispatch.py
          ${CMAKE_SOURCE_DIR}/src/vk/vk_functions.txt ${VK_INC} ${GEN_DIR}/vk_dispatch.inc
  DEPENDS ${CMAKE_SOURCE_DIR}/tools/gen_vk_dispatch.py ${CMAKE_SOURCE_DIR}/src/vk/vk_functions.txt
          ${VK_INC}/vulkan/vulkan_core.h ${VK_INC}/vulkan/vulkan_android.h
  COMMENT "Generating Vulkan dispatch lists from the pinned headers")

# ---- fixed-function shaders (D61): pinned NDK r30 glslc + spirv-val, embedded as uint32 arrays --------
if(ANDROID)
  set(ORIONVK_SHADER_TOOLS ${ANDROID_NDK}/shader-tools/linux-x86_64)
else()
  set(ORIONVK_SHADER_TOOLS ${ORIONVK_NDK}/shader-tools/linux-x86_64)
endif()
set(GLSLC ${ORIONVK_SHADER_TOOLS}/glslc)
set(SPIRV_VAL ${ORIONVK_SHADER_TOOLS}/spirv-val)
execute_process(COMMAND ${GLSLC} --version OUTPUT_VARIABLE glslc_version RESULT_VARIABLE glslc_rc)
if(NOT glslc_rc EQUAL 0 OR NOT glslc_version MATCHES "shaderc v2022\\.3 8045a61b")
  message(FATAL_ERROR "${GLSLC}: expected NDK r30 glslc (shaderc v2022.3 8045a61b), got: ${glslc_version}")
endif()
set(SHADER_DIR ${CMAKE_SOURCE_DIR}/src/shaders)
set(SPV_DIR ${GEN_DIR}/spv)
set(SHADER_DEPS ${SHADER_DIR}/ff_common.glsl ${SHADER_DIR}/ff.vert ${SHADER_DIR}/ff.frag
  ${SHADER_DIR}/clear.vert ${SHADER_DIR}/clear.frag)
set(GLSLC_FLAGS --target-env=vulkan1.1 -O -Werror)
add_custom_command(
  OUTPUT ${GEN_DIR}/ff_spirv.inc
  COMMAND ${CMAKE_COMMAND} -E make_directory ${SPV_DIR}
  COMMAND ${GLSLC} ${GLSLC_FLAGS} ${SHADER_DIR}/ff.vert -o ${SPV_DIR}/ff.vert.spv
  COMMAND ${GLSLC} ${GLSLC_FLAGS} -DWIDE ${SHADER_DIR}/ff.vert -o ${SPV_DIR}/ff_wide.vert.spv
  COMMAND ${GLSLC} ${GLSLC_FLAGS} ${SHADER_DIR}/ff.frag -o ${SPV_DIR}/ff.frag.spv
  COMMAND ${SPIRV_VAL} --target-env vulkan1.1 ${SPV_DIR}/ff.vert.spv
  COMMAND ${SPIRV_VAL} --target-env vulkan1.1 ${SPV_DIR}/ff_wide.vert.spv
  COMMAND ${GLSLC} ${GLSLC_FLAGS} ${SHADER_DIR}/clear.vert -o ${SPV_DIR}/clear.vert.spv
  COMMAND ${GLSLC} ${GLSLC_FLAGS} ${SHADER_DIR}/clear.frag -o ${SPV_DIR}/clear.frag.spv
  COMMAND ${SPIRV_VAL} --target-env vulkan1.1 ${SPV_DIR}/ff.frag.spv
  COMMAND ${SPIRV_VAL} --target-env vulkan1.1 ${SPV_DIR}/clear.vert.spv
  COMMAND ${SPIRV_VAL} --target-env vulkan1.1 ${SPV_DIR}/clear.frag.spv
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/embed_spirv.py ${GEN_DIR}/ff_spirv.inc
          kFfVert=${SPV_DIR}/ff.vert.spv kFfWideVert=${SPV_DIR}/ff_wide.vert.spv kFfFrag=${SPV_DIR}/ff.frag.spv
          kClearVert=${SPV_DIR}/clear.vert.spv kClearFrag=${SPV_DIR}/clear.frag.spv
  DEPENDS ${SHADER_DEPS} ${CMAKE_SOURCE_DIR}/tools/embed_spirv.py
  COMMENT "Compiling fixed-function shaders (glslc + spirv-val)")

# ---- common settings --------------------------------------------------------------------------
function(orionvk_settings tgt)
  set_target_properties(${tgt} PROPERTIES
    CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
  # BEFORE: the pinned v1.1.130 headers must win over the NDK sysroot's (static_assert in dispatch.hpp).
  target_include_directories(${tgt} BEFORE PRIVATE ${CMAKE_SOURCE_DIR}/src ${GEN_DIR} ${VK_INC})
  target_include_directories(${tgt} SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/third_party/vma/include)
  if(NOT ANDROID)
    target_include_directories(${tgt} SYSTEM PRIVATE ${EGL_INC})
  endif()
  target_compile_definitions(${tgt} PRIVATE VK_NO_PROTOTYPES)
  if(ANDROID)
    target_compile_definitions(${tgt} PRIVATE VK_USE_PLATFORM_ANDROID_KHR
                               ORIONVK_VULKAN_LIB="libvulkan.so")
  else()
    target_compile_definitions(${tgt} PRIVATE ORIONVK_VULKAN_LIB="libvulkan.so.1")
  endif()
  # D18: validation/debug-utils support only in Debug builds.
  target_compile_definitions(${tgt} PRIVATE $<IF:$<CONFIG:Debug>,ORIONVK_VK_DEBUG=1,ORIONVK_VK_DEBUG=0>)
  target_compile_options(${tgt} PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra -Werror)
endfunction()

# GL layer: state (S4) + geometry and shared objects (S5) + fixed-function draws (S6).
set(GL_SOURCES
  src/gl/state.cpp
  src/gl/matrix.cpp
  src/gl/query.cpp
  src/gl/geometry.cpp
  src/gl/objects.cpp
  src/gl/ff.cpp
  src/gl/draw.cpp
  src/gl/texture.cpp
  src/gl/framebuffer.cpp)

set(VK_CORE_SOURCES
  ${GL_SOURCES}
  src/core/trap.cpp
  src/vk/upload.cpp
  src/vk/dispatch.cpp
  src/vk/core.cpp
  src/vk/arena.cpp
  src/vk/frame.cpp
  src/vk/vma.cpp
  src/egl/egl.cpp
  ${GEN_DIR}/vk_dispatch.inc
  ${GEN_DIR}/ff_spirv.inc)
# VMA is not -Wall -Wextra clean (D17b): its implementation TU is built without warnings.
set_source_files_properties(src/vk/vma.cpp PROPERTIES COMPILE_OPTIONS "-w;-Wno-error")

if(ANDROID)
  add_library(orionvk SHARED
    ${VK_CORE_SOURCES}
    src/vk/swapchain.cpp
    src/gl/proc_table.cpp
    ${GEN_DIR}/gl_proc_table.inc)
  orionvk_settings(orionvk)
  target_link_options(orionvk PRIVATE
    -Wl,--version-script=${CMAKE_SOURCE_DIR}/src/orionvk.map
    -Wl,--no-undefined -Wl,--gc-sections -Wl,-z,defs)
  set_property(TARGET orionvk APPEND PROPERTY LINK_DEPENDS ${CMAKE_SOURCE_DIR}/src/orionvk.map)
  target_link_libraries(orionvk PRIVATE android log dl)
else()
  enable_testing()
  add_executable(host_vk_core tests/host_vk_core.cpp ${VK_CORE_SOURCES})
  orionvk_settings(host_vk_core)
  target_link_libraries(host_vk_core PRIVATE dl)
  add_test(NAME host_vk_core COMMAND host_vk_core)
  # Synchronization validation on top of the core validation layer (D18/D27).
  set_tests_properties(host_vk_core PROPERTIES ENVIRONMENT
    "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
  find_package(Threads REQUIRED)
  add_executable(host_egl tests/host_egl.cpp ${VK_CORE_SOURCES})
  orionvk_settings(host_egl)
  target_link_libraries(host_egl PRIVATE dl Threads::Threads)
  add_test(NAME host_egl COMMAND host_egl)
  set_tests_properties(host_egl PROPERTIES ENVIRONMENT
    "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
  # S4 (D47): GL state on the CPU, plus two Python cross-references against the sources of truth.
  # Links the whole core (the GL TUs reference it) but never starts Vulkan.
  add_executable(host_gl_state tests/host_gl_state.cpp ${VK_CORE_SOURCES})
  orionvk_settings(host_gl_state)
  target_link_libraries(host_gl_state PRIVATE dl Threads::Threads)
  add_test(NAME host_gl_state COMMAND host_gl_state)
  # S5 (D51): geometry through a real EGL pbuffer context on lavapipe + validation.
  add_executable(host_gl_geometry tests/host_gl_geometry.cpp ${VK_CORE_SOURCES})
  orionvk_settings(host_gl_geometry)
  target_link_libraries(host_gl_geometry PRIVATE dl Threads::Threads)
  add_test(NAME host_gl_geometry COMMAND host_gl_geometry)
  set_tests_properties(host_gl_geometry PROPERTIES ENVIRONMENT
    "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
  # S6 (D60-D70): fixed-function draws read back pixel by pixel.
  add_executable(host_gl_draw tests/host_gl_draw.cpp ${VK_CORE_SOURCES})
  orionvk_settings(host_gl_draw)
  target_link_libraries(host_gl_draw PRIVATE dl Threads::Threads)
  add_test(NAME host_gl_draw COMMAND host_gl_draw)
  set_tests_properties(host_gl_draw PROPERTIES ENVIRONMENT
    "VK_LAYER_ENABLES=VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
  add_test(NAME ff_interface COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/check_ff.py
           ${CMAKE_SOURCE_DIR} ${ORIONVK_SHADER_TOOLS} ${CMAKE_SOURCE_DIR}/third_party/lwjgl/3.3.3)
  add_test(NAME gl_lists_vs_bytecode COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/gl_lists.py
           ${CMAKE_SOURCE_DIR}/third_party/mc/1.12.2.jar:${CMAKE_SOURCE_DIR}/third_party/mc/realms-1.10.22.jar
           ${CMAKE_SOURCE_DIR}/third_party/lwjgl/3.3.3 ${CMAKE_SOURCE_DIR}/src/gl/objects.cpp
           ${CMAKE_SOURCE_DIR}/third_party/khronos/glspec30.pdf ${CMAKE_BINARY_DIR}/gl_lists_1.12.2.txt)
  add_test(NAME gl_enums_vs_lwjgl COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/check_gl_enums.py
           ${CMAKE_SOURCE_DIR}/src/gl/enums.hpp ${CMAKE_SOURCE_DIR}/third_party/lwjgl/3.3.3)
  add_test(NAME gl_abi_vs_exports COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/check_gl_abi.py
           ${CMAKE_SOURCE_DIR}/src/gl/api.hpp ${CMAKE_SOURCE_DIR}/docs/gl_exports.txt)
  add_test(NAME gl_accept_vs_bytecode COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/check_gl_accept.py
           $<TARGET_FILE:host_gl_state> $<TARGET_FILE:host_gl_geometry> ${CMAKE_SOURCE_DIR}/docs/gl_args_1.12.2.txt)
  add_test(NAME gl_defaults_vs_spec COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/check_gl_defaults.py
           $<TARGET_FILE:host_gl_state> ${CMAKE_SOURCE_DIR}/third_party/khronos/glspec30.pdf)
endif()
