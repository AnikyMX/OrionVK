#pragma once
// Pre-rotation (D20). preTransform = currentTransform, so the presentation engine applies the
// rotation it advertises to our image before display, and no compositor pass is needed. We render
// the logical (what-the-game-sees) frame already rotated into the physical swapchain image.
//
// Convention used here (to be confirmed on a device in S9): ROTATE_90 means the presentation engine
// turns the image 90 degrees clockwise for display. Logical size (Lw, Lh) <-> physical image size
// (W, H) = (Lh, Lw) for 90/270, (Lw, Lh) otherwise. Coordinates: x right, y down, origin top-left
// (Vulkan framebuffer convention; GL's bottom-left origin is handled by the GL layer).
//
//   transform   clip (x, y) -> (x', y')   rect (x, y, w, h) -> physical rect
//   IDENTITY    ( x,  y)                  (x,          y,          w, h)
//   ROTATE_90   ( y, -x)                  (y,          H - x - w,  h, w)
//   ROTATE_180  (-x, -y)                  (W - x - w,  H - y - h,  w, h)
//   ROTATE_270  (-y,  x)                  (W - y - h,  x,          h, w)
#include <cstdint>

#include <vulkan/vulkan.h>

namespace orionvk::vk {

enum class Rotation : std::uint8_t { R0, R90, R180, R270 };

constexpr Rotation rotation_of(VkSurfaceTransformFlagBitsKHR t) {
    switch (t) {
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: return Rotation::R90;
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: return Rotation::R180;
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: return Rotation::R270;
        default: return Rotation::R0;
    }
}

constexpr bool swaps_axes(Rotation r) { return r == Rotation::R90 || r == Rotation::R270; }

// Row-major 2x2 applied to clip-space (x, y): x' = m[0]*x + m[1]*y, y' = m[2]*x + m[3]*y.
struct ClipRotation {
    float m[4];
};

constexpr ClipRotation clip_rotation(Rotation r) {
    switch (r) {
        case Rotation::R90: return {{0.f, 1.f, -1.f, 0.f}};
        case Rotation::R180: return {{-1.f, 0.f, 0.f, -1.f}};
        case Rotation::R270: return {{0.f, -1.f, 1.f, 0.f}};
        default: return {{1.f, 0.f, 0.f, 1.f}};
    }
}

struct Rect {
    std::int32_t x, y;
    std::uint32_t w, h;
};

// Logical rect -> physical rect; phys = physical image extent (W, H).
constexpr Rect to_physical(Rotation r, Rect l, VkExtent2D phys) {
    const auto W = static_cast<std::int32_t>(phys.width), H = static_cast<std::int32_t>(phys.height);
    const auto w = static_cast<std::int32_t>(l.w), h = static_cast<std::int32_t>(l.h);
    switch (r) {
        case Rotation::R90: return {l.y, H - l.x - w, l.h, l.w};
        case Rotation::R180: return {W - l.x - w, H - l.y - h, l.w, l.h};
        case Rotation::R270: return {W - l.y - h, l.x, l.h, l.w};
        default: return l;
    }
}

}  // namespace orionvk::vk
