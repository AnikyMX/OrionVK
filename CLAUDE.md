# OrionVK — CLAUDE.md

OrionVK is a **native renderer library (.so) for Android** that runs Minecraft Java Edition **1.12.2**
on **Vulkan 1.1 (header 130)**. It replaces libGL/libEGL: LWJGL's OpenGL bindings call our exported
`gl*` / `egl*` symbols, and we translate them to Vulkan. The game jar and LWJGL are **not modified**.
It plugs into ZalithLauncher2 as a renderer (it is not a launcher).

Goal: maximum performance — zero overhead, no allocation or locking on the hot path, no work the
game did not ask for.

## Working rules (mandatory, every session)

1. **No memory-based claims.** Every statement about Vulkan, GL usage, LWJGL or Zalith must be
   checked against the sources of truth with a Python cross-reference (run with `python3 -I`).
2. **Read headers partially.** Use `grep -n` + `sed -n A,Bp` on `.h` files; never read a whole header.
3. **Report every validation** to the user in one short message.
4. **Never decide alone.** Any choice not already recorded under "Decisions" below → ask with
   `AskUserQuestion`. Record the answer in this file.
5. **Talk to the user in Indonesian.** (Code, comments and commit messages: English.)

## Sources of truth

| Source | Location | Pin |
|---|---|---|
| `vulkan.h`, `vulkan_core.h`, `vk_platform.h`, `vulkan_android.h` | `third_party/vulkan/include/vulkan/` (committed, Apache-2.0) | Vulkan-Headers tag `v1.1.130` (`VK_HEADER_VERSION 130`) |
| Minecraft `1.12.2.jar` | `third_party/mc/1.12.2.jar` (gitignored) | SHA1 `0f275bc1547d01fa5f56ba34bdc87d981ee12daf` |
| ZalithLauncher2 LWJGL **3.3.3 runtime** (exactly what the game loads) | `third_party/lwjgl/3.3.3/*.jar` (gitignored), from `ZalithLauncher/src/main/assets/app_runtime/lwjgl/3.3.3/` | ZalithLauncher2 commit `8a199613428f31df36acbe15b9b0474a46f38c55`; `lwjgl-3.3.3-merged-modules.jar` SHA1 `d3793a70…` |
| EGL headers `EGL/egl.h`, `EGL/eglplatform.h`, `KHR/khrplatform.h` (D31) | NDK r30 sysroot `usr/include` (not copied into the repo; CMake checks the SHA1 and, for host builds, copies the three files from `ORIONVK_NDK`) | `egl.h 76ae5221…` (generated 20240715), `eglplatform.h 6b208168…`, `khrplatform.h f9a24ab3…` |
| LWJGL 3.3.3 Android natives, arm64-v8a | `third_party/lwjgl/3.3.3/natives/arm64-v8a/*.so` (gitignored), extracted from `ZalithLauncher/libs/lwjgl-3.3.3-natives-release.aar` (SHA1 `8fece7f9…`) | same commit; `liblwjgl_opengl.so` SHA1 `de71acbf…` |

`scripts/fetch_sources.sh` downloads the gitignored ones and verifies every SHA1. Run it first.
For Zalith native/Kotlin code, shallow-clone that commit into a scratch dir (read only).
NDK r30 (`30.0.16248370`, `android-ndk-r30-linux.zip` SHA1 `5107f898313790e449e87eee2183d9a20602dee9`,
from `https://dl.google.com/android/repository/`) provides `llvm-objdump` for the tools and the toolchain.

Note: `LWJGL/3.3.3/libs/3.3.3/` in Zalith holds the *unpatched* upstream jars. They are not what runs:
the build merges `lwjgl-opengl` + `lwjgl-glfw` + Zalith patches into `merged-modules.jar`
(`GLCapabilities` differs: it calls `PojavRendererInit`; 10 GLFW classes differ). Do not use `libs/`.

Header SHA1: `vulkan.h 1129e818…`, `vulkan_core.h e0bd9c64…`, `vk_platform.h 770a2af4…`, `vulkan_android.h 9b47f249…`
(`vulkan_android.h` added in S0 by decision D6: needed for `vkCreateAndroidSurfaceKHR`).

## Tools

- `tools/jvm_refs.py <game.jar> <lwjgl_dir>` — lists every `org/lwjgl/*` method the game references
  and which LWJGL jar defines it. Output committed at `docs/lwjgl_refs_1.12.2.txt`.
- `tools/abi_surface.py <game.jar> <lwjgl_dir> <liblwjgl_opengl.so> <llvm-objdump> docs/abi_surface.md`
  — bytecode closure from the game into LWJGL, JNI symbol → address-table index (disassembly),
  index → GL name (`GLCapabilities.<init>` bytecode), capability-flag rules, export plan.
  Writes `docs/abi_surface.md` and `docs/gl_exports.txt` (REAL/STUB + ABI from the JNI descriptor).
- `tools/gen_proc_table.py docs/gl_exports.txt <out.inc>` — perfect hash for `glXGetProcAddress`
  (run by CMake at build time).
- `tests/host_proc_table.cpp` — host test of the lookup (all exported names found, others NULL).
- `tools/gen_vk_dispatch.py src/vk/vk_functions.txt third_party/vulkan/include <out.inc>` — Vulkan
  dispatch X-macro lists (run by CMake). Fails if a name has no `PFN_` typedef in the pinned headers;
  level (global/instance/device) comes from the typedef's first parameter.
- `tests/host_egl.cpp` — host test of the EGL shim (D40) on lavapipe + validation: the 20 names through
  `eglGetProcAddress`, `pojavTerminate` on `EGL_NO_DISPLAY`, config/context/pbuffer lifecycle, the
  one-GL-thread rule, frames ended by pbuffer swaps with readback, deferred destroy, terminate while
  current, re-initialize. Window surfaces are compiled only for Android.
- `tests/host_vk_core.cpp` — host test of the Vulkan core on Mesa lavapipe + Khronos validation with
  synchronization validation (D27): instance/device/VMA, depth target, 2-frame ring, arena bump/growth
  and contents, clear + image readback, pre-rotation rect/clip consistency. `ctest --test-dir build-host`.

## Verified facts (with how they were checked)

- 1.12.2 references **256** LWJGL methods; **all resolve** in Zalith LWJGL 3.3.3:
  177 in `lwjgl-3.3.3-merged-modules.jar`, 75 in `lwjgl-lwjglx.jar` (LWJGL2 compat: Display, Mouse, Keyboard,
  util.vector, GLU), 3 in `lwjgl.jar`, 1 inherited from `java/lang/Object`. (`tools/jvm_refs.py`)
- GL classes used by the game: GL11 (79 refs incl. overloads), GL13, GL14, GL15, GL20, GL30,
  ARBFramebufferObject, ARBMultitexture, ARBShaderObjects, ARBVertexBufferObject, ARBVertexShader,
  EXTBlendFuncSeparate, EXTFramebufferObject. Fixed-function is used heavily (glBegin/glEnd,
  display lists, matrix stack, fog, lights, texenv/texgen, client arrays, push/pop attrib).
- Zalith renderer plugin v2 (`RendererConfig.kt`): `rendererId` (→ env `POJAV_RENDERER`),
  `rendererGLPath`, `rendererEGLPath`, `dlopenLibPaths`, `env`, `minMCVer`, `maxMCVer`.
- Zalith `jni/ctxbridges/egl_loader.c` resolves exactly these from the EGL lib:
  eglBindAPI, eglChooseConfig, eglCreateContext, eglCreatePbufferSurface, eglCreateWindowSurface,
  eglDestroyContext, eglDestroySurface, eglGetConfigAttrib, eglGetCurrentContext, eglGetDisplay,
  eglGetError, eglInitialize, eglMakeCurrent, eglSwapBuffers, eglReleaseThread, eglSwapInterval,
  eglTerminate, eglGetCurrentSurface, eglQuerySurface — 19 names. Each goes through
  `GLGetProcAddress` (`br_loader.c:36`): `dlsym("eglGetProcAddress")` first, then that pointer is
  called with the name, and plain `dlsym` is the fallback. Total EGL surface = 20 symbols.
- Zalith loads our GL lib via `-Dorg.lwjgl.opengl.libname=<renderer.getRendererLibrary()>`
  (`GameLauncher.kt:252,578`) and our EGL lib via env `POJAVEXEC_EGL=<rendererEGLPath>`
  (`GameLauncher.kt:499` → `egl_loader.c` dlopen; env `LIBGL_GLES`, if set, overrides the EGL name).
  The EGL bridge is selected only if `POJAV_RENDERER` starts with `"opengles"` (`egl_bridge.c:141`).
- LWJGL GL provider (`GL$1`, Linux path): `GetProcAddress = dlsym(lib, "glXGetProcAddress")`, else
  `"glXGetProcAddressARB"`, else `"OSMesaGetProcAddress"`; each name goes through it first, plain
  `dlsym` is the fallback.
- `liblwjgl_opengl.so` (arm64): 2228 `Java_*` exports = `GLCapabilities.ADDRESS_BUFFER_SIZE` (2228).
  Each loads `(*env)->reserved3` (`[env->functions + 0x18]`) = address table, then `[table + 8*i]`.
  2228 symbols → 2225 distinct indices (3 shared by ARB/EXT TextureStorage); `glClear` = index 12 in
  both the disassembly and `GLCapabilities.<init>` (`caps.get(12) → glClear`).
- `GL.createCapabilities` needs `glGetError`, `glGetString`, `glGetIntegerv` (else throws); reads the
  version via `glGetIntegerv(0x821B/0x821C)`, fallback `glGetString(0x1F02)`; requires ≥ 1.1;
  extensions via `glGetString(0x1F03)` (< 3.0) or `glGetIntegerv(0x821D)` + `glGetStringi` (≥ 3.0);
  `glGetIntegerv(0x821E)` for forward-compat. If `POJAV_RENDERER` is set it first calls
  `fixPojavGLContext` (reflection: `GLFW.glfwMakeContextCurrent(GLFW.mainContext)`).
- A `GLCapabilities` flag is true only if its version/extension is reported AND every function its
  `check_*` lists resolves non-NULL. lwjglx `ContextCapabilities` copies `GL_*`/`OpenGL*` flags by
  reflection. 1.12.2 reads 95 of them (7 absent in GLCapabilities → always false).
- 1.12.2 path selection (`cii.a()` = OpenGlHelper, bytecode): multitexture/texenv `X,Y = ARB && !OpenGL13`;
  blend `M = EXT && !OpenGL14`, `Z = OpenGL14 || EXT`; FBO `l = Z && (ARB_fbo || EXT_fbo || OpenGL30)`,
  type `U`: OpenGL30 → core, else ARB, else EXT; shaders `V = OpenGL21 || ARB triple`, `W = !OpenGL21`;
  VBO `ac = !OpenGL15 && ARB_vbo`. Every ARB/EXT call in 1.12.2 sits in `cii`, guarded by these.
  `blr.<init>` (main menu) shows `title.oldgl1` if `!OpenGL20`. `GL_NV_fog_distance` read for fog.
- Export surface (`docs/abi_surface.md`): 163 GL names reachable through JNI; under D11 →
  **122 REAL**, **248 STUB**, 42 not exported. Lookup verified on host for all 2162 GLCapabilities names.
- NDK r30 sysroot ships Vulkan headers v**335**; `-I third_party/vulkan/include` is added BEFORE and
  `src/vk/dispatch.hpp` has `static_assert(VK_HEADER_VERSION == 130)` (the Android build passes it).
  NDK `libvulkan.so` stub for API 26: 148 exports, Vulkan 1.0 + `vkCreateAndroidSurfaceKHR` only.
- Zalith `gl_bridge.c` (what our EGL must serve, S3): config attribs RGBA8888 + depth 24 +
  `EGL_WINDOW_BIT|EGL_PBUFFER_BIT` + `EGL_OPENGL_ES2_BIT`; `EGL_NATIVE_VISUAL_ID` is passed to
  `ANativeWindow_setBuffersGeometry(win, 0, 0, fmt)` before `eglCreateWindowSurface(win)`;
  `eglBindAPI(EGL_OPENGL_API)` only if `POJAV_RENDERER` starts with `opengles3_desktopgl`, else
  `EGL_OPENGL_ES_API`; context attribs `EGL_CONTEXT_CLIENT_VERSION = LIBGL_ES` (default 2); contexts
  may share (`share_list`); on a dead window it falls back to a 1x1 `eglCreatePbufferSurface`;
  `eglQuerySurface(EGL_WIDTH/HEIGHT)`; `eglSwapInterval` from `glfwSwapInterval`.
- Zalith GLFW flow for 1.12.2 (bytecode of `lwjgl-lwjglx.jar` `Display` + merged `GLFW`): one
  `glfwCreateWindow(w, h, title, 0, 0)` → `pojavCreateContext(NULL)` = one context, never shared;
  `glfwDestroyWindow` does not destroy it. `pojavInit`/`pojavCreateContext`/`pojavMakeCurrent`/
  `pojavSwapBuffers` run on the GLFW (render) thread; `setupBridgeWindow` (UI thread) only flags
  `STATE_RENDERER_NEW_WINDOW`. `pojavInit` sets `R8G8B8X8` geometry and, unless
  `POJAV_VSYNC_IN_ZINK`, the native window swap interval 0. Of the 19 EGL names, `eglGetCurrentContext`,
  `eglGetCurrentSurface` and `eglQuerySurface` (only via `set_getmainfbsize`) are never reached.
- Zalith `gl_swap_surface` with a new window creates a new EGL window surface **without**
  `eglDestroySurface` on the old one (handled by D34). `pojavTerminate` (GL4ES case) passes
  `potatoBridge.eglDisplay`, which `gl_bridge` never sets: every call gets `EGL_NO_DISPLAY`.
  `eglSwapBuffers` failing with `EGL_BAD_SURFACE` makes Zalith wait 750 ms and fall back to a 1x1 pbuffer.
- NDK r30, `--target=aarch64-linux-android26`: `thread_local` compiles to `__emutls_get_address`
  calls; android29 uses `TPIDR_EL0` directly (objdump of a test TU). Basis of D29.
- `vulkan.h` includes `vulkan_android.h` only under `VK_USE_PLATFORM_ANDROID_KHR`;
  `vkCreateAndroidSurfaceKHR` is **not** in `vulkan_core.h`; it is in `vulkan_android.h`
  (`VK_KHR_ANDROID_SURFACE_SPEC_VERSION 6`).

## Code approach

1. **Translation** — map each GL/EGL entry point the game actually reaches to its exact semantics.
2. **Decomposition** — split GL's global state machine into small packed state blocks.
3. **Smart emulation** — emulate only what 1.12.2 uses (fixed-function → specialized pipelines,
   GL_QUADS → index buffers, display lists → recorded draws); skip everything else.
4. **Recomposition** — assemble into Vulkan pipelines/command buffers with caching, zero redundant work.

## Decisions (recorded)

- D1 Architecture: GL→Vulkan translation layer as a `.so` replacing libGL (+ EGL). No jar/LWJGL patching.
- D2 LWJGL source of truth: ZalithLauncher2 LWJGL 3.3.3 **runtime** (`assets/app_runtime/lwjgl/3.3.3`)
  + arm64-v8a natives from `libs/lwjgl-3.3.3-natives-release.aar` (revised in S1).
- D3 Scope: renderer `.so` only.
- D4 Storage: Vulkan headers committed; jar + LWJGL fetched by script with SHA1.
- D5 Build: NDK r30 (`30.0.16248370`), CMake + Ninja, minSdk 26, arm64-v8a only, C++23,
  `-fno-exceptions -fno-rtti`, `c++_static`.
- D6 Android surface: `vulkan_android.h` from v1.1.130 is a 4th source of truth (committed).
- D9 This file stays in English.
- D10 Session plan S1–S9 below approved.
- D8a One library for GL + EGL (`rendererGLPath` = `rendererEGLPath`). D8b name: `liborionvk.so`.
- D11 Reported GL: **3.0 core profile A** — `OpenGL13/14/15/20/21/30` must be true, so every function
  of `check_GL13..check_GL30` must resolve. No ARB/EXT extensions advertised.
- D12 GL lookup: export `glXGetProcAddress`; GL entry points are hidden from the dynamic symbol table.
- D12a `glXGetProcAddress` = compile-time perfect hash (generated).
- D13 STUB entries all point to one shared trap (log + abort).
- D15 Vulkan loading: `dlopen("libvulkan.so")` → `vkGetInstanceProcAddr`; every device-level function
  through `vkGetDeviceProcAddr` (no loader trampoline, no link to libvulkan). NDK API-26 `libvulkan.so`
  stub exports only 1.0 + `vkCreateAndroidSurfaceKHR` (148 functions; no 1.1 entry points).
- D16 2 frames in flight.
- D17 GPU memory: VMA. D17a pinned **v3.5.0** (`vk_mem_alloc.h` SHA1 `fbf6624f…`; compiles against header
  130 with NDK r30; v3.0.1 does not). D17b committed at `third_party/vma/` (MIT), built in its own TU
  with `-isystem` (it is not `-Wall -Wextra` clean).
- D18 Debug builds only: enable `VK_LAYER_KHRONOS_validation` + `VK_EXT_debug_utils` if present; Release has no code for it.
- D19 Present mode: `eglSwapInterval(0)` → MAILBOX > IMMEDIATE > FIFO; `≥ 1` → FIFO.
- D20 Pre-rotation: `preTransform = currentTransform`; rotation applied by us (clip space / viewport / scissor / readback).
- D21 Default framebuffer = swapchain image directly (COLOR_ATTACHMENT + TRANSFER_SRC), no per-frame blit.
- D22 Submit and present on the GL thread (no cross-thread queue).
- D23 Default-framebuffer depth: `X8_D24_UNORM_PACK32` > `D32_SFLOAT` (no stencil; Zalith asks EGL depth 24).
- D24 Swapchain color: 8-bit UNORM (`R8G8B8A8_UNORM` or `B8G8R8A8_UNORM`, whichever the surface offers).
- D25 Device features `wideLines`, `fillModeNonSolid`, `logicOp`: enabled when supported, none required (fallback: S6).
- D26 Swapchain image count: `max(minImageCount, 3)`, clamped to `maxImageCount`.
- D27 Host test of the portable Vulkan core with Mesa lavapipe (container only, not a source of truth).
- D28 Default-framebuffer depth: transient attachment in lazily-allocated memory (fallback device-local).
- D29 Current context: one process-wide pointer (no `thread_local`, which is emutls on API 26).
  `eglMakeCurrent` from a second thread while bound → `EGL_BAD_ACCESS`; a release there is a no-op;
  `eglGetCurrent*` answer only on the owner thread. `eglGetError` state is process-wide.
- D30 Dynamic exports: `glXGetProcAddress` + `eglGetProcAddress` only; `eglGetProcAddress` answers
  the 19 Zalith names + itself, NULL otherwise.
- D31 EGL types/constants from the NDK r30 sysroot headers (SHA1 above); host tests copy them.
- D32 Vulkan core + frame ring created at `eglInitialize` (failure → `EGL_NOT_INITIALIZED`).
- D33 Pbuffer = real offscreen R8G8B8A8 image + depth target; `eglSwapBuffers` on a pbuffer submits
  the frame without present and begins the next one.
- D34 A window surface keeps its swapchain + `VkSurfaceKHR` only while current; released when the
  binding moves away, rebuilt by `eglMakeCurrent`. `ANativeWindow` is acquired from
  `eglCreateWindowSurface` to `eglDestroySurface`.
- D35 A frame begins at bind and right after each swap; the swapchain image is acquired lazily at the
  first default-framebuffer use (`egl::default_target`).
- D36 `eglBindAPI` accepts `EGL_OPENGL_API` and `EGL_OPENGL_ES_API`; any client version; all contexts
  share one object namespace (`share_context` only has to be valid).
- D37 `EGL_NATIVE_VISUAL_ID` = 2 (`AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM`).
- D38 One config: RGBA8888, depth 24, stencil 0, `WINDOW|PBUFFER`, renderable/conformant
  `ES2|ES3|OPENGL`, swap interval 0..1; unmatched requests → 0 configs.
- D39 `eglSwapBuffers` → `EGL_BAD_SURFACE` only for `VK_ERROR_SURFACE_LOST_KHR` or a swapchain that
  cannot be rebuilt; OUT_OF_DATE / SUBOPTIMAL / zero size are handled internally.
- D40 S3 host tests: pbuffer path + error paths on lavapipe; window path compiled only until S9.

## Open decisions (ask before the session that needs them)

- D7 GLSL path (ARBShaderObjects/GL20 used by 1.12.2): runtime GLSL→SPIR-V compiler or precompiled set?
- D8 Packaging: Zalith renderer plugin v2 APK vs. side-loaded libs (rendererId must start with
  `opengles` to get the EGL bridge).
- D14 Strings reported by `glGetString` (GL_VENDOR / GL_RENDERER / GL_VERSION; 1.12.2 checks the vendor
  for "nvidia"/"ati") and the exact `glGetIntegerv` answers for 0x821B/0x821C/0x821D/0x821E (S4).

## Session plan

Each session: start by running `scripts/fetch_sources.sh`, re-read this file, ask open decisions it needs.

Build (needs NDK r30):
```
cmake -G Ninja -B build -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
Host tests (D27; needs `mesa-vulkan-drivers`, optionally `vulkan-validationlayers`):
```
cmake -G Ninja -B build-host -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ -DORIONVK_NDK=$NDK
cmake --build build-host && ctest --test-dir build-host --output-on-failure
```
Implementing a REAL GL function = adding a strong `extern "C"` definition with the ABI in
`docs/gl_exports.txt`; until then the generated weak alias routes it to the trap.

| # | Session | Output |
|---|---|---|
| S0 | Setup (done) | CLAUDE.md, pinned sources, `tools/jvm_refs.py` |
| S1 | Export surface (done) | Exact native `gl*` names reached via LWJGL 3.3.3 (incl. what `GL.createCapabilities` requires) + EGL set → `docs/abi_surface.md`, generated by a tool. Build skeleton (D5) |
| S2 | Vulkan core (done) | `src/vk/`: dispatch (D15), core instance/device/VMA (D17/D18/D25), depth target (D23/D28), frame ring + streaming arena (D16), swapchain + pre-rotation (D19–D21, D24, D26). Host-tested on lavapipe; Android swapchain/pre-rotation orientation unverified until S9 |
| S3 | EGL shim (done) | `src/egl/`: the 20 EGL functions (D29–D39), `egl::default_target` for the GL layer, pbuffer frames; Swapchain `lost`/`take_wait`; FrameRing skips the fence wait after a failed submit. Host-tested (D40); window path unverified until S9 |
| S4 | GL state decomposition | Packed state blocks, matrix stacks, enable/disable, push/pop attrib, error model |
| S5 | Geometry | Immediate mode, client arrays, VBOs, display lists, GL_QUADS → indices, streaming buffers |
| S6 | Fixed-function emulation | Pipeline keys + cache, specialized SPIR-V (alpha test, fog, texenv, lighting, texgen) |
| S7 | Textures & framebuffers | TexImage/SubImage/Copy/Read/GetTexImage, FBO (GL30/ARB/EXT), renderbuffers |
| S8 | GLSL programs | ARBShaderObjects + GL20 path (D7) |
| S9 | Recomposition & integration | Zalith plugin packaging (D8), on-device run, profiling, hot-path audit |
