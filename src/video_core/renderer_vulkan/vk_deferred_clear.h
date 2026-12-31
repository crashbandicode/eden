// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <utility>

#include "video_core/vulkan_common/vulkan_wrapper.h"

import common.types;

namespace Vulkan {

class TextureCacheRuntime;

/// The single-sampled copy (resolve shadow) of a multisampled image that a render pass writes
struct ResolveTarget {
    VkImage msaa_image{};
    VkImage shadow{};
};

/// What a render pass needs from its framebuffer, by value
struct RenderPassTarget {
    VkFramebuffer framebuffer{};
    VkExtent2D render_area{};
    u32 color_slots = 0; ///< Bit per render target slot that has an attachment
    bool has_depth_stencil = false;
    u32 num_images = 0;
    std::array<VkImage, 9> images{};
    std::array<VkImageSubresourceRange, 9> image_ranges{};
    TextureCacheRuntime* runtime = nullptr;
    u32 num_resolves = 0;
    std::array<ResolveTarget, 9> resolves{};

    /// Whether each shadow that this pass writes is still the one in use for its image
    template <typename Shadows>
    [[nodiscard]] bool WritesCurrentShadows(const Shadows& shadows) const {
        for (u32 index = 0; index < num_resolves; ++index) {
            const auto it = shadows.find(resolves[index].msaa_image);
            if (it == shadows.end() || *it->second.image != resolves[index].shadow) {
                return false;
            }
        }
        return true;
    }

    /// Records in the shadows, by multisampled image, what they hold once this pass ends. A shadow
    /// that replaced the one this pass writes does not hold the new contents of the image.
    template <typename Shadows>
    void MarkShadows(Shadows& shadows) const {
        for (u32 index = 0; index < num_resolves; ++index) {
            const auto it = shadows.find(resolves[index].msaa_image);
            if (it != shadows.end()) {
                it->second.up_to_date = *it->second.image == resolves[index].shadow;
            }
        }
    }
};

/// A full clear that waits to become the load operation of the next render pass.
///
/// It holds no pointer to the Framebuffer: the guest can unmap the render target from a service
/// thread while the clear waits, which moves the Framebuffer out of its slot, and a new one can
/// take the same address. The Vulkan objects themselves stay alive in the texture cache's
/// destruction rings for several frames, and every submission realizes the clear before that.
struct DeferredClear {
    [[nodiscard]] bool IsPending() const noexcept {
        return target.framebuffer != VK_NULL_HANDLE;
    }

    [[nodiscard]] bool IsPendingFor(VkFramebuffer framebuffer) const noexcept {
        return IsPending() && target.framebuffer == framebuffer;
    }

    /// Clear values in attachment order: the used color slots, then depth/stencil
    [[nodiscard]] std::pair<std::array<VkClearValue, 9>, u32> ClearValues() const noexcept {
        std::array<VkClearValue, 9> values{};
        u32 count = 0;
        for (u32 slot = 0; slot < color_values.size(); ++slot) {
            if ((target.color_slots >> slot) & 1) {
                values[count++] = color_values[slot];
            }
        }
        if (target.has_depth_stencil) {
            values[count++] = depth_stencil_value;
        }
        return {values, count};
    }

    /// The render pass that realizes the clear. It can leave the clear in the resolve shadows alone,
    /// unless a new framebuffer replaced one of them while the clear waited.
    template <typename Shadows>
    [[nodiscard]] VkRenderPass SelectRenderPass(const Shadows& shadows) const {
        return target.WritesCurrentShadows(shadows) ? renderpass : storing_renderpass;
    }

    RenderPassTarget target{};
    VkRenderPass renderpass{}; ///< The variant that clears what was deferred so far
    VkRenderPass storing_renderpass{}; ///< The same, but it always stores the multisampled images
    u32 color_clear_mask = 0;
    std::array<VkClearValue, 8> color_values{};
    bool depth_stencil = false;
    VkClearValue depth_stencil_value{};
};

} // namespace Vulkan
