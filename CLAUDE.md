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
| ZalithLauncher2 LWJGL **3.3.3** | `third_party/lwjgl/3.3.3/*.jar` (gitignored) | ZalithLauncher2 commit `8a199613428f31df36acbe15b9b0474a46f38c55` |

`scripts/fetch_sources.sh` downloads the gitignored ones and verifies every SHA1. Run it first.
For Zalith native/Kotlin code, shallow-clone that commit into a scratch dir (read only).

Header SHA1: `vulkan.h 1129e818…`, `vulkan_core.h e0bd9c64…`, `vk_platform.h 770a2af4…`, `vulkan_android.h 9b47f249…`
(`vulkan_android.h` added in S0 by decision D6: needed for `vkCreateAndroidSurfaceKHR`).

## Tools

- `tools/jvm_refs.py <game.jar> <lwjgl_dir>` — lists every `org/lwjgl/*` method the game references
  and which LWJGL jar defines it. Output committed at `docs/lwjgl_refs_1.12.2.txt`.

## Verified facts (with how they were checked)

- 1.12.2 references **256** LWJGL methods; **all resolve** in Zalith LWJGL 3.3.3:
  177 in `lwjgl-opengl.jar`, 75 in `lwjgl-lwjglx.jar` (LWJGL2 compat: Display, Mouse, Keyboard,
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
- D2 LWJGL source of truth: ZalithLauncher2 LWJGL 3.3.3.
- D3 Scope: renderer `.so` only.
- D4 Storage: Vulkan headers committed; jar + LWJGL fetched by script with SHA1.
- D6 Android surface: `vulkan_android.h` from v1.1.130 is a 4th source of truth (committed).
- D9 This file stays in English.
- D10 Session plan S1–S9 below approved.

## Open decisions (ask before the session that needs them)

- D5 Build: NDK version, CMake/other, min Android API, ABIs, C++ standard, exceptions/RTTI off?
- D7 GLSL path (ARBShaderObjects/GL20 used by 1.12.2): runtime GLSL→SPIR-V compiler or precompiled set?
- D8 Packaging: Zalith renderer plugin v2 APK vs. side-loaded libs; one `.so` for GL+EGL or two?

## Session plan

Each session: start by running `scripts/fetch_sources.sh`, re-read this file, ask open decisions it needs.

| # | Session | Output |
|---|---|---|
| S0 | Setup (done) | CLAUDE.md, pinned sources, `tools/jvm_refs.py` |
| S1 | Export surface | Exact native `gl*` names reached via LWJGL 3.3.3 (incl. what `GL.createCapabilities` requires) + EGL set → `docs/abi_surface.md`, generated by a tool. Build skeleton (D5) |
| S2 | Vulkan core | Instance/device/queues, swapchain on ANativeWindow, memory sub-allocator, frame ring, sync |
| S3 | EGL shim | The 20 EGL functions above + `eglGetProcAddress` dispatch, context/surface ↔ Vulkan swapchain |
| S4 | GL state decomposition | Packed state blocks, matrix stacks, enable/disable, push/pop attrib, error model |
| S5 | Geometry | Immediate mode, client arrays, VBOs, display lists, GL_QUADS → indices, streaming buffers |
| S6 | Fixed-function emulation | Pipeline keys + cache, specialized SPIR-V (alpha test, fog, texenv, lighting, texgen) |
| S7 | Textures & framebuffers | TexImage/SubImage/Copy/Read/GetTexImage, FBO (GL30/ARB/EXT), renderbuffers |
| S8 | GLSL programs | ARBShaderObjects + GL20 path (D7) |
| S9 | Recomposition & integration | Zalith plugin packaging (D8), on-device run, profiling, hot-path audit |
