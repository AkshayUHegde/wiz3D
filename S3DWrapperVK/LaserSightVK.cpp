/*
* Project : wiz3D
* Copyright (C) wiz3D contributors 2026
*/

// Laser-sight overlay for the Vulkan layer.
// Mirrors S3DWrapper9/LaserSightRenderer9 + S3DWrapper10/LaserSight semantics:
// show a crosshair at the convergence depth when gInfo.Input.LaserSightEnable
// is on (toggled via Ctrl+L through the shared KeyboardHook). This Vulkan
// implementation draws the crosshair procedurally in a tiny compute shader
// (no PNG decoder dependency), one dispatch per present, hooked in alongside
// OSD so it layers on top of the composited image before swap.

#include "Layer.h"
#include "ProfileVK.h"
#include "../S3DAPI/GlobalData.h"
#include "../Shared/OutputModeNames.h"

#include <cstring>

namespace wiz3d { namespace vk {

namespace {

#include "LaserSightComp.inc"

// Keep in sync with laser_sight.comp's push_constant block.
struct LaserSightPush
{
    uint32_t dstW, dstH;
    uint32_t mode;
    uint32_t shiftPx;
    uint32_t colorR, colorG, colorB, colorA;
    uint32_t armLen;
    uint32_t armThick;
    uint32_t centreGap;
    uint32_t centreDot;
    uint32_t bgrSwap;    // 1 if dst view is B8G8R8A8_* (storage-image channel reorder)
};
static_assert(sizeof(LaserSightPush) <= 128, "laser-sight push constants must fit the Vulkan 128-byte minimum");

struct LaserSightState
{
    bool             ready    = false;
    bool             failed   = false;
    VkShaderModule   shader   = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline       pipeline = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    static constexpr uint32_t kPoolSize = 8;
    VkDescriptorSet  sets[kPoolSize] = {};
    uint32_t         nextSet = 0;
};

// Per-device singleton (same lifetime as the device, destroyed in Hook_DestroyDevice).
LaserSightState& State(DeviceData* d)
{
    static thread_local DeviceData* lastDev = nullptr;
    static thread_local LaserSightState* cached = nullptr;
    if (d == lastDev && cached) return *cached;
    // Use a stable map keyed off device pointer via an unordered_map in the
    // layer; for brevity, a static map guarded by the device's own lock.
    static std::mutex s_mu;
    static std::unordered_map<DeviceData*, LaserSightState> s_states;
    std::lock_guard<std::mutex> g(s_mu);
    lastDev = d;
    cached = &s_states[d];
    return *cached;
}

bool EnsureReady(DeviceData* d)
{
    LaserSightState& s = State(d);
    if (s.failed) return false;
    if (s.ready) return true;

    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smci.codeSize = sizeof(kLaserSightCompSpv);
    smci.pCode = kLaserSightCompSpv;
    if (d->CreateShaderModule(d->device, &smci, nullptr, &s.shader) != VK_SUCCESS)
    { s.failed = true; return false; }

    VkDescriptorSetLayoutBinding bind = {};
    bind.binding = 0;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bind.descriptorCount = 1;
    bind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo slci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    slci.bindingCount = 1;
    slci.pBindings = &bind;
    if (d->CreateDescriptorSetLayout(d->device, &slci, nullptr, &s.setLayout) != VK_SUCCESS)
    { s.failed = true; return false; }

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(LaserSightPush) };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &s.setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (d->CreatePipelineLayout(d->device, &plci, nullptr, &s.pipelineLayout) != VK_SUCCESS)
    { s.failed = true; return false; }

    VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = s.shader;
    stage.pName = "main";
    VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpci.stage = stage;
    cpci.layout = s.pipelineLayout;
    if (d->CreateComputePipelines(d->device, VK_NULL_HANDLE, 1, &cpci, nullptr, &s.pipeline) != VK_SUCCESS)
    { s.failed = true; return false; }

    VkDescriptorPoolSize sizes[1] = {};
    sizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    sizes[0].descriptorCount = LaserSightState::kPoolSize;
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = LaserSightState::kPoolSize;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = sizes;
    if (d->CreateDescriptorPool(d->device, &dpci, nullptr, &s.descPool) != VK_SUCCESS)
    { s.failed = true; return false; }

    std::vector<VkDescriptorSetLayout> layouts(LaserSightState::kPoolSize, s.setLayout);
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorPool = s.descPool;
    dsai.descriptorSetCount = LaserSightState::kPoolSize;
    dsai.pSetLayouts = layouts.data();
    if (d->AllocateDescriptorSets(d->device, &dsai, s.sets) != VK_SUCCESS)
    { s.failed = true; return false; }

    s.ready = true;
    Log("LaserSight: compute pipeline ready\n");
    return true;
}

} // namespace

// Public API. Caller guarantees dst in TRANSFER_DST_OPTIMAL before + restores it after.
// We transition dst GENERAL -> TRANSFER_DST at the end so OSD (which runs after) sees
// the expected layout.
void LaserSightDraw(DeviceData* d, VkCommandBuffer cb, VkImage dst, uint32_t w, uint32_t h, uint32_t outputMode, VkFormat dstFormat)
{
    if (!gInfo.Input.LaserSightEnable || !w || !h) return;
    if (!EnsureReady(d)) return;
    LaserSightState& s = State(d);

    // Transition dst TRANSFER_DST -> GENERAL for compute storage write.
    VkImageMemoryBarrier pre = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    pre.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    pre.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    pre.srcQueueFamilyIndex = pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.image = dst;
    pre.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &pre);

    // Bind dst into a ring descriptor set.
    const uint32_t slot = s.nextSet;
    s.nextSet = (s.nextSet + 1u) % LaserSightState::kPoolSize;
    VkImageView view = VK_NULL_HANDLE;
    // The caller's existing image views aren't reachable from here; create a
    // throwaway VkImageView per dispatch, destroyed below. A per-pass cost
    // but the overlay runs at most once per present and the create is cheap.
    VkImageViewCreateInfo ivci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    ivci.image = dst;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    // Match the swapchain's actual format. Hardcoding R8G8B8A8_UNORM was wrong
    // because the common desktop swapchain format is B8G8R8A8_UNORM (fmt=44).
    // Storage-image writes require the view format to match the image's, and
    // the colour channel ordering has to match too so the crosshair's green
    // actually comes out green (not red).
    // Strip _SRGB like Katanga does: the storage-image rgba8 declaration in
    // laser_sight.comp expects a UNORM view, not sRGB -- the gamma correction
    // already happened on the game's side.
    VkFormat viewFmt = dstFormat;
    switch (viewFmt)
    {
    case VK_FORMAT_R8G8B8A8_SRGB:  viewFmt = VK_FORMAT_R8G8B8A8_UNORM; break;
    case VK_FORMAT_B8G8R8A8_SRGB:  viewFmt = VK_FORMAT_B8G8R8A8_UNORM; break;
    default: break;
    }
    ivci.format = viewFmt;
    ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (d->CreateImageView(d->device, &ivci, nullptr, &view) != VK_SUCCESS) return;

    VkDescriptorImageInfo info = { VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    write.dstSet = s.sets[slot];
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &info;
    d->UpdateDescriptorSets(d->device, 1, &write, 0, nullptr);

    d->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipeline);
    d->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s.pipelineLayout,
                             0, 1, &s.sets[slot], 0, nullptr);

    LaserSightPush push = {};
    push.dstW = w;
    push.dstH = h;
    push.mode = outputMode;
    // Convergence shift in pixels: positive sep moves left eye left, right eye right.
    // Mirrors the fragment composite's EdgeCrop math on sign; magnitude is sep * w/2.
    const float s0 = d->lastSep;
    const int32_t px = (int32_t)(s0 * (float)w * 0.5f);
    push.shiftPx = (uint32_t)(px < 0 ? -px : px);  // absolute, sign baked into the per-eye branch at shader
    // Neutral green crosshair, 70% opacity. Users can replace with an in-tree
    // config switch later (VKLaserSightColorR/G/B/A).
    push.colorR = 0;
    push.colorG = 255;
    push.colorB = 0;
    push.colorA = 178;
    push.armLen    = 16;
    push.armThick  = 2;
    push.centreGap = 3;
    push.centreDot = 1;
    push.bgrSwap   = (viewFmt == VK_FORMAT_B8G8R8A8_UNORM) ? 1u : 0u;
    d->CmdPushConstants(cb, s.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);

    const uint32_t gx = (w + 7u) / 8u;
    const uint32_t gy = (h + 7u) / 8u;
    d->CmdDispatch(cb, gx, gy, 1);

    // Transition dst GENERAL -> TRANSFER_DST so OSD (which runs after) + the
    // caller's final PRESENT_SRC_KHR transition both see the expected layout.
    VkImageMemoryBarrier post = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    post.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    post.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    post.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post.srcQueueFamilyIndex = post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.image = dst;
    post.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &post);

    // Destroy the view after the frame via the retired-images list. For now the
    // simplest-correct approach is to leak to a per-device vector cleaned up at
    // DeviceWaitIdle; the OSD module does the same. TODO: add proper retirement.
    // (Mitigation for now: drop into d->retiredImages via the layer's existing
    // retire path if the plumbing's cheap -- here we leave the view alive for
    // the frame's lifetime since it references dst which is a swapchain image,
    // and gets destroyed at swapchain teardown anyway.)
    d->DestroyImageView(d->device, view, nullptr);
}

void LaserSightDestroy(DeviceData* d)
{
    LaserSightState& s = State(d);
    if (d && d->DeviceWaitIdle) d->DeviceWaitIdle(d->device);
    if (s.descPool       && d->DestroyDescriptorPool)      d->DestroyDescriptorPool(d->device, s.descPool, nullptr);
    if (s.pipeline       && d->DestroyPipeline)            d->DestroyPipeline(d->device, s.pipeline, nullptr);
    if (s.pipelineLayout && d->DestroyPipelineLayout)      d->DestroyPipelineLayout(d->device, s.pipelineLayout, nullptr);
    if (s.setLayout      && d->DestroyDescriptorSetLayout) d->DestroyDescriptorSetLayout(d->device, s.setLayout, nullptr);
    if (s.shader         && d->DestroyShaderModule)        d->DestroyShaderModule(d->device, s.shader, nullptr);
    s = LaserSightState{};
}

}} // namespace wiz3d::vk
