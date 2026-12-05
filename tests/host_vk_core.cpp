// Host test of the portable Vulkan core (D27): runs on Mesa lavapipe with the Khronos validation
// layer when installed. Covers: dispatch loading, instance/device/VMA, depth target, frame ring
// (2 in flight, fence reuse), arena bump + growth + content, clear + image readback, pre-rotation math.
// Exit code 0 = pass. The Android swapchain is compiled only in the Android build.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "vk/core.hpp"
#include "vk/frame.hpp"
#include "vk/prerotate.hpp"

using namespace orionvk::vk;

namespace {

int g_fail = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            ++g_fail;                                                     \
        }                                                                 \
    } while (0)

struct HostBuffer {
    VkBuffer buf;
    VmaAllocation mem;
    std::uint8_t* ptr;
};

HostBuffer make_readback(VkDeviceSize size) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocationInfo info{};
    HostBuffer b{};
    CHECK(vmaCreateBuffer(core.vma, &bi, &ai, &b.buf, &b.mem, &info) == VK_SUCCESS);
    b.ptr = static_cast<std::uint8_t*>(info.pMappedData);
    return b;
}

std::uint8_t pattern(std::uint64_t serial, std::uint32_t block, std::uint32_t i) {
    return static_cast<std::uint8_t>(serial * 31u + block * 7u + i);
}

// Pre-rotation: the rect mapping must equal the clip-space mapping applied to the rect's corners.
void test_prerotate() {
    const VkSurfaceTransformFlagBitsKHR ts[] = {
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
        VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR};
    const VkExtent2D logical{1920, 1080};
    const Rect rects[] = {{0, 0, 1920, 1080}, {100, 50, 300, 200}, {1700, 900, 220, 180}, {0, 1000, 1, 80}};
    for (auto t : ts) {
        const Rotation r = rotation_of(t);
        const VkExtent2D phys = swaps_axes(r) ? VkExtent2D{logical.height, logical.width} : logical;
        const ClipRotation m = clip_rotation(r);
        for (const Rect& l : rects) {
            float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
            for (int c = 0; c < 4; ++c) {
                const float px = static_cast<float>(l.x + ((c & 1) ? static_cast<std::int32_t>(l.w) : 0));
                const float py = static_cast<float>(l.y + ((c & 2) ? static_cast<std::int32_t>(l.h) : 0));
                const float nx = px / logical.width * 2.f - 1.f, ny = py / logical.height * 2.f - 1.f;
                const float qx = m.m[0] * nx + m.m[1] * ny, qy = m.m[2] * nx + m.m[3] * ny;
                const float ux = (qx + 1.f) * 0.5f * phys.width, uy = (qy + 1.f) * 0.5f * phys.height;
                minx = ux < minx ? ux : minx; maxx = ux > maxx ? ux : maxx;
                miny = uy < miny ? uy : miny; maxy = uy > maxy ? uy : maxy;
            }
            const Rect p = to_physical(r, l, phys);
            auto near = [](float a, std::int64_t b) { return a - static_cast<float>(b) < 0.01f && b - a < 0.01f; };
            CHECK(near(minx, p.x) && near(miny, p.y) && near(maxx, std::int64_t{p.x} + p.w) &&
                  near(maxy, std::int64_t{p.y} + p.h));
        }
    }
}

}  // namespace

int main() {
    test_prerotate();

    if (!core_init()) {
        std::printf("FAIL core_init\n");
        return 1;
    }
    std::printf("device: %s, depth format %d, lazy %d\n", core.props.deviceName, core.depth_format,
                core.lazy_memory);
    CHECK(core.props.apiVersion >= VK_API_VERSION_1_1);
    CHECK(core.depth_format == VK_FORMAT_X8_D24_UNORM_PACK32 || core.depth_format == VK_FORMAT_D32_SFLOAT);

    {  // depth target (D23/D28) at a phone-like size
        DepthTarget d;
        CHECK(create_depth_target({2400, 1080}, d));
        CHECK(d.view != VK_NULL_HANDLE);
        destroy_depth_target(d);
    }

    FrameRing ring;
    CHECK(ring.init());

    // Offscreen color image for the clear + readback path (what glReadPixels will use).
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {64, 64, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VmaAllocationCreateInfo iai{};
    iai.usage = VMA_MEMORY_USAGE_AUTO;
    VkImage img;
    VmaAllocation img_mem;
    CHECK(vmaCreateImage(core.vma, &ii, &iai, &img, &img_mem, nullptr) == VK_SUCCESS);

    constexpr std::uint32_t kBlocks = 3;
    constexpr VkDeviceSize kSizes[kBlocks] = {1000, 65536, 5u << 20};  // 5 MiB: 4 MiB arena overflows
    constexpr VkDeviceSize kAligns[kBlocks] = {4, 256, 64};
    constexpr VkDeviceSize kBlockBytes = 1000 + 65536 + (5u << 20);
    constexpr VkDeviceSize kImgBytes = 64 * 64 * 4;
    HostBuffer rb[kFramesInFlight];
    for (auto& b : rb) b = make_readback(kBlockBytes + kImgBytes);
    std::uint64_t pending[kFramesInFlight] = {};  // serial whose results sit in rb[slot]

    auto verify = [&](std::uint32_t slot) {
        const std::uint64_t s = pending[slot];
        if (!s) return;
        vmaInvalidateAllocation(core.vma, rb[slot].mem, 0, VK_WHOLE_SIZE);
        VkDeviceSize off = 0;
        bool ok = true;
        const std::uint32_t nblk = (s % 3 == 0) ? kBlocks : kBlocks - 1;  // big block only every 3rd frame
        for (std::uint32_t b = 0; b < nblk; ++b) {
            for (VkDeviceSize i = 0; i < kSizes[b]; i += 997)
                ok &= rb[slot].ptr[off + i] == pattern(s, b, static_cast<std::uint32_t>(i));
            off += kSizes[b];
        }
        CHECK(ok);
        const std::uint8_t* px = rb[slot].ptr + kBlockBytes;
        const std::uint8_t want[4] = {static_cast<std::uint8_t>(s * 10 % 256), 128, 64, 255};
        bool img_ok = true;
        for (int i = 0; i < 64 * 64; ++i)
            for (int c = 0; c < 4; ++c) {
                const int d = px[i * 4 + c] - want[c];
                img_ok &= d >= -1 && d <= 1;
            }
        CHECK(img_ok);
        pending[slot] = 0;
    };

    constexpr int kFrames = 12;
    for (int n = 0; n < kFrames; ++n) {
        const std::uint32_t slot = static_cast<std::uint32_t>(n) % kFramesInFlight;
        Frame& f = ring.begin();  // waits for the frame submitted kFramesInFlight ago
        verify(slot);             // its readback is complete now
        const std::uint64_t s = f.serial;
        VkDeviceSize dst = 0;
        const std::uint32_t nblk = (s % 3 == 0) ? kBlocks : kBlocks - 1;
        for (std::uint32_t b = 0; b < nblk; ++b) {
            ArenaAlloc a = f.arena.alloc(kSizes[b], kAligns[b]);
            CHECK(a.offset % kAligns[b] == 0);
            auto* p = static_cast<std::uint8_t*>(a.ptr);
            for (VkDeviceSize i = 0; i < kSizes[b]; ++i) p[i] = pattern(s, b, static_cast<std::uint32_t>(i));
            const VkBufferCopy c{a.offset, dst, kSizes[b]};
            vkd.vkCmdCopyBuffer(f.cmd, a.buffer, rb[slot].buf, 1, &c);
            dst += kSizes[b];
        }
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkd.vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &b);
        VkClearColorValue cc{};
        cc.float32[0] = static_cast<float>(s * 10 % 256) / 255.f;
        cc.float32[1] = 128.f / 255.f;
        cc.float32[2] = 64.f / 255.f;
        cc.float32[3] = 1.f;
        vkd.vkCmdClearColorImage(f.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &b.subresourceRange);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkd.vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy ic{};
        ic.bufferOffset = kBlockBytes;
        ic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ic.imageExtent = {64, 64, 1};
        vkd.vkCmdCopyImageToBuffer(f.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[slot].buf, 1, &ic);
        VkMemoryBarrier hb{};
        hb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkd.vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0,
                                 nullptr, 0, nullptr);
        CHECK(ring.submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE) == VK_SUCCESS);
        pending[slot] = s;
        if (s == 3) CHECK(f.arena.capacity() == (8u << 20) && f.arena.retired_count() == 1);
    }
    for (std::uint32_t k = 0; k < kFramesInFlight; ++k) {  // drain: begin() waits each slot's fence
        const std::uint32_t slot = static_cast<std::uint32_t>(kFrames + k) % kFramesInFlight;
        ring.begin();
        verify(slot);
        CHECK(ring.submit(VK_NULL_HANDLE, 0, VK_NULL_HANDLE) == VK_SUCCESS);
    }
    CHECK(ring.serial() == kFrames + kFramesInFlight);

    vkd.vkDeviceWaitIdle(core.device);
    for (auto& b : rb) vmaDestroyBuffer(core.vma, b.buf, b.mem);
    vmaDestroyImage(core.vma, img, img_mem);
    ring.destroy();
    core_shutdown();
#if ORIONVK_VK_DEBUG
    std::printf("validation errors: %u\n", core.validation_errors);
    CHECK(core.validation_errors == 0);
#endif
    std::printf("%s (%d failures)\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
