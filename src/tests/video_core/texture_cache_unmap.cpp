// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The guest unmaps GPU memory from an HLE service thread ("nvservices"), while the GPU thread
// records commands. The texture cache is locked there, the command recorder is not: it belongs to
// the GPU thread alone. An unmap that records crashed Eden after hours of play, when the GPU thread
// had just handed its command chunk to the Vulkan worker.

#include <memory>
#include <span>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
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
constexpr size_t SIZE = 0x10000;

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
        cache.UnmapMemory(CPU_ADDR, SIZE);
    }}.join();

    CHECK(Access::Images(cache) == 0);
    CHECK(Access::Framebuffers(cache) == 0);
    CHECK(fixture->runtime.foreign_records == 0);
}
