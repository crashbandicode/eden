// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The guest unmaps GPU memory from an HLE service thread ("nvservices"), while the GPU thread
// records commands. The texture cache is locked there, the command recorder is not: it belongs to
// the GPU thread alone. An unmap that records crashed Eden after hours of play, when the GPU thread
// had just handed its command chunk to the Vulkan worker.

#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_vulkan/vk_deferred_clear.h"
#include "video_core/texture_cache/texture_cache.h"

namespace {

using VideoCommon::ImageId;
using VideoCommon::ImageViewId;

/// Stands for the backend's runtime; counts what is asked of the command recorder by other threads
struct FakeRuntime {
    void Record() {
        if (std::this_thread::get_id() != gpu_thread) {
            ++foreign_records;
        }
    }

    // Upstream's texture cache calls this from RemoveFramebuffers. It must not come back there.
    void FlushDeferredClear() {
        Record();
    }

    void FreeDeferredStagingBuffer(auto&) {}

    std::thread::id gpu_thread = std::this_thread::get_id();
    int foreign_records = 0;
};

struct FakeBuffer {
    size_t offset{};
    std::span<u8> mapped_span;
};

struct FakeImage : VideoCommon::ImageBase {
    using ImageBase::ImageBase;
};

struct FakeImageView : VideoCommon::ImageViewBase {
    FakeImageView(FakeRuntime&, const VideoCommon::NullImageViewParams& params)
        : ImageViewBase{params} {}
    FakeImageView(FakeRuntime&, const VideoCommon::ImageViewInfo& view, ImageId image_id,
                  FakeImage& image)
        : ImageViewBase{view, image.info, image_id, image.gpu_addr} {}
};

struct FakeSampler {
    FakeSampler(FakeRuntime&, const Tegra::Texture::TSCEntry&) {}
};

struct FakeFramebuffer {};

struct FakeParams {
    static constexpr bool ENABLE_VALIDATION = true;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = false;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;
    static constexpr bool HAS_MSAA_DOWNLOADS = false;

    using Runtime = FakeRuntime;
    using Image = FakeImage;
    using ImageAlloc = VideoCommon::ImageAllocBase;
    using ImageView = FakeImageView;
    using Sampler = FakeSampler;
    using Framebuffer = FakeFramebuffer;
    using AsyncBuffer = FakeBuffer;
    using BufferType = u64;
};

using FakeTextureCache = VideoCommon::TextureCache<FakeParams>;

} // namespace

namespace VideoCommon {
struct TextureCacheTestAccess {
    /// A 64x64 render target with its view and framebuffer, registered as the cache does it
    static void AddRenderTarget(FakeTextureCache& cache, FakeRuntime& runtime, GPUVAddr gpu_addr,
                                DAddr cpu_addr) {
        ImageInfo info;
        info.format = PixelFormat::A8B8G8R8_UNORM;
        info.type = ImageType::e2D;
        info.size = {64, 64, 1};
        const ImageId image_id = cache.slot_images.insert(info, gpu_addr, cpu_addr);
        const ImageAllocId alloc_id = cache.slot_image_allocs.insert();
        cache.slot_image_allocs[alloc_id].images.push_back(image_id);
        cache.image_allocs_table.emplace(gpu_addr, alloc_id);
        cache.RegisterImage(image_id);

        const ImageViewInfo view{ImageViewType::e2D, info.format};
        const ImageViewId view_id =
            cache.slot_image_views.insert(runtime, view, image_id, cache.slot_images[image_id]);
        cache.slot_images[image_id].InsertView(view, view_id);

        RenderTargets key;
        key.color_buffer_ids[0] = view_id;
        key.size = {64, 64};
        cache.framebuffers.emplace(key, cache.slot_framebuffers.insert());
    }

    static size_t Images(const FakeTextureCache& cache) {
        return cache.image_allocs_table.size();
    }

    static size_t Framebuffers(const FakeTextureCache& cache) {
        return cache.framebuffers.size();
    }
};
} // namespace VideoCommon

namespace {

struct Fixture {
    Core::System system;
    Core::DeviceMemory device_memory;
    Tegra::MaxwellDeviceMemoryManager device_manager{device_memory.buffer.BackingBasePointer()};
    Tegra::MemoryManager memory{system, device_manager, 32, 1ULL << 32, 16, 16};
    std::unique_ptr<Tegra::Control::ChannelState> channel =
        std::make_unique<Tegra::Control::ChannelState>(0);
    FakeRuntime runtime;
    FakeTextureCache cache{runtime, device_manager};

    Fixture() {
        channel->memory_manager = &memory;
        channel->Init(system, 0);
        cache.CreateChannel(*channel);
        cache.BindToChannel(channel->bind_id);
    }
};

using Access = VideoCommon::TextureCacheTestAccess;
constexpr GPUVAddr GPU_ADDR = 0x1000000;
constexpr DAddr CPU_ADDR = 0x2000000;
constexpr size_t UNMAP_SIZE = 0x10000;

} // namespace

TEST_CASE("Unmapping a render target from a service thread records no commands",
          "[video_core][texture-cache-unmap]") {
    const auto fixture = std::make_unique<Fixture>();
    auto& cache = fixture->cache;
    Access::AddRenderTarget(cache, fixture->runtime, GPU_ADDR, CPU_ADDR);
    REQUIRE(Access::Images(cache) == 1);
    REQUIRE(Access::Framebuffers(cache) == 1);

    std::jthread{[&] {
        std::scoped_lock lock{cache.mutex};
        cache.UnmapMemory(CPU_ADDR, UNMAP_SIZE);
    }}.join();

    CHECK(Access::Images(cache) == 0);
    CHECK(Access::Framebuffers(cache) == 0);
    CHECK(fixture->runtime.foreign_records == 0);
}

TEST_CASE("A deferred clear keeps its target without the framebuffer", "[video_core][texture-cache-unmap]") {
    const auto removed = reinterpret_cast<VkFramebuffer>(0x10);
    const auto next = reinterpret_cast<VkFramebuffer>(0x20);
    Vulkan::DeferredClear clear;
    CHECK_FALSE(clear.IsPending());
    CHECK_FALSE(clear.IsPendingFor(VK_NULL_HANDLE));

    // Color slots 0 and 2 and a depth buffer: attachments 0, 1 and 2
    clear.target = {.framebuffer = removed, .color_slots = 0b101, .has_depth_stencil = true};
    clear.color_values[0].color.uint32[0] = 7;
    clear.color_values[2].color.uint32[0] = 9;
    clear.depth_stencil_value.depthStencil.stencil = 11;

    // A framebuffer made in the slot of the removed one is another target
    CHECK(clear.IsPendingFor(removed));
    CHECK_FALSE(clear.IsPendingFor(next));
    const auto [values, count] = clear.ClearValues();
    REQUIRE(count == 3);
    CHECK(values[0].color.uint32[0] == 7);
    CHECK(values[1].color.uint32[0] == 9);
    CHECK(values[2].depthStencil.stencil == 11);
}

TEST_CASE("A deferred clear survives a new resolve shadow of its image",
          "[video_core][texture-cache-unmap]") {
    // On tiled GPUs a pass resolves a multisampled image into a single-sampled shadow, which copies
    // then read. A framebuffer with another size, format or layer count replaces the shadow.
    struct Shadow {
        std::optional<VkImage> image;
        bool up_to_date = false;
    };
    const auto image = reinterpret_cast<VkImage>(0x10);
    const auto old_shadow = reinterpret_cast<VkImage>(0x20);
    const auto new_shadow = reinterpret_cast<VkImage>(0x30);
    const auto discarding = reinterpret_cast<VkRenderPass>(0x40);
    const auto storing = reinterpret_cast<VkRenderPass>(0x50);
    const auto target = [&](VkImage shadow) {
        Vulkan::RenderPassTarget result;
        result.num_resolves = 1;
        result.resolves[0] = {image, shadow};
        return result;
    };
    std::unordered_map<VkImage, Shadow> shadows;
    shadows[image].image = old_shadow;
    Vulkan::DeferredClear clear;
    clear.target = target(old_shadow);
    clear.renderpass = discarding;
    clear.storing_renderpass = storing;

    SECTION("The shadow is still in use and carries the clear") {
        CHECK(clear.SelectRenderPass(shadows) == discarding);
        clear.target.MarkShadows(shadows);
        CHECK(shadows[image].up_to_date);
    }
    SECTION("A new framebuffer replaced the shadow while the clear waited") {
        shadows[image].image = new_shadow;
        // Only the multisampled image itself can still carry the clear
        CHECK(clear.SelectRenderPass(shadows) == storing);
        clear.target.MarkShadows(shadows);
        CHECK_FALSE(shadows[image].up_to_date);
        // The pass of the new framebuffer fills the new shadow
        target(new_shadow).MarkShadows(shadows);
        CHECK(shadows[image].up_to_date);
    }
    SECTION("A pass that writes a replaced shadow makes the new one stale") {
        shadows[image] = {new_shadow, true};
        clear.target.MarkShadows(shadows);
        CHECK_FALSE(shadows[image].up_to_date);
    }
}
