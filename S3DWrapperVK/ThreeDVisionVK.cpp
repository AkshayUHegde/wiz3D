/*
* Project : wiz3D
* Copyright (C) wiz3D contributors 2026
*/

// NVIDIA 3D Vision Direct output for the Vulkan layer.
//
// Architecture: the vendored NV3D-Lib-vks3d fork owns the D3D11 + NvAPI side.
// It creates an NT-shared D3D11 SBS texture + a D3D12-fence-compatible shared
// semaphore, hands us back Win32 handles, and presents through D3D9Ex into
// NVAPI_STEREO_DRIVER_MODE_DIRECT. We import those handles as a VkImage and a
// VkSemaphore (timeline), copy each game eye into the left/right half of the
// SBS image, signal the semaphore, and call iface->Present(sem_value).
//
// Driver constraint: 3D Vision Automatic was deprecated in R418 (2019). This
// path is only live on systems pinned to R418 / R425 drivers with a 3D Vision
// Direct-capable display + shutter glasses. Every failure falls through to
// Half-SBS on screen so the user still sees stereo.

#include "Layer.h"
#include "ProfileVK.h"
#include "../S3DAPI/GlobalData.h"
#include "../Shared/OutputModeNames.h"

// Real NV3DLib integration is gated on:
//   - x64 build (NV3DLib builds x64-only, matches wiz3D's x64-only Vulkan ship)
//   - WIZ3D_HAVE_NV3DLIB_VKS3D defined (vcxproj sets this only when the fork's
//     prebuilt .lib exists). CI without the fork populated gets stubs only.
#if (defined(_M_X64) || defined(__x86_64__)) && defined(WIZ3D_HAVE_NV3DLIB_VKS3D)
#define NV3DLIB_DISABLE_DX11
#define NV3DLIB_DISABLE_DX12
#define NV3DLIB_DISABLE_OGL
#include <NV3D.hpp>
#endif

#include <cstring>

namespace wiz3d { namespace vk {

#if !((defined(_M_X64) || defined(__x86_64__)) && defined(WIZ3D_HAVE_NV3DLIB_VKS3D))
// Stub path: Win32 build OR CI build without the NV3DLib-vks3d fork populated.
// OUTMODE_3DVISION_GLASSES falls back to Half-SBS on screen; user still sees
// stereo, just not driven through shutter glasses.
bool ThreeDVisionSelected() { return false; }
bool ThreeDVisionFrame(DeviceData*, VkCommandBuffer, VkQueue, VkImage, VkImage, uint32_t, uint32_t) { return false; }
void ThreeDVisionShutdown(DeviceData*) {}
}} // close namespaces for the stub path
#else

namespace {

constexpr uint32_t kDxgiFormatB8G8R8A8_UNORM = 87;   // DXGI_FORMAT_B8G8R8A8_UNORM (matches NV3DLib sample)

struct ThreeDVisionState
{
    bool                 tried  = false;
    bool                 ready  = false;
    bool                 failed = false;

    NV3D::InterfaceVulkan* iface = nullptr;
    HANDLE               memNt  = nullptr;
    HANDLE               semNt  = nullptr;

    // Shared SBS image sized 2*w x h (NV3DLib owns the underlying D3D11 texture).
    uint32_t             sbsW = 0, sbsH = 0;
    VkImage              sbsImg = VK_NULL_HANDLE;
    VkDeviceMemory       sbsMem = VK_NULL_HANDLE;

    // Timeline semaphore imported from NV3DLib's D3D11 fence.
    VkSemaphore          sigSem = VK_NULL_HANDLE;
    uint64_t             nextSemValue = 1;   // monotonically increasing; 0 is the initial value
};

ThreeDVisionState& State()
{
    static ThreeDVisionState s;
    return s;
}

uint32_t FindMemoryType(DeviceData* d, uint32_t typeBits, VkMemoryPropertyFlags props)
{
    VkPhysicalDeviceMemoryProperties mp = {};
    d->inst->GetPhysicalDeviceMemoryProperties(d->physDev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    return UINT32_MAX;
}

// Resolve the device queue family used for the present command buffer. Needed
// for CreateInterfaceVulkan so NV3DLib picks a queue family compatible with
// its shared-handle submissions.
uint32_t FindPresentQueueFamily(DeviceData* d)
{
    for (const auto& kv : d->queueFamilies) return kv.second;
    return 0;
}

bool EnsureReady(DeviceData* d, uint32_t gameW, uint32_t gameH)
{
    ThreeDVisionState& s = State();
    if (s.failed) return false;
    if (s.ready && s.sbsW == gameW * 2u && s.sbsH == gameH) return true;
    if (s.tried) return false;   // one-shot init; recreate not supported in v1
    s.tried = true;

    NV3D::InitParams p = {};
    p.enable_lightboost = true;

    const uint32_t qfi = FindPresentQueueFamily(d);
    HRESULT hr = NV3D::CreateInterfaceVulkan(d->inst->instance, d->physDev, d->device, qfi, &p, &s.iface);
    if (FAILED(hr) || !s.iface)
    {
        Log("3DVision: CreateInterfaceVulkan hr=0x%08X -- 3D Vision output unavailable\n", (unsigned)hr);
        s.failed = true;
        return false;
    }

    const uint32_t sbsW = gameW * 2u;
    const uint32_t sbsH = gameH;
    hr = s.iface->InitSharedResources(sbsW, sbsH, kDxgiFormatB8G8R8A8_UNORM, &s.memNt, &s.semNt);
    if (FAILED(hr) || !s.memNt || !s.semNt)
    {
        Log("3DVision: InitSharedResources hr=0x%08X -- falling back to Half-SBS\n", (unsigned)hr);
        if (s.iface) { s.iface->Delete(); s.iface = nullptr; }
        s.failed = true;
        return false;
    }

    // Create the Vulkan image backed by NV3DLib's D3D11-exported memory handle.
    VkExternalMemoryImageCreateInfo emi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.pNext = &emi;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = { sbsW, sbsH, 1 };
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (d->CreateImage(d->device, &ici, nullptr, &s.sbsImg) != VK_SUCCESS)
    {
        Log("3DVision: CreateImage (imported SBS) failed\n");
        s.failed = true;
        return false;
    }

    VkMemoryRequirements req = {};
    d->GetImageMemoryRequirements(d->device, s.sbsImg, &req);
    VkImportMemoryWin32HandleInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
    imp.handle = s.memNt;
    VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    ded.image = s.sbsImg;
    ded.pNext = &imp;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.pNext = &ded;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = FindMemoryType(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        d->AllocateMemory(d->device, &mai, nullptr, &s.sbsMem) != VK_SUCCESS)
    {
        Log("3DVision: imported memory AllocateMemory failed\n");
        s.failed = true;
        return false;
    }
    if (d->BindImageMemory(d->device, s.sbsImg, s.sbsMem, 0) != VK_SUCCESS)
    {
        Log("3DVision: BindImageMemory (imported SBS) failed\n");
        s.failed = true;
        return false;
    }

    // Create + import the timeline semaphore.
    VkSemaphoreTypeCreateInfo stc = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    stc.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stc.initialValue = 0;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    sci.pNext = &stc;
    if (d->CreateSemaphore(d->device, &sci, nullptr, &s.sigSem) != VK_SUCCESS)
    {
        Log("3DVision: CreateSemaphore (timeline) failed\n");
        s.failed = true;
        return false;
    }
    VkImportSemaphoreWin32HandleInfoKHR isimp = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
    isimp.semaphore = s.sigSem;
    isimp.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
    isimp.handle = s.semNt;
    if (d->ImportSemaphoreWin32HandleKHR &&
        d->ImportSemaphoreWin32HandleKHR(d->device, &isimp) != VK_SUCCESS)
    {
        Log("3DVision: ImportSemaphoreWin32HandleKHR (D3D12 fence) failed\n");
        s.failed = true;
        return false;
    }
    if (!d->ImportSemaphoreWin32HandleKHR)
    {
        Log("3DVision: VK_KHR_external_semaphore_win32 not loaded -- 3D Vision output unavailable\n");
        s.failed = true;
        return false;
    }

    s.sbsW = sbsW;
    s.sbsH = sbsH;
    s.ready = true;
    Log("3DVision: ready -- %ux%u SBS, mem_nt=%p sem_nt=%p\n", sbsW, sbsH, s.memNt, s.semNt);
    return true;
}

} // namespace

// Public entry. Session A (this cycle): EnsureReady fires on first call so we
// know end-to-end whether the NV3DLib init + VkImage/VkSemaphore import works
// on the user's driver. Session B (next cycle): implement the actual per-
// frame copy + Present path. Until then the function returns false so the
// caller falls through to Half-SBS on-screen (the user still sees stereo).
//
// The per-frame work left for Session B needs its own VkCommandPool + ring of
// transient command buffers owned by ThreeDVisionState -- the caller's `cb`
// is already being submitted by Composite.cpp's main flow, so stacking our
// copies on top of it would double-submit. A cleaner approach is an isolated
// cb lifecycle like Weave.cpp's, which we model after when we pick this up.
bool ThreeDVisionFrame(DeviceData* d, VkCommandBuffer /*cb*/, VkQueue /*queue*/,
                       VkImage left, VkImage right, uint32_t w, uint32_t h)
{
    if (!d || !left || !right || !w || !h) return false;
    // Trigger init (+ log result) so users on R418/R425 shutter-glass setups
    // can tell whether their driver is capable of this path from the log
    // alone, even before the present-side plumbing lands.
    if (!EnsureReady(d, w, h)) return false;
    // Scaffold-return: caller falls through to Half-SBS on-screen. The user
    // sees stereo -- just not driven through shutter glasses yet.
    static bool s_logged = false;
    if (!s_logged)
    {
        s_logged = true;
        Log("3DVision: init succeeded; per-frame present path pending (Session B). Falling through to Half-SBS on-screen for this run.\n");
    }
    return false;
}

bool ThreeDVisionSelected()
{
    return gInfo.OutputMode == (DWORD)OUTMODE_3DVISION_GLASSES;
}

void ThreeDVisionShutdown(DeviceData* d)
{
    ThreeDVisionState& s = State();
    if (!s.tried) return;
    if (d && d->DeviceWaitIdle) d->DeviceWaitIdle(d->device);
    if (d && s.sigSem && d->DestroySemaphore) { d->DestroySemaphore(d->device, s.sigSem, nullptr); s.sigSem = VK_NULL_HANDLE; }
    if (d && s.sbsImg && d->DestroyImage)     { d->DestroyImage(d->device, s.sbsImg, nullptr);     s.sbsImg = VK_NULL_HANDLE; }
    if (d && s.sbsMem && d->FreeMemory)       { d->FreeMemory(d->device, s.sbsMem, nullptr);       s.sbsMem = VK_NULL_HANDLE; }
    if (s.iface) { s.iface->Delete(); s.iface = nullptr; }
    // NV3DLib's returned NT handles are consumed by ImportMemory/ImportSemaphore;
    // we don't CloseHandle them here per VK_KHR_external_memory semantics.
    s = ThreeDVisionState{};
}

}} // namespace wiz3d::vk

#endif   // x64 guard

