// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "common/assert.h"
#include "video_core/rasterizer_cache/pixel_format.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

namespace Vulkan {

constexpr u32 MinDrawsToFlush = 20;

using VideoCore::PixelFormat;
using VideoCore::SurfaceType;

RenderManager::RenderManager(const Instance& instance, Scheduler& scheduler)
    : instance{instance}, scheduler{scheduler} {}

RenderManager::~RenderManager() = default;

void RenderManager::BeginRendering(const Framebuffer* framebuffer, Common::Rectangle<u32> draw_rect,
                                   Surface* color, Surface* depth) {
    const vk::Rect2D render_area = {
        .offset{
            .x = static_cast<s32>(draw_rect.left),
            .y = static_cast<s32>(draw_rect.bottom),
        },
        .extent{
            .width = draw_rect.GetWidth(),
            .height = draw_rect.GetHeight(),
        },
    };

    const PixelFormat color_format = framebuffer->Format(SurfaceType::Color);
    const PixelFormat depth_format = framebuffer->Format(SurfaceType::Depth);

    bool color_clear = false;
    bool depth_clear = false;
    VideoCore::ClearValue color_clear_value{};
    VideoCore::ClearValue depth_clear_value{};

    if (framebuffer->shadow_rendering) {
        if (color) {
            color->FlushPendingClear();
        }
        if (depth) {
            depth->FlushPendingClear();
        }
    } else {
        const bool full_fb_draw = draw_rect.left == 0 && draw_rect.bottom == 0 &&
                                  draw_rect.right == framebuffer->Width() &&
                                  draw_rect.top == framebuffer->Height();
        if (color && color->HasPendingClear()) {
            if (full_fb_draw && framebuffer->color_level == 0 &&
                color_format != PixelFormat::Invalid && draw_rect == color->GetScaledRect()) {
                color_clear_value = color->ConsumePendingClear().value;
                color_clear = true;
            } else {
                color->FlushPendingClear();
            }
        }
        if (depth && depth->HasPendingClear()) {
            if (full_fb_draw && framebuffer->depth_level == 0 &&
                depth_format != PixelFormat::Invalid && draw_rect == depth->GetScaledRect()) {
                depth_clear_value = depth->ConsumePendingClear().value;
                depth_clear = true;
            } else {
                depth->FlushPendingClear();
            }
        }
    }

    RenderPass new_pass = {
        .framebuffer = framebuffer->Handle(),
        .render_pass = (color_clear || depth_clear)
                           ? GetRenderpass(color_format, depth_format, color_clear, depth_clear)
                           : framebuffer->RenderPass(),
        .render_area = render_area,
    };

    if (color_clear || depth_clear) {
        u32 idx = 0;
        if (color_format != PixelFormat::Invalid) {
            if (color_clear) {
                new_pass.clear_values[idx].color = vk::ClearColorValue{
                    .float32 = std::array{color_clear_value.color[0], color_clear_value.color[1],
                                          color_clear_value.color[2], color_clear_value.color[3]},
                };
            }
            idx++;
        }
        if (depth_format != PixelFormat::Invalid) {
            if (depth_clear) {
                new_pass.clear_values[idx].depthStencil = vk::ClearDepthStencilValue{
                    .depth = depth_clear_value.depth,
                    .stencil = depth_clear_value.stencil,
                };
            }
            idx++;
        }
        new_pass.clear_count = idx;
    }

    if (pass.IsSameActivePass(new_pass)) [[likely]] {
        num_draws++;
        return;
    }

    EndRendering();
    images = framebuffer->Images();
    aspects = framebuffer->Aspects();
    shadow_rendering = framebuffer->shadow_rendering;
    active_color_addr = color ? color->addr : 0;
    active_depth_addr = depth ? depth->addr : 0;
    active_color_format = color_format;
    active_depth_format = depth_format;
    BeginRendering(new_pass);
}

void RenderManager::BeginRendering(const RenderPass& new_pass) {
    if (pass.IsSameActivePass(new_pass)) [[likely]] {
        num_draws++;
        return;
    }

    EndRendering();
    scheduler.Record([info = new_pass](vk::CommandBuffer cmdbuf) {
        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = info.render_pass,
            .framebuffer = info.framebuffer,
            .renderArea = info.render_area,
            .clearValueCount = info.clear_count,
            .pClearValues = info.clear_count ? info.clear_values.data() : nullptr,
        };
        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
    });

    pass = new_pass;
}

void RenderManager::EndRendering() {
    if (!pass.render_pass) {
        return;
    }

    scheduler.Record([images = images, aspects = aspects,
                      shadow_rendering = shadow_rendering](vk::CommandBuffer cmdbuf) {
        u32 num_barriers = 0;
        vk::PipelineStageFlags pipeline_flags{};
        vk::AccessFlags src_access_flags{};
        std::array<vk::ImageMemoryBarrier, 2> barriers;
        for (u32 i = 0; i < images.size(); i++) {
            if (!images[i]) {
                continue;
            }
            const bool is_color = static_cast<bool>(aspects[i] & vk::ImageAspectFlagBits::eColor);
            if (is_color) {
                pipeline_flags |= shadow_rendering
                                      ? vk::PipelineStageFlagBits::eFragmentShader
                                      : vk::PipelineStageFlagBits::eColorAttachmentOutput;
                src_access_flags = shadow_rendering ? vk::AccessFlagBits::eShaderWrite
                                                    : vk::AccessFlagBits::eColorAttachmentWrite;
            } else {
                pipeline_flags |= vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                  vk::PipelineStageFlagBits::eLateFragmentTests;
                src_access_flags = vk::AccessFlagBits::eDepthStencilAttachmentWrite;
            }
            barriers[num_barriers++] = vk::ImageMemoryBarrier{
                .srcAccessMask = src_access_flags,
                .dstAccessMask =
                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = images[i],
                .subresourceRange{
                    .aspectMask = aspects[i],
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
        }
        cmdbuf.endRenderPass();
        if (num_barriers == 0) {
            return;
        }
        cmdbuf.pipelineBarrier(pipeline_flags,
                               vk::PipelineStageFlagBits::eFragmentShader |
                                   vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr,
                               num_barriers, barriers.data());
    });

    // Reset state.
    pass.render_pass = VK_NULL_HANDLE;
    images = {};
    aspects = {};
    shadow_rendering = false;
    active_color_addr = 0;
    active_depth_addr = 0;
    active_color_format = PixelFormat::Invalid;
    active_depth_format = PixelFormat::Invalid;

    // The Mali guide recommends flushing at the end of each major renderpass
    // Testing has shown this has a significant effect on rendering performance
    if (num_draws > MinDrawsToFlush && instance.ShouldFlush()) {
        scheduler.Flush();
        num_draws = 0;
    }
}

vk::RenderPass RenderManager::GetRenderpass(VideoCore::PixelFormat color,
                                            VideoCore::PixelFormat depth, bool color_clear,
                                            bool depth_clear) {
    std::scoped_lock lock{cache_mutex};

    const u32 color_index =
        color == VideoCore::PixelFormat::Invalid ? NumColorFormats : static_cast<u32>(color);
    const u32 depth_index =
        depth == VideoCore::PixelFormat::Invalid
            ? NumDepthFormats
            : (static_cast<u32>(depth - VideoCore::PixelFormat::NumColorFormat));

    ASSERT_MSG(color_index <= NumColorFormats && depth_index <= NumDepthFormats,
               "Invalid color index {} and/or depth_index {}", color_index, depth_index);

    const u32 clear_index = (color_clear ? 1u : 0u) | (depth_clear ? 2u : 0u);
    vk::UniqueRenderPass& renderpass = cached_renderpasses[color_index][depth_index][clear_index];
    if (!renderpass) {
        const vk::Format color_format = instance.GetTraits(color).native;
        const vk::Format depth_format = instance.GetTraits(depth).native;
        const vk::AttachmentLoadOp color_load_op =
            color_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
        const vk::AttachmentLoadOp depth_load_op =
            depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad;
        renderpass = CreateRenderPass(color_format, depth_format, color_load_op, depth_load_op);
    }

    return *renderpass;
}

vk::UniqueRenderPass RenderManager::CreateRenderPass(vk::Format color, vk::Format depth,
                                                     vk::AttachmentLoadOp color_load_op,
                                                     vk::AttachmentLoadOp depth_load_op) const {
    u32 attachment_count = 0;
    std::array<vk::AttachmentDescription, 2> attachments;

    bool use_color = false;
    vk::AttachmentReference color_attachment_ref{};
    bool use_depth = false;
    vk::AttachmentReference depth_attachment_ref{};

    if (color != vk::Format::eUndefined) {
        attachments[attachment_count] = vk::AttachmentDescription{
            .format = color,
            .loadOp = color_load_op,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
            .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
            .initialLayout = vk::ImageLayout::eGeneral,
            .finalLayout = vk::ImageLayout::eGeneral,
        };

        color_attachment_ref = vk::AttachmentReference{
            .attachment = attachment_count++,
            .layout = vk::ImageLayout::eGeneral,
        };

        use_color = true;
    }

    if (depth != vk::Format::eUndefined) {
        attachments[attachment_count] = vk::AttachmentDescription{
            .format = depth,
            .loadOp = depth_load_op,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .stencilLoadOp = depth_load_op,
            .stencilStoreOp = vk::AttachmentStoreOp::eStore,
            .initialLayout = vk::ImageLayout::eGeneral,
            .finalLayout = vk::ImageLayout::eGeneral,
        };

        depth_attachment_ref = vk::AttachmentReference{
            .attachment = attachment_count++,
            .layout = vk::ImageLayout::eGeneral,
        };

        use_depth = true;
    }

    const vk::SubpassDescription subpass = {
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .inputAttachmentCount = 0,
        .pInputAttachments = nullptr,
        .colorAttachmentCount = use_color ? 1u : 0u,
        .pColorAttachments = &color_attachment_ref,
        .pResolveAttachments = 0,
        .pDepthStencilAttachment = use_depth ? &depth_attachment_ref : nullptr,
    };

    const vk::RenderPassCreateInfo renderpass_info = {
        .attachmentCount = attachment_count,
        .pAttachments = attachments.data(),
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 0,
        .pDependencies = nullptr,
    };

    return instance.GetDevice().createRenderPassUnique(renderpass_info);
}

} // namespace Vulkan
