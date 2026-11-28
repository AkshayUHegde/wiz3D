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

    // Scratch storage image: fixed R8G8B8A8_UNORM so the shader's rgba8 view
    // matches regardless of swapchain format (BGRA vs RGBA). We copy
    // swapchain -> scratch, dispatch on scratch, copy scratch -> swapchain.
    // Matches OSDRendererVK's compute-OSD pattern. Lazy resize on first use
    // and whenever the swapchain extent changes.
    VkImage          scratchImg = VK_NULL_HANDLE;
    VkDeviceMemory   scratchMem = VK_NULL_HANDLE;
    VkImageView      scratchView = VK_NULL_HANDLE;
    uint32_t         scratchW = 0, scratchH = 0;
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

bool EnsureScratch(DeviceData* d, LaserSightState& s, uint32_t w, uint32_t h)
{
    if (s.scratchImg && s.scratchW == w && s.scratchH == h) return true;
    if (s.scratchView) { d->DestroyImageView(d->device, s.scratchView, nullptr); s.scratchView = VK_NULL_HANDLE; }
    if (s.scratchImg)  { d->DestroyImage(d->device, s.scratchImg, nullptr);       s.scratchImg  = VK_NULL_HANDLE; }
    if (s.scratchMem)  { d->FreeMemory(d->device, s.scratchMem, nullptr);         s.scratchMem  = VK_NULL_HANDLE; }

    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = { w, h, 1 };
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d->CreateImage(d->device, &ci, nullptr, &s.scratchImg) != VK_SUCCESS) return false;

    VkMemoryRequirements req = {};
    d->GetImageMemoryRequirements(d->device, s.scratchImg, &req);
    VkPhysicalDeviceMemoryProperties mp = {};
    d->inst->GetPhysicalDeviceMemoryProperties(d->physDev, &mp);
    uint32_t typeIdx = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            { typeIdx = i; break; }
    if (typeIdx == UINT32_MAX) return false;

    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = typeIdx;
    if (d->AllocateMemory(d->device, &mai, nullptr, &s.scratchMem) != VK_SUCCESS) return false;
    if (d->BindImageMemory(d->device, s.scratchImg, s.scratchMem, 0) != VK_SUCCESS) return false;

    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image = s.scratchImg;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    if (d->CreateImageView(d->device, &vci, nullptr, &s.scratchView) != VK_SUCCESS) return false;

    s.scratchW = w;
    s.scratchH = h;
    return true;
}

} // namespace

// Public API. Caller guarantees dst in TRANSFER_DST_OPTIMAL before + restores it after.
// We bounce through an owned R8G8B8A8_UNORM scratch image so the compute shader's
// rgba8 declaration always matches the view format (storage-image writes require
// an exact format match in Vulkan 1.0 without the extended-formats feature, so
// writing directly to a BGRA swapchain was undefined and silently did nothing).
void LaserSightDraw(DeviceData* d, VkCommandBuffer cb, VkImage dst, uint32_t w, uint32_t h, uint32_t outputMode, VkFormat /*dstFormat*/)
{
    if (!gInfo.Input.LaserSightEnable || !w || !h) return;
    if (!EnsureReady(d)) return;
    LaserSightState& s = State(d);
    if (!EnsureScratch(d, s, w, h)) return;

    // Transition: dst TRANSFER_DST -> TRANSFER_SRC (to copy out),
    //             scratch UNDEFINED -> TRANSFER_DST.
    VkImageMemoryBarrier pre1[2] = {};
    pre1[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre1[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre1[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    pre1[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre1[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre1[0].srcQueueFamilyIndex = pre1[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre1[0].image = dst;
    pre1[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pre1[1] = pre1[0];
    pre1[1].srcAccessMask = 0;
    pre1[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre1[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pre1[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre1[1].image = s.scratchImg;
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 0, nullptr, 2, pre1);

    VkImageCopy copyIn = {};
    copyIn.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    copyIn.dstSubresource = copyIn.srcSubresource;
    copyIn.extent = { w, h, 1 };
    d->CmdCopyImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    s.scratchImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyIn);

    // Transition scratch TRANSFER_DST -> GENERAL for compute.
    VkImageMemoryBarrier pre2 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    pre2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    pre2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre2.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    pre2.srcQueueFamilyIndex = pre2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre2.image = s.scratchImg;
    pre2.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &pre2);

    // Bind scratch view into a ring descriptor set + dispatch.
    const uint32_t slot = s.nextSet;
    s.nextSet = (s.nextSet + 1u) % LaserSightState::kPoolSize;
    VkDescriptorImageInfo info = { VK_NULL_HANDLE, s.scratchView, VK_IMAGE_LAYOUT_GENERAL };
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
    const float s0 = d->lastSep;
    const int32_t sshift = (int32_t)(s0 * (float)w * 0.5f);
    push.shiftPx = (uint32_t)(sshift < 0 ? -sshift : sshift);
    // Bright yellow crosshair, full opacity. Bigger arms than the first-cut
    // defaults so it reads at common desktop resolutions. Users can tune via
    // a future VKLaserSightColor* switch set.
    push.colorR = 255;
    push.colorG = 255;
    push.colorB = 0;
    push.colorA = 255;
    push.armLen    = 24;
    push.armThick  = 3;
    push.centreGap = 4;
    push.centreDot = 1;
    d->CmdPushConstants(cb, s.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);

    const uint32_t gx = (w + 7u) / 8u;
    const uint32_t gy = (h + 7u) / 8u;
    d->CmdDispatch(cb, gx, gy, 1);

    // Transition scratch GENERAL -> TRANSFER_SRC, dst TRANSFER_SRC -> TRANSFER_DST
    // so we can copy the overlaid result back into the swapchain image.
    VkImageMemoryBarrier post1[2] = {};
    post1[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    post1[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    post1[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post1[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    post1[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post1[0].srcQueueFamilyIndex = post1[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post1[0].image = s.scratchImg;
    post1[0].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    post1[1] = post1[0];
    post1[1].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post1[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post1[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post1[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post1[1].image = dst;
    d->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 0, nullptr, 2, post1);

    // Blit (not Copy) so Vulkan converts between the scratch's R8G8B8A8 and
    // the swapchain's actual format (BGRA / sRGB). Format-conversion blits
    // are explicitly permitted by the spec.
    VkImageBlit blit = {};
    blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[1] = { (int32_t)w, (int32_t)h, 1 };
    blit.dstOffsets[1] = { (int32_t)w, (int32_t)h, 1 };
    d->CmdBlitImage(cb, s.scratchImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
}

void LaserSightDestroy(DeviceData* d)
{
    LaserSightState& s = State(d);
    if (d && d->DeviceWaitIdle) d->DeviceWaitIdle(d->device);
    if (s.scratchView    && d->DestroyImageView)           d->DestroyImageView(d->device, s.scratchView, nullptr);
    if (s.scratchImg     && d->DestroyImage)               d->DestroyImage(d->device, s.scratchImg, nullptr);
    if (s.scratchMem     && d->FreeMemory)                 d->FreeMemory(d->device, s.scratchMem, nullptr);
    if (s.descPool       && d->DestroyDescriptorPool)      d->DestroyDescriptorPool(d->device, s.descPool, nullptr);
    if (s.pipeline       && d->DestroyPipeline)            d->DestroyPipeline(d->device, s.pipeline, nullptr);
    if (s.pipelineLayout && d->DestroyPipelineLayout)      d->DestroyPipelineLayout(d->device, s.pipelineLayout, nullptr);
    if (s.setLayout      && d->DestroyDescriptorSetLayout) d->DestroyDescriptorSetLayout(d->device, s.setLayout, nullptr);
    if (s.shader         && d->DestroyShaderModule)        d->DestroyShaderModule(d->device, s.shader, nullptr);
    s = LaserSightState{};
}

}} // namespace wiz3d::vk
