# OrionVK — decisions D5 (NDK r30, CMake, minSdk 26, arm64-v8a, C++23, no exceptions/RTTI,
# c++_static) and D8 (one library: liborionvk.so).
# Configure:
#   cmake -G Ninja -B build \
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DANDROID_STL=c++_static \
#     -DCMAKE_BUILD_TYPE=Release
cmake_minimum_required(VERSION 3.22)
project(orionvk LANGUAGES CXX)

if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "OrionVK builds arm64-v8a only (D5); got '${ANDROID_ABI}'")
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(GEN_DIR ${CMAKE_BINARY_DIR}/generated)
add_custom_command(
  OUTPUT ${GEN_DIR}/gl_proc_table.inc
  COMMAND ${CMAKE_COMMAND} -E make_directory ${GEN_DIR}
  COMMAND Python3::Interpreter -I ${CMAKE_SOURCE_DIR}/tools/gen_proc_table.py
          ${CMAKE_SOURCE_DIR}/docs/gl_exports.txt ${GEN_DIR}/gl_proc_table.inc
  DEPENDS ${CMAKE_SOURCE_DIR}/tools/gen_proc_table.py ${CMAKE_SOURCE_DIR}/docs/gl_exports.txt
  COMMENT "Generating glXGetProcAddress perfect hash table")

add_library(orionvk SHARED
  src/core/trap.cpp
  src/gl/proc_table.cpp
  ${GEN_DIR}/gl_proc_table.inc)

set_target_properties(orionvk PROPERTIES
  CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
  CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

target_include_directories(orionvk PRIVATE src ${GEN_DIR}
  ${CMAKE_SOURCE_DIR}/third_party/vulkan/include)

target_compile_options(orionvk PRIVATE
  -fno-exceptions -fno-rtti -Wall -Wextra -Werror)

target_link_options(orionvk PRIVATE
  -Wl,--version-script=${CMAKE_SOURCE_DIR}/src/orionvk.map
  -Wl,--no-undefined -Wl,--gc-sections -Wl,-z,defs)
set_property(TARGET orionvk APPEND PROPERTY LINK_DEPENDS ${CMAKE_SOURCE_DIR}/src/orionvk.map)

target_link_libraries(orionvk PRIVATE log)
