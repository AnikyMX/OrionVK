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
| Realms library of 1.12.2 (D50) `realms-1.10.22.jar` | `third_party/mc/realms-1.10.22.jar` (gitignored), from libraries.minecraft.net as listed in the official 1.12.2 version JSON (SHA1 `832d95b9f40699d4961394dcf6cf549e65f15dc5`) | SHA1 `bd0dccebdf3744c75f1ca20063f16e8f7d5e663f` |
| ZalithLauncher2 LWJGL **3.3.3 runtime** (exactly what the game loads) | `third_party/lwjgl/3.3.3/*.jar` (gitignored), from `ZalithLauncher/src/main/assets/app_runtime/lwjgl/3.3.3/` | ZalithLauncher2 commit `8a199613428f31df36acbe15b9b0474a46f38c55`; `lwjgl-3.3.3-merged-modules.jar` SHA1 `d3793a70…` |
| EGL headers `EGL/egl.h`, `EGL/eglplatform.h`, `KHR/khrplatform.h` (D31) | NDK r30 sysroot `usr/include` (not copied into the repo; CMake checks the SHA1 and, for host builds, copies the three files from `ORIONVK_NDK`) | `egl.h 76ae5221…` (generated 20240715), `eglplatform.h 6b208168…`, `khrplatform.h f9a24ab3…` |
| OpenGL 3.0 specification (`glspec30.pdf`, Sept 23 2008) (D48) | `third_party/khronos/glspec30.pdf` (gitignored); read with `pdftotext -layout` | KhronosGroup/OpenGL-Registry commit `6af574a14089ccfee87efe230ebcdd8742859813`, SHA1 `9d20fb0d…` (registry.khronos.org is behind a Cloudflare JS challenge; the raw GitHub URL is used) |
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

- Game jars for every bytecode tool: `third_party/mc/1.12.2.jar:third_party/mc/realms-1.10.22.jar` (D50).
- `tools/jvm_refs.py <game.jar>[:<realms.jar>] <lwjgl_dir>` — lists every `org/lwjgl/*` method the game references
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
- `tools/gl_args.py <game.jar> <lwjgl_dir> docs/gl_exports.txt docs/gl_args_1.12.2.txt` — constant arguments
  reaching every native GL function (whole-program abstract interpretation of game + LWJGL bytecode:
  parameters, fields, return values and int arithmetic resolved per SCC; `JNI.callXxx` through
  `getFunctionAddress("gl…")` pointers; loop-carried values and anything unresolved reported as `?` with the
  creating method). Enum names come from LWJGL's own `GL_*` constant fields. Deterministic across hash seeds.
- `tools/gl_lists.py <game jars> <lwjgl_dir> src/gl/objects.cpp glspec30.pdf <out>` — GL natives reachable
  between glNewList and glEndList (bytecode order, call-graph closure with virtual dispatch); each must be in
  `kListRecorded[]` or `kListImmediate[]` of `src/gl/objects.cpp`, and every immediate name must be in the
  glspec30 5.5 text. Output committed at `docs/gl_lists_1.12.2.txt`; runs in `ctest`.
- `tools/check_gl_enums.py` (every `GL_*` value in `src/gl/enums.hpp` = LWJGL constant field),
  `tools/check_gl_abi.py` (every prototype in `src/gl/api.hpp` = REAL ABI in `docs/gl_exports.txt`),
  `tools/check_gl_accept.py` (enums each implemented entry point accepts, swept over [-1, 0xFFFF] by
  `host_gl_state --accepted` and `host_gl_geometry --accepted` = the bytecode constants ± listed deltas with
  reasons), `tools/check_gl_defaults.py` (initial state =
  glspec30 tables/prose; needs `pdftotext`). All four run in `ctest`.
- `tests/host_gl_state.cpp` — test of the GL state layer (D47), CPU only at run time (links the core): enables/errors/dirty bits,
  matrices vs a double reference written from glspec30 2.12.2, light position / eye plane transforms,
  color material, push/pop attrib, queries; `--accepted` / `--defaults` feed the Python checks.
- `tools/embed_spirv.py <out.inc> name=file.spv ...` — embeds SPIR-V as uint32 arrays (run by CMake after the pinned
  NDK r30 `glslc` (shaderc v2022.3 8045a61b, version checked at configure) and `spirv-val`, D61).
- `tools/check_ff.py <repo> <ndk shader-tools> <lwjgl_dir>` — S6 interface cross-check: C++ Push/Xform/Env block
  offsets = std140 offsets glslc assigns (shaders recompiled without -O so names survive), SpecIds + every
  specialization bit in `src/shaders/ff_common.glsl` = `src/gl/ff.hpp`, GL compare / logic-op enum order (LWJGL)
  = VkCompareOp / ff.cpp `kOps[]` (pinned `vulkan_core.h`), Vk values fit their key fields. Runs in `ctest`.
- `tests/host_gl_draw.cpp` — S6 host test through a real EGL pbuffer on lavapipe + sync validation: every case
  draws, reads the pbuffer back and compares pixels with values computed from the glspec30 equations (clears and
  masks, y orientation / viewport, culling, depth / mask / polygon offset, blending, alpha test, fog x3, lighting
  incl. normalize / rescale / color material / normal arrays, texenv MODULATE / REPLACE / COMBINE, flat quads,
  logic op native + emulated, lines width 1 / 3 native + emulated, display list + VBO, pre-rotation math, cache).
- `tests/host_gl_geometry.cpp` — S5 host test through a real EGL pbuffer context on lavapipe + sync
  validation: immediate mode, interleaved / partial / separate client arrays, VBOs mapped and staged (forced
  with `vk::force_staging`), orphaning + retire, display lists, quad indices, matrix snapshots and dirty hook,
  draw modes and errors; every byte a packet points at is read back from the GPU and compared.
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
- S4 constant-argument facts (`docs/gl_args_1.12.2.txt`): glEnable caps = CULL_FACE, LIGHTING,
  COLOR_MATERIAL, FOG, DEPTH_TEST, NORMALIZE, ALPHA_TEST, BLEND, COLOR_LOGIC_OP, TEXTURE_GEN_S/T/R/Q,
  TEXTURE_2D, POLYGON_OFFSET_LINE/FILL, RESCALE_NORMAL, LIGHT0..7 (`bus.<clinit>` / `bus$q$1.a` loop i < 8);
  glPushAttrib only 0x2040; matrix modes MODELVIEW/PROJECTION/TEXTURE; units TEXTURE0..2 in code plus
  `ccx.b/c` looping TEXTURE0 + i over post-shader samplers (vanilla programs: at most 2 samplers).
  GL-invalid values 1.12.2 can send: `glActiveTexture(0)` (`bus$q$1.a`), blend factor -1 (`ccv.a`, unknown
  JSON name), `glTexGen(coord, OBJECT_LINEAR, …)` as pname, `glFogi(FOG_DISTANCE_MODE_NV)` (only with the NV
  extension). glGetIntegerv: 0x821B/C/D/E + 0x9126 from LWJGL; VIEWPORT (ActiveRenderInfo) and six MAX_*
  (snooper `bib.b`) from the game; glGetFloatv MODELVIEW/PROJECTION_MATRIX.
- Vendor string effect in 1.12.2: `cii.a` ("nvidia") is written, never read; `cii.b` ("ati") only feeds
  `cii.Q`, never read. GL strings are display-only (F3, crash report).
- LWJGL `GL.createCapabilities` (bytecode): `glGetError` must be 0 first; MAJOR via glGetIntegerv, MINOR if
  no error and major >= 3, else parse `glGetString(VERSION)`; >= 3.0 → NUM_EXTENSIONS + glGetStringi loop;
  CONTEXT_FLAGS bit 0 = forward compatible; PROFILE_MASK only for >= 3.2.
- glspec30 semantics used in S4: light POSITION transformed by the modelview when specified (2.19.1);
  EYE_PLANE = p M^-1 (2.12.4); ColorMaterial tracks the current color while enabled, values persist
  (2.19.3); AlphaFunc ref / ClearColor / ClearDepth are clampf/clampd (table 2.2); initial viewport =
  window size, 0 without a window (2.12.1); attribute groups `lighting` / `enable` from the chapter 6 tables.
- S5 geometry facts (bytecode, `/1.12.2.jar:realms-1.10.22.jar`): glBegin/glEnd/glTexCoord2f/glVertex3f only in
  FontRenderer (`bip.a(IZ)F`, `bip.b(CZ)F`), `glBegin(TRIANGLE_STRIP)`, 4 vertices per glyph, nothing else
  inside Begin/End. glDrawArrays only from `bul.a` (client arrays) and `cdz.a(I)V` (VBO); modes LINES,
  LINE_STRIP, TRIANGLE_STRIP, TRIANGLE_FAN, QUADS (Realms `Tezzelator.begin` only QUADS). Vertex formats
  (`cdy.<clinit>`): POSITION f32×3, COLOR u8×4, UV0 f32×2, UV1 (lightmap) s16×2, NORMAL s8×3 + 1 pad byte; 12
  formats of 12–28 bytes. VBOs: `cdz` + `cii` wrappers, only ARRAY_BUFFER / STATIC_DRAW, re-uploaded with
  glBufferData; "Use VBOs" defaults to true (`bid` field `w` = 1). Display lists: compiled in `brs.d`
  (ModelRenderer), `buy.q/r/s` (sky/stars), `bxm.a` (chunks when VBOs are off), always COMPILE; called from
  `brs.a/b`, `buy.a(FI)V`, `bva.a`. Inside a compile only glDrawArrays, glPush/PopMatrix, glMultMatrixf (+ client
  state / pointers / buffer binds executed immediately, glspec30 5.5) (`docs/gl_lists_1.12.2.txt`).
- Realms 1.10.22 references 20 LWJGL methods, all among the game's 256 (S1 ABI surface unchanged); it calls GL
  directly (glBindTexture, glTexImage2D(BGRA, UNSIGNED_INT_8_8_8_8_REV), glTexParameteri, glEnable/Disable of
  TEXTURE_2D/BLEND/ALPHA_TEST/FOG/LIGHTING, glColor4f, matrices). Its `glActiveTexture(-1)` in gl_args is a
  path-insensitive artifact (field set to TEXTURE0 before the call).
- glspec30 semantics used in S5: DrawArrays = Begin + ArrayElement(first..) + End, current values of enabled
  arrays indeterminate after (2.8); table 2.4 pointer sizes/types (vertex/texcoord cast, color/normal normalize);
  incomplete primitives ignored (2.6.1); display lists dereference array pointers at compile time, the list is
  bound to its name at EndList, the commands of 5.5 execute immediately; BindBuffer on an unused name creates
  the object (2.9); 2.9 does not define bindings of a deleted buffer (OrionVK clears them).
- S6 bytecode facts (`1.12.2.jar`): `glShadeModel` only through `bus.j`: SMOOTH (7425) at 11 sites (`bib.a`, `bir.a`,
  `bjr.a`, `bkk.a`, `buq.a` x2, `bus$q$1.a` state reset, `buy.a`, `bxd.a`, `bzc.a`, `cbx.a`), FLAT (7424) at 10
  (`bhz.b`, `bir.a`, `bjr.a`, `bkk.a`, `buq.a` x2, `buy.a`, `bxd.a`, `bzc.a`, `cbx.a`): SMOOTH ... FLAT pairs around
  gradient draws.
  `glTexEnvi(COMBINE ...)` only in `caa.a/g` (entity tint: INTERPOLATE / CONSTANT / PRIMARY_COLOR / TEXTURE0-1) and the
  reset in `bus$q$1.a`. `glLogicOp` only from `bje.c` (GuiTextField selection): `bus$o.n` = OR_REVERSE (5387) with
  `glColor4f(0, 0, 255, 255)`, TEXTURE_2D off, POSITION-only format. Line widths 1, 2, 3, 4, 6 (`gl_args`).
- glspec30 semantics used in S6: provoking vertex for flatshading is the last of a line / i+2 of a strip or fan / 4i of
  a quad (2.19.7, table 2.13); fog distance may be |ze| and f may be per vertex (3.11); depth test disabled also skips
  depth updates (4.1.6); logic op enabled = blending disabled (4.1.11); Clear honours the color / depth masks and the
  scissor, not the viewport (4.2.3); aliased line width rounds to the nearest integer, at least 1 (3.5.2); polygon
  offset o = m x factor + r x units (3.6.5, eq. 3.11); COMBINE INTERPOLATE = Arg0 Arg2 + Arg1 (1 - Arg2) (table 3.26);
  signed integer normalization is (2c + 1) / (2^b - 1) (table 2.10), Vulkan SNORM is c / (2^(b-1) - 1): < 1/255 apart.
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
- D14 `glGetString`: VENDOR `"OrionVK"`, RENDERER = `VkPhysicalDeviceProperties::deviceName`, VERSION `"3.0"`.
  `glGetIntegerv`: MAJOR_VERSION 3, MINOR_VERSION 0, NUM_EXTENSIONS 0, CONTEXT_FLAGS 0 (not forward-compatible,
  so LWJGL loads the fixed-function entry points). `glGetStringi` is never reached (0 extensions).
- D41 4 texture units (bindings + fixed-function per-unit state); `MAX_TEXTURE_IMAGE_UNITS` =
  `MAX_VERTEX_TEXTURE_IMAGE_UNITS` = 4; a unit outside 0..3 → `GL_INVALID_ENUM`.
- D42 GL error model: an enum outside the verified set → `GL_INVALID_ENUM` and the call is ignored; matrix /
  attrib stack overflow / underflow → `GL_STACK_OVERFLOW` / `GL_STACK_UNDERFLOW`; the first error is sticky
  until `glGetError`. No INVALID_OPERATION checks inside glBegin/glEnd, no INVALID_VALUE range checks.
  Debug builds log the first occurrence of each error.
- D43 Matrices: float (double arguments converted to float first); stack depth 32 for modelview,
  projection and each unit's texture stack.
- D44 `glPushAttrib`: only `GL_ENABLE_BIT` and `GL_LIGHTING_BIT` are saved (the only mask 1.12.2 sends is
  0x2040); attrib stack depth 16; other bits are not saved (Debug logs once).
- D45 No current context is not checked in Release: GL entry points read one global `gl::cur` set by
  `eglMakeCurrent` (D29). Debug builds abort with the function name.
- D46 Setters compare against the stored value; only a change writes it and sets the block's dirty bit
  (S6 rebuilds pipeline keys from the dirty mask).
- D48 The OpenGL 3.0 specification is a source of truth (GL default state, semantics); pinned above.
- D49 `glGetIntegerv` answers from Vulkan limits (snooper only): MAX_VERTEX_ATTRIBS = `maxVertexInputAttributes`,
  MAX_ARRAY_TEXTURE_LAYERS = `maxImageArrayLayers`, MAX_FRAGMENT/VERTEX_UNIFORM_COMPONENTS =
  `maxUniformBufferRange / 4` (each clamped to INT32_MAX); captured at `eglInitialize` with the renderer string.
- D47 S4 scope = state setters, current attributes outside Begin/End, matrices, push/pop attrib, glGet*,
  glGetError; host test `tests/host_gl_state.cpp` (CPU only); `tools/gl_args.py` output committed at
  `docs/gl_args_1.12.2.txt`.

- D50 The Realms library of 1.12.2 (`com.mojang:realms:1.10.22`, from the official 1.12.2 version JSON
  `832d95b9…`; jar SHA1 `bd0dcceb…`) is a source of truth: it calls GL directly. `jvm_refs.py`, `abi_surface.py`
  and `gl_args.py` take `1.12.2.jar:realms-1.10.22.jar`.
- D51 S5 output = draw packets (geometry source, vertex layout, count/indices, current attributes, matrix
  snapshot) in a per-frame list; no `vkCmdDraw` until S6. Host test compares packets + buffer bytes with a CPU
  reference.
- D52 Draw modes: the verified set only (LINES, LINE_STRIP, TRIANGLE_STRIP, TRIANGLE_FAN, QUADS); others →
  `GL_INVALID_ENUM` (D42).
- D53 GL_QUADS → one shared static uint32 index buffer (0,1,2,0,2,3, …), grown on demand; a quad draw uses
  `vertexOffset = first`. Other modes are native Vulkan topologies.
- D54 Client arrays: vertex bytes `[first, first+count)` copied verbatim (game layout) into the streaming arena;
  when every enabled array lies inside one stride of one buffer (interleaved), one memcpy of count × stride.
- D55 `glBufferData` always makes a new allocation (orphan); the old one is freed once the frames that used it
  have retired (fence). No stall.
- D56 VBO / display-list memory: device-local + host-visible mapped when the device has it, else device-local
  filled through a staging buffer + `vkCmdCopyBuffer` at frame start.
- D57 Display lists: compile copies vertex data into list-owned memory and records a compact command list
  (draw / push / pop / mult matrix); `glCallList` replays it into packets. Any other compiled command is executed
  immediately, not recorded (Debug logs once per function).
- D58 Immediate mode: each `glVertex` writes pos f32×3, tex0 f32×2, current color u8×4 (24 bytes) to the streaming
  arena; normal and tex1 come from the current values as packet constants.
- D59 Matrices reach packets as snapshots written to the frame arena only when a matrix changed since the last
  packet; other fixed-function state is left to S6 through one packet-creation hook carrying the dirty mask.
  (S6: the snapshot became D62's push constants + Xform block; packets are now a test-only capture.)
- D60 S6 scope: packets become real draws (render pass, pipelines, vkCmdDraw on the current target) and `glClear` is
  implemented; until S7 every unit with TEXTURE_2D enabled samples a 1x1 white texture.
- D61 Shaders: one GLSL vertex + fragment uber-shader pair compiled at build time by the pinned NDK r30 `glslc`
  (shaderc v2022.3), checked with `spirv-val`, embedded in the .so; features chosen per pipeline by specialization
  constants. No runtime compiler.
- D62 Per-draw data: frequently changing values in push constants; large blocks (lights, fog, texenv, texture
  matrices, ...) written to the frame arena only when dirty and bound as a dynamic-offset UBO.
- D63 Pipelines: created synchronously on first use of a key; one `VkPipelineCache` with save/load hooks (in memory
  in S6; the on-disk location is decided in S9).
- D64 Flat shading: QUADS with FLAT use a second shared index pattern (3,0,1, 3,1,2) so each triangle's first vertex
  is GL's provoking vertex 4i (glspec30 table 2.13); strips, fans and lines keep the Vulkan first-vertex rule
  (Debug logs it once).
- D65 Fog distance = |ze| interpolated from the vertices; f (LINEAR / EXP / EXP2) computed per fragment, clamped
  to [0, 1] (glspec30 3.11).
- D66 Dynamic state: viewport, scissor, line width, depth bias; everything else is in the pipeline key.
- D67 Logic op without the `logicOp` feature: only OR_REVERSE is used (`bje.c`, GuiTextField selection, color
  (0,0,1,1), no texture); emulated as shader output 1 with blend (ONE_MINUS_DST_COLOR, CONSTANT_COLOR) and blend
  constant = current color, exact for a uniform binary color; otherwise drawn without logic op (Debug log).
- D68 Wide lines (no `wideLines`, or width outside `lineWidthRange`): expanded in the vertex shader, one 6-vertex
  instance per segment reading the same vertex buffer twice with INSTANCE input rate; separate wide-line pipeline.
- D69 glClear: a clear before the render pass's first draw becomes loadOp CLEAR; later clears use
  `vkCmdClearAttachments`; with a partial color mask or depth mask off, a full-screen quad with a dedicated
  pipeline honours the masks.
- D70 Textures: one descriptor set with 4 combined image samplers (D41), cached by the per-unit (view, sampler)
  tuple and bound only on change; the dynamic UBO lives in a separate fixed set. S6 has only the white texture.
- D71 Texture image format follows the data format of the defining `glTexImage2D` (BGRA → `B8G8R8A8_UNORM`, RGBA →
  `R8G8B8A8_UNORM`; internal format RGBA / RGBA8 only); uploads / readbacks in the other order are swizzled on the CPU.
  If `B8G8R8A8_UNORM` lacks sampled + linear filter, transfer dst/src, blit src/dst or color attachment + blend (checked at
  `eglInitialize`), BGRA textures are stored as `R8G8B8A8_UNORM` with a CPU swizzle.
- D72 Texture uploads: the data is copied into the frame arena at the call; the copy to the image is recorded in the frame
  upload command buffer if no draw of the current frame used the texture yet, else the render pass is ended, the copy +
  barriers are recorded inline and the pass resumes with LOAD.
- D73 Offscreen targets (FBO color textures, renderbuffers) are rendered in GL row order (GL row 0 = image row 0, no y
  flip) like uploaded textures; only the default framebuffer (swapchain / pbuffer) is y-flipped. Front face, projection
  and viewport / scissor depend on the target (front face is a pipeline-key bit).
- D74 FBO depth storeOp is adaptive: DONT_CARE until a pass on that FBO begins with depth LOAD, then STORE for that FBO
  from then on (the first split loses depth once).
- D75 `GL_CLAMP` per glspec30 table 3.22: NEAREST → `CLAMP_TO_EDGE`, LINEAR → `CLAMP_TO_BORDER` with
  `FLOAT_TRANSPARENT_BLACK` (GL's default border color, never changed by 1.12.2); min / mag disagreeing → the mag
  filter decides (Debug logs once).
- D76 `glReadPixels` / `glGetTexImage` (screenshots only): end the pass, copy into a readback buffer, submit the frame's
  command buffer so far, wait its fence, convert on the CPU (swizzle / flip / pre-rotation) into the client pointer, then
  continue the frame in a new command buffer.
- D77 VkImage created at `glTexImage2D` level 0 with min(MAX_LEVEL, log2(max(w, h))) + 1 levels; other levels of a
  consistent size only mark the level defined; level 0 redefined with the same size / format keeps the image, otherwise
  a new image (the old one retires through the fence, D55); a level outside the image → new image, old levels copied.
- D78 `glCopyTexSubImage2D` (only the main-menu panorama blur, `blr.g`): end the pass, `vkCmdBlitImage` (format
  conversion, y flip when the source is the default framebuffer, NEAREST 1:1), barriers, resume with LOAD;
  `vkCmdCopyImage` when the formats are equal.
- D79 Renderbuffer DEPTH_COMPONENT24 → same order as D23 (`X8_D24_UNORM_PACK32` > `D32_SFLOAT`), ordinary device-local
  memory (not transient: D74 may store it).
- D80 `PROXY_TEXTURE_2D` succeeds when w, h ≤ `maxImageDimension2D` and w × h × 4 ≤ 1/4 of the largest DEVICE_LOCAL
  heap; otherwise every level parameter of the proxy reads 0.
- D81 Upload staging: uploads of 1 MiB or more use their own host-visible staging buffer (VMA), retired through the
  fence after the frame; smaller uploads use the frame arena (the arena never keeps a loading-time size).
- D82 `glCopyTexSubImage2D` from a default framebuffer pre-rotated 90 / 270 (D20): exact transpose through a buffer
  (physical columns → buffer → rows of a temporary image of the source format), then the D78 blit to the destination.
- D83 Texture images always have SAMPLED | TRANSFER_DST | TRANSFER_SRC | COLOR_ATTACHMENT usage (any texture may become
  an FBO attachment or a readback / blit source without being recreated).

## Open decisions (ask before the session that needs them)

- D7 GLSL path (ARBShaderObjects/GL20 used by 1.12.2): runtime GLSL→SPIR-V compiler or precompiled set?
- D8 Packaging: Zalith renderer plugin v2 APK vs. side-loaded libs (rendererId must start with
  `opengles` to get the EGL bridge).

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
cmake -G Ninja -B build-host -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ -DORIONVK_NDK=$NDK  # + pdftotext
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
| S4 | GL state decomposition (done) | `src/gl/`: state blocks + dirty bits (D46), enables, client enables, fixed-function state, matrices (D43), push/pop attrib (D44), errors (D42), glGet* (D14, D41, D49); `gl::cur` wired into EGL bind (D45). `tools/gl_args.py` + four Python cross-checks; GL 3.0 spec pinned (D48) |
| S5 | Geometry (done) | `src/gl/geometry.*` + `objects.cpp`: draw packets (D51), immediate mode (D58), client arrays (D54), VBOs (D55/D56, `src/vk/upload.*`, frame upload command buffer + retire list), display lists (D57), quad index buffer (D53), matrix snapshots + dirty hook (D59); Realms jar pinned (D50), `tools/gl_lists.py`; host-tested on lavapipe |
| S6 | Fixed-function emulation (done) | `src/shaders/` uber-shader (D61) built by NDK glslc; `src/gl/ff.*` pipeline keys / cache / uniform blocks (D62-D68), `src/gl/draw.cpp` render passes, glClear (D69), draw recording, white texture (D60, D70); `tools/check_ff.py`, `tests/host_gl_draw.cpp`. Texgen / texture coordinates unobservable until S7; window pre-rotation unverified until S9 |
| S7 | Textures & framebuffers | TexImage/SubImage/Copy/Read/GetTexImage, FBO (GL30/ARB/EXT), renderbuffers |
| S8 | GLSL programs | ARBShaderObjects + GL20 path (D7) |
| S9 | Recomposition & integration | Zalith plugin packaging (D8), on-device run, profiling, hot-path audit |
