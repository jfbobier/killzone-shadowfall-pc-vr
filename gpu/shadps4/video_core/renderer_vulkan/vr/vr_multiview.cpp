// SPDX-License-Identifier: GPL-2.0-or-later
// VR (flat2vr): see vr_multiview.h.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vr/vr_multiview.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"

namespace Vulkan::Vr::Multiview {
namespace {

bool g_enabled = false;
std::mutex g_pipelines_mutex;
std::unordered_map<VkPipeline, VkPipeline> g_twins; // pipeline -> its multiview twin
float g_deltas[8]{};                                // the views' clip offsets (vec4 each)
std::atomic<bool> g_writes_stereo{false}; // the bindings so far write a two-layer image
bool g_second_eye = false;                          // the dispatch being recorded runs again for the right eye

void Log(const char* text) {
    std::printf("VR multiview: %s\n", text);
    std::fflush(stdout);
}

// The sizes of main-view images: the render size and the output size (GOW3_OUTPUT_RES gives the render size; the
// output is the game's 1920x1080 or 3840x2160 tier) and their halvings (rounded up), down to a sixteenth.
struct Sizes {
    std::vector<std::pair<u32, u32>> list;
};
const Sizes& MainSizes() {
    static const Sizes sizes = [] {
        Sizes out;
        // Killzone: the game's 1080p, the classic resolution patch's 1440p, 1800p and 4K (KZSF_VR_RENDER adds another).
        std::vector<std::pair<u32, u32>> bases{{1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160}};
        if (const char* e = std::getenv("KZSF_VR_RENDER"); e && *e) {
            unsigned w = 0, h = 0;
            if (std::sscanf(e, "%ux%u", &w, &h) == 2 && w && h) {
                bases.push_back({w, h});
            }
        } else if (const char* e2 = std::getenv("GOW3_OUTPUT_RES"); e2 && *e2) {
            unsigned w = 0, h = 0;
            if (std::sscanf(e2, "%ux%u", &w, &h) == 2 && w && h) {
                bases.push_back({w, h});
            }
        }
        for (const auto& [bw, bh] : bases) {
            for (u32 k = 0; k <= 4; ++k) {
                const std::pair<u32, u32> s{(bw + (1u << k) - 1) >> k, (bh + (1u << k) - 1) >> k};
                if (std::find(out.list.begin(), out.list.end(), s) == out.list.end()) {
                    out.list.push_back(s);
                }
            }
        }
        return out;
    }();
    return sizes;
}

} // namespace

bool Requested() {
    static const bool on = [] {
        const char* vr = std::getenv("KZSF_VR");
        const char* v = std::getenv("KZSF_VR_STEREO");
        return vr && vr[0] == '1' && v && std::strcmp(v, "mv") == 0;
    }();
    return on;
}

bool Enabled() {
    return g_enabled;
}

const char* CacheSuffix() {
    // The VR build's shaders differ (push data, UI transform; multiview: arrays and view index): their own cache, so the
    // player's flat shader cache is never invalidated by it.
    static const bool vr = [] {
        const char* e = std::getenv("KZSF_VR");
        return e && e[0] == '1';
    }();
    return Requested() ? "_vr1_mv1" : vr ? "_vr1" : "";
}

void OnDevice(bool supported) {
    g_enabled = Requested() && supported;
    if (Requested()) {
        Log(supported ? "on" : "requested, but the device has no multiview");
    }
}

u32 BackingLayers(const VideoCore::ImageInfo& info, u32 layers) {
    if (!g_enabled || layers != 1 || info.props.is_block || info.type != AmdGpu::ImageType::Color2D ||
        info.size.depth != 1) {
        return layers;
    }
    for (const auto& [w, h] : MainSizes().list) {
        if (info.size.width == w && info.size.height == h) {
            static int logged = 0;
            if (logged++ < 60 && std::getenv("KZSF_VR_LOG_IMAGES")) {
                std::printf("VR multiview: stereo image %ux%u fmt %d levels %u samples %u at %#llx\n", info.size.width,
                            info.size.height, int(info.pixel_format), info.resources.levels, info.num_samples,
                            (unsigned long long)info.guest_address);
                std::fflush(stdout);
            }
            return 2;
        }
    }
    return layers;
}

bool Stereo(const VideoCore::Image& image) {
    return g_enabled && image.backing && image.backing->image.image_ci.arrayLayers == 2 &&
           image.info.resources.layers == 1;
}

bool ArrayView(AmdGpu::ImageType type) {
    return Requested() && type == AmdGpu::ImageType::Color2D;
}

void AdjustView(const VideoCore::Image& image, const VideoCore::ImageViewInfo& info, vk::ImageViewType& type,
                u32& layer_count) {
    if (!info.vr_array || type != vk::ImageViewType::e2D) {
        return;
    }
    type = vk::ImageViewType::e2DArray;
    if (Stereo(image) && info.range.base.layer == 0 && info.range.extent.layers == 1) {
        layer_count = 2;
    }
}

u16 ViewMask(const VideoCore::Image* const* images, u32 count) {
    if (!g_enabled) {
        return 0;
    }
    u32 stereo = 0, mono = 0;
    for (u32 i = 0; i < count; ++i) {
        if (images[i]) {
            ++(Stereo(*images[i]) ? stereo : mono);
        }
    }
    static int logged = 0;
    if (stereo && mono && logged < 40) { // development: passes that mix two-layer and one-layer targets draw mono
        ++logged;
        std::printf("VR multiview: mixed pass:");
        for (u32 i = 0; i < count; ++i) {
            if (images[i]) {
                const auto& info = images[i]->info;
                std::printf(" [%ux%u fmt %d levels %u %s]", info.size.width, info.size.height, int(info.pixel_format),
                            info.resources.levels, Stereo(*images[i]) ? "stereo" : "mono");
            }
        }
        std::printf("\n");
        std::fflush(stdout);
    }
    static std::atomic<int> passes{0};
    if (stereo && !mono && passes.fetch_add(1) == 0) {
        Log("first both-eyes pass");
    }
    return stereo && !mono ? 0b11 : 0;
}

void OnPipelineCreated(vk::Device device, vk::PipelineCache cache, const vk::GraphicsPipelineCreateInfo& info,
                       const vk::PipelineRenderingCreateInfo& rendering, vk::Pipeline pipeline) {
    if (!g_enabled || !pipeline) {
        return;
    }
    vk::PipelineRenderingCreateInfo multiview = rendering;
    multiview.viewMask = 0b11;
    vk::GraphicsPipelineCreateInfo twin_info = info;
    twin_info.pNext = &multiview;
    // Specialisation constant 200 = true: the vertex shader adds each view's offset (emit_spirv_mv.h).
    static const VkBool32 on = VK_TRUE;
    static const vk::SpecializationMapEntry entry{200, 0, sizeof(VkBool32)};
    static const vk::SpecializationInfo specialization{1, &entry, sizeof(on), &on};
    std::array<vk::PipelineShaderStageCreateInfo, 8> stages{};
    const u32 stage_count = std::min<u32>(info.stageCount, u32(stages.size()));
    for (u32 i = 0; i < stage_count; ++i) {
        stages[i] = info.pStages[i];
        stages[i].pSpecializationInfo = &specialization;
    }
    twin_info.pStages = stages.data();
    auto [result, twin] = device.createGraphicsPipeline(cache, twin_info);
    if (result != vk::Result::eSuccess) {
        static int logged = 0;
        if (logged++ < 5) {
            std::printf("VR multiview: twin pipeline failed (%s)\n", vk::to_string(result).c_str());
            std::fflush(stdout);
        }
        return;
    }
    std::scoped_lock lock{g_pipelines_mutex};
    g_twins[VkPipeline(pipeline)] = VkPipeline(twin);
}

vk::Pipeline Variant(vk::Pipeline pipeline, u16 view_mask) {
    if (!view_mask || !pipeline) {
        return pipeline;
    }
    // Twins never change once made: each recording thread keeps its own copy of the ones it found.
    thread_local std::unordered_map<VkPipeline, VkPipeline> cache;
    if (const auto hit = cache.find(VkPipeline(pipeline)); hit != cache.end()) {
        return vk::Pipeline(hit->second);
    }
    std::scoped_lock lock{g_pipelines_mutex};
    const auto it = g_twins.find(VkPipeline(pipeline));
    if (it == g_twins.end()) {
        static int logged = 0;
        if (logged++ < 5) {
            Log("a multiview pass without its twin pipeline (draws the left eye only)");
        }
        return pipeline;
    }
    cache.emplace(it->first, it->second);
    static std::atomic<int> uses{0};
    if (uses.fetch_add(1) < 3) {
        Log("a twin pipeline bound");
    }
    return vk::Pipeline(it->second);
}

void SetDeltas(const float (&deltas)[8]) {
    std::memcpy(g_deltas, deltas, sizeof(g_deltas));
    static int logged = 0;
    if (logged < 6 && (deltas[0] != 0.f || deltas[4] != 0.f)) {
        ++logged;
        std::printf("VR multiview: view offsets left (%.5f %.5f %.5f %.5f) right (%.5f %.5f %.5f %.5f)\n", deltas[0],
                    deltas[1], deltas[2], deltas[3], deltas[4], deltas[5], deltas[6], deltas[7]);
        std::fflush(stdout);
    }
}

void NoteImage(const VideoCore::Image& image, bool storage) {
    if (storage && Stereo(image)) {
        g_writes_stereo = true;
    }
}

Shader::PushData Adjust(const Shader::PushData& push_data, bool compute) {
    Shader::PushData out = push_data;
    if (!g_enabled) {
        return out;
    }
    out.vr_eye = 0;
    std::memcpy(out.vr_delta.data(), g_deltas, sizeof(g_deltas));
    if (compute) {
        g_second_eye = g_writes_stereo.load();
    }
    g_writes_stereo = false;
    return out;
}

std::span<const vk::BufferImageCopy> StereoUploads(const VideoCore::Image& dst,
                                                   std::span<const vk::BufferImageCopy> copies) {
    if (!Stereo(dst)) {
        return copies;
    }
    thread_local std::vector<vk::BufferImageCopy> both;
    both.assign(copies.begin(), copies.end());
    for (const auto& copy : copies) {
        if (copy.imageSubresource.baseArrayLayer == 0 && copy.imageSubresource.layerCount == 1) {
            auto right = copy;
            right.imageSubresource.baseArrayLayer = 1;
            both.push_back(right);
        }
    }
    return both;
}

void SecondEye(Scheduler& scheduler, vk::PipelineLayout layout, const Shader::PushData& push_data, vk::Pipeline handle,
               u32 x, u32 y, u32 z, vk::Buffer indirect, u64 indirect_offset) {
    if (!g_enabled || !std::exchange(g_second_eye, false)) {
        return;
    }
    Shader::PushData right = push_data;
    right.vr_eye = 1;
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(right), &right);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        if (indirect) {
            cmdbuf.dispatchIndirect(indirect, indirect_offset);
        } else {
            cmdbuf.dispatch(x, y, z);
        }
    });
}

} // namespace Vulkan::Vr::Multiview
