#pragma once
// S6 fixed-function emulation: pipeline keys, the pipeline cache and the uniform blocks of the uber-shader
// (src/shaders/ff_common.glsl). Decisions: D61 (uber-shader + specialization constants), D62 (push constants
// + dynamic-offset UBOs written when dirty), D63 (synchronous creation + VkPipelineCache), D64 (flat quads),
// D66 (dynamic viewport / scissor / line width / depth bias), D67 (logic-op emulation), D68 (wide lines).
#include <cstdint>

#include "gl/geometry.hpp"

namespace orionvk::gl {

// ---- specialization-constant bits (mirror of the #defines in src/shaders/ff_common.glsl) ----------------
enum : std::uint32_t {
    kVsLighting = 1u << 0, kVsColorMaterial = 1u << 1, kVsCmAmbientOnly = 1u << 2, kVsNormalize = 1u << 3,
    kVsRescale = 1u << 4, kVsLight0 = 1u << 8, kVsHasNormal = 1u << 16, kVsHasColor = 1u << 17,
    kVsHasTex0 = 1u << 18, kVsColor3 = 1u << 22,
    kTexGen0 = 1u << 0, kTexUnit0 = 1u << 16,
    kFsUnit0 = 1u << 0, kFsFog = 1u << 4, kFsFogModeShift = 5, kFsAlphaFuncShift = 7, kFsFlat = 1u << 10,
    kFsLogicEmu = 1u << 11,
};
inline constexpr std::uint32_t kAlphaAlways = 7;  // GL_ALWAYS - GL_NEVER: no alpha test

// ---- uniform blocks (std140, ff_common.glsl) --------------------------------------------------------------
struct PushBlock {
    float mv[16];
    float color[4];
    float normal_ref[4];  // xyz current normal, w alpha-test reference
    float tex0[4];
    float tex1[4];
};
static_assert(sizeof(PushBlock) == 128);

struct XformBlock {
    float proj[16];
    float texm[kUnits][16];
    float tex2[4];
    float tex3[4];
    float rot[4];
    float vp[4];
};
static_assert(sizeof(XformBlock) == 384);

struct EnvBlock {
    float light_amb[kLights][4];
    float light_diff[kLights][4];
    float light_pos[kLights][4];
    float model_amb[4];
    float mat_amb[4];
    float mat_diff[4];
    float fog_color[4];
    float fog[4];
    float env_color[kUnits][4];
    float env_scale[kUnits][4];
    float eye_plane[kUnits * 4][4];
};
static_assert(sizeof(EnvBlock) == 848);

// ---- pipeline key -----------------------------------------------------------------------------------------
// Everything that is not dynamic state (D66). Plain bytes: compared with memcmp, hashed word by word.
struct VertexInputKey {
    std::uint8_t n_bindings;
    std::uint8_t pad[3];
    std::uint16_t stride[kArrayCount];
    struct Attr {
        std::uint8_t binding;
        std::uint8_t format;  // VkFormat (every format used is < 256); attributes absent: R8_UNORM at binding 0
        std::uint16_t offset;
    } attr[kArrayCount];
};

struct PipelineKey {
    std::uint32_t vs, tex, fs, env[kUnits];  // specialization constants
    std::uint32_t blend;                     // enable 1 | src_rgb 5 | dst_rgb 5 | src_a 5 | dst_a 5 | op 3
    std::uint32_t misc;                      // see ff.cpp (kMisc*)
    std::uint32_t blend_const;               // D67: RGBA8 of the emulated source color, else 0
    VertexInputKey vi;
};
static_assert(sizeof(PipelineKey) % 4 == 0);

// Fields of PipelineKey::misc.
enum : std::uint32_t {
    kMiscColorMaskShift = 0,   // 4 bits
    kMiscLogicOp = 1u << 4,    // native logic op enabled
    kMiscLogicOpShift = 5,     // 4 bits: VkLogicOp
    kMiscDepthTest = 1u << 9,
    kMiscDepthWrite = 1u << 10,
    kMiscDepthFuncShift = 11,  // 3 bits: VkCompareOp
    kMiscCullShift = 14,       // 2 bits: VkCullModeFlags
    kMiscDepthBias = 1u << 16,
    kMiscTopologyShift = 17,   // 3 bits: VkPrimitiveTopology
    kMiscWide = 1u << 20,      // D68 wide-line expansion
    kMiscPassShift = 21,       // 4 bits: render pass class
};

// Render pass classes: (color format, depth format) pairs; pipelines are created against the class's
// LOAD/LOAD render pass (every pass of a class is compatible).
inline constexpr std::uint32_t kMaxPassClasses = 16;
std::uint32_t pass_class(VkFormat color, VkFormat depth);  // kMaxPassClasses: table full
// Render pass for a class with the given load ops (cached). color_load: VK_ATTACHMENT_LOAD_OP_LOAD keeps the
// contents (initial layout COLOR_ATTACHMENT_OPTIMAL), CLEAR / DONT_CARE start from UNDEFINED.
VkRenderPass render_pass(std::uint32_t cls, VkAttachmentLoadOp color_load, VkAttachmentLoadOp depth_load);

// Shared Vulkan objects of the fixed-function path (created on first use).
struct FfObjects {
    VkDescriptorSetLayout ubo_layout;  // set 0: Xform + Env, dynamic offsets
    VkDescriptorSetLayout tex_layout;  // set 1: 4 combined image samplers (D70)
    VkPipelineLayout layout;           // + 128 bytes of push constants
    VkShaderModule vert, wide, frag, clear_vert, clear_frag;
    VkPipelineCache cache;             // D63
};
extern FfObjects ff;
bool ff_init();      // idempotent; false (logged) on failure
void ff_shutdown();  // device idle

// The pipeline for a key (created synchronously on a miss, D63). VK_NULL_HANDLE on failure (logged once).
VkPipeline ff_pipeline(const PipelineKey& k);
// glClear with a partial color mask (D69): pipeline of the clear shaders for (class, mask).
VkPipeline clear_pipeline(std::uint32_t cls, std::uint32_t color_mask);
std::uint32_t ff_pipeline_count();

// D63 hooks for S9: serialized VkPipelineCache contents / seed data given at ff_init.
std::size_t ff_cache_data(void* out, std::size_t capacity);
void ff_cache_seed(const void* data, std::size_t size);

// Key building (ff.cpp). State bits: depend only on State (rebuilt when its blocks are dirty).
void key_state(const State& s, PipelineKey& k);
// Geometry bits: vertex input + topology + attribute presence. False: the draw uses a vertex format the device
// cannot fetch (logged once in Debug); nothing is drawn.
bool key_geometry(const State& s, const Geometry& g, bool wide, PipelineKey& k);
// D67: rewrites the blend / logic-op fields when logic op is enabled and the device lacks the feature.
void key_logic_emulation(const State& s, PipelineKey& k);

// Block writers.
void write_push(const State& s, PushBlock& p);
void write_xform(const State& s, const float rot[4], XformBlock& x);
void write_env(const State& s, EnvBlock& e);

// Test hooks: pretend the device lacks the feature (D67 / D68 paths).
extern bool force_no_logic_op;
extern bool force_no_wide_lines;

}  // namespace orionvk::gl
