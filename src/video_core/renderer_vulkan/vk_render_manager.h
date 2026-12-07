// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <mutex>

#include "common/math_util.h"
#include "video_core/rasterizer_cache/pixel_format.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace VideoCore {
enum class PixelFormat : u32;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Framebuffer;
class Surface;

struct RenderPass {
    vk::Framebuffer framebuffer;
    vk::RenderPass render_pass;
    vk::Rect2D render_area;
    std::array<vk::ClearValue, 2> clear_values{};
    u32 clear_count{};

    bool IsSameActivePass(const RenderPass& other) const noexcept {
        return render_pass && !other.clear_count && framebuffer == other.framebuffer &&
               render_area == other.render_area;
    }
};

class RenderManager {
    static constexpr u32 NumColorFormats = static_cast<u32>(VideoCore::PixelFormat::NumColorFormat);
    static constexpr u32 NumDepthFormats = static_cast<u32>(VideoCore::PixelFormat::NumDepthFormat);

public:
    explicit RenderManager(const Instance& instance, Scheduler& scheduler);
    ~RenderManager();

    /// Begins a new renderpass with the provided framebuffer as render target.
    void BeginRendering(const Framebuffer* framebuffer, Common::Rectangle<u32> draw_rect,
                        Surface* color = nullptr, Surface* depth = nullptr);

    /// Begins a new renderpass with the provided render state.
    void BeginRendering(const RenderPass& new_pass);

    /// Exits from any currently active renderpass instance
    void EndRendering();

    [[nodiscard]] bool HasActivePassWithDepth(PAddr color_addr, PAddr depth_addr,
                                              VideoCore::PixelFormat color_format,
                                              VideoCore::PixelFormat depth_format) const noexcept {
        return pass.render_pass && !shadow_rendering && active_color_addr == color_addr &&
               active_depth_addr == depth_addr && active_color_format == color_format &&
               active_depth_format == depth_format &&
               active_depth_format != VideoCore::PixelFormat::Invalid;
    }

    [[nodiscard]] bool IsActiveDepthImage(vk::Image image) const noexcept {
        return pass.render_pass && images[1] && images[1] == image;
    }

    /// Returns the renderpass associated with the color-depth format pair
    vk::RenderPass GetRenderpass(VideoCore::PixelFormat color, VideoCore::PixelFormat depth,
                                 bool color_clear, bool depth_clear);

    vk::RenderPass GetRenderpass(VideoCore::PixelFormat color, VideoCore::PixelFormat depth,
                                 bool is_clear) {
        return GetRenderpass(color, depth, is_clear, is_clear);
    }

private:
    /// Creates a renderpass configured appropriately and stores it in cached_renderpasses
    vk::UniqueRenderPass CreateRenderPass(vk::Format color, vk::Format depth,
                                          vk::AttachmentLoadOp color_load_op,
                                          vk::AttachmentLoadOp depth_load_op) const;

private:
    const Instance& instance;
    Scheduler& scheduler;
    vk::UniqueRenderPass cached_renderpasses[NumColorFormats + 1][NumDepthFormats + 1][4];
    std::mutex cache_mutex;
    std::array<vk::Image, 2> images;
    std::array<vk::ImageAspectFlags, 2> aspects;
    bool shadow_rendering{};
    PAddr active_color_addr{};
    PAddr active_depth_addr{};
    VideoCore::PixelFormat active_color_format{VideoCore::PixelFormat::Invalid};
    VideoCore::PixelFormat active_depth_format{VideoCore::PixelFormat::Invalid};
    RenderPass pass{};
    u32 num_draws{};
};

} // namespace Vulkan
