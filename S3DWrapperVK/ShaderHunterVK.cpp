// -----------------------------------------------------------------------------
// wiz3D ShaderHunter — Vulkan implementation. See header for the contract.
// Mirrors S3DWrapper9/ShaderHunter9.cpp semantics (0.5.0 shape: atomic hidden
// key, cycle-flash at 2 Hz, Draw/CRC granularity toggle). The VS/FS keys come
// from PipelineInfo.{vsCrc,fsCrc} stashed onto CmdState at CmdBindPipeline.
// -----------------------------------------------------------------------------
#include "Layer.h"
#include "ShaderHunterVK.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace wiz3d { namespace vk {

namespace
{

std::atomic<bool>   g_active{ false };
std::mutex          s_lock;

struct HuntMeta
{
    HuntStage                             stage = HuntStage::VS;
    std::shared_ptr<std::vector<uint8_t>> spirv;   // raw SPIR-V bytes (Stage 2 capture)
};
using CrcStageKey = uint64_t;
inline CrcStageKey MakeKey(uint32_t crc, HuntStage s) { return (uint64_t(crc) << 1) | (uint64_t)s; }

std::unordered_map<CrcStageKey, HuntMeta>   s_known;
std::unordered_set<CrcStageKey>             s_drewThisFrame;
std::unordered_map<CrcStageKey, uint32_t>   s_drawCountForFrame;
std::vector<CrcStageKey>                    s_cycle;
size_t                                      s_cycleIdx = 0;

// Hot-path atomic: HunterShouldSkipDraw reads this lock-free. Hotkey writers
// hold s_lock when updating alongside cycle state.
std::atomic<uint64_t>                       s_hidden{ 0 };

// Cycle-flash: ShouldSkipDraw returns true for 15 of every 30 frames so the
// hunted shader visibly flashes on/off at ~2 Hz. FrameEnd increments;
// OnToggle / OnCycle* reset to start in the hidden half so the first visual
// response is "it disappeared".
std::atomic<uint32_t>                       s_flashFrame{ 0 };
constexpr uint32_t                          kFlashPeriod = 30;
constexpr uint32_t                          kFlashHidden = 15;

// Numpad 5 draw-level granularity. In Draw mode, ShouldSkipDraw flashes only
// the specific draw-of-CRC at index s_drawCycleIdx. NoteDraw bumps
// s_currentDrawIdx for each matching draw per frame; FrameEnd snapshots the
// count into s_drawCycleSize.
enum class HuntGranularity : uint8_t { CRC = 0, Draw = 1 };
std::atomic<uint8_t>                        s_granularity{ (uint8_t)HuntGranularity::CRC };
std::atomic<uint32_t>                       s_currentDrawIdx{ 0 };
size_t                                      s_drawCycleIdx = 1;
size_t                                      s_drawCycleSize = 0;

// Save-toast parity with DX9/DX11; unused in Stage 1 (capture is Stage 2) but
// kept in HunterState so OSD can be shared across stages.
uint64_t                                    s_flashDeadline  = 0;
char                                        s_flashLeaf[128] = {};

bool PathIsOn() { return g_active.load(std::memory_order_relaxed); }

// Hunter uses Layer.cpp's shared Log() — see S3DWrapperVK.cpp OpenLog.
void HLog(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    Log("%s", buf);
}

}  // anon namespace

bool HunterIsActive() { return PathIsOn(); }

void HunterNoteCreated(uint32_t crc, HuntStage stage, const void* spirv, uint32_t sizeBytes)
{
    if (!crc) return;
    std::lock_guard<std::mutex> g(s_lock);
    HuntMeta m;
    m.stage = stage;
    if (spirv && sizeBytes)
    {
        // Retain the SPIR-V for Stage-2 capture. Size-guard: skip retention
        // for very large modules (> 4 MiB) so a ray-tracing-heavy UE5 title
        // doesn't bloat Hunter state. Capture will note "no bytecode" there.
        if (sizeBytes <= 4u * 1024u * 1024u)
            m.spirv = std::make_shared<std::vector<uint8_t>>(
                (const uint8_t*)spirv, (const uint8_t*)spirv + sizeBytes);
    }
    s_known[MakeKey(crc, stage)] = m;
}

void HunterNoteDraw(uint32_t vsCrc, uint32_t fsCrc)
{
    if (!PathIsOn()) return;
    // Bump the per-draw counter if the bound VS or FS matches the selected CRC.
    // Atomic — ShouldSkipDraw reads this right after.
    const uint64_t hidden = s_hidden.load(std::memory_order_relaxed);
    if (hidden)
    {
        const uint32_t crc = (uint32_t)(hidden >> 1);
        const bool isVS = ((hidden & 1) == 0);
        const uint32_t boundCrc = isVS ? vsCrc : fsCrc;
        if (boundCrc == crc)
            s_currentDrawIdx.fetch_add(1, std::memory_order_acq_rel);
    }

    std::lock_guard<std::mutex> g(s_lock);
    if (vsCrc)
    {
        auto k = MakeKey(vsCrc, HuntStage::VS);
        s_drewThisFrame.insert(k);
        s_drawCountForFrame[k]++;
    }
    if (fsCrc)
    {
        auto k = MakeKey(fsCrc, HuntStage::FS);
        s_drewThisFrame.insert(k);
        s_drawCountForFrame[k]++;
    }
}

bool HunterShouldSkipDraw(uint32_t vsCrc, uint32_t fsCrc)
{
    // Cycle-flash: the hunted shader flashes on/off at ~2 Hz (15/30 frames
    // hidden). Not continuous-hide — some drivers / shader stages will crash
    // on an expected-but-missing output; the flash still identifies the
    // offender visually without driving the game off a cliff.
    const uint64_t hidden = s_hidden.load(std::memory_order_relaxed);
    if (!hidden) return false;
    const uint32_t crc = (uint32_t)(hidden >> 1);
    const bool isVS = ((hidden & 1) == 0);
    const uint32_t boundCrc = isVS ? vsCrc : fsCrc;
    if (boundCrc != crc) return false;

    const auto gran = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    if (gran == HuntGranularity::Draw)
    {
        const uint32_t curIdx = s_currentDrawIdx.load(std::memory_order_relaxed);
        if (s_drawCycleIdx == 0 || curIdx != (uint32_t)s_drawCycleIdx) return false;
    }

    const uint32_t f = s_flashFrame.load(std::memory_order_relaxed);
    return (f % kFlashPeriod) < kFlashHidden;
}

void HunterFrameEnd()
{
    if (!PathIsOn()) return;
    std::lock_guard<std::mutex> g(s_lock);
    s_cycle.assign(s_drewThisFrame.begin(), s_drewThisFrame.end());
    std::sort(s_cycle.begin(), s_cycle.end());
    const CrcStageKey hiddenNow = s_hidden.load(std::memory_order_relaxed);
    if (hiddenNow)
    {
        auto it = std::lower_bound(s_cycle.begin(), s_cycle.end(), hiddenNow);
        if (it != s_cycle.end() && *it == hiddenNow)
            s_cycleIdx = (size_t)(it - s_cycle.begin());
        else
            s_cycleIdx = 0;
    }
    else
    {
        s_cycleIdx = 0;
    }

    s_flashFrame.fetch_add(1, std::memory_order_relaxed);
    s_drawCycleSize = (size_t)s_currentDrawIdx.exchange(0, std::memory_order_acq_rel);
    if (s_drawCycleSize && s_drawCycleIdx > s_drawCycleSize) s_drawCycleIdx = s_drawCycleSize;

    s_drewThisFrame.clear();
    s_drawCountForFrame.clear();
}

void HunterOnToggle()
{
    std::lock_guard<std::mutex> g(s_lock);
    const bool next = !g_active.load(std::memory_order_relaxed);
    g_active.store(next, std::memory_order_release);
    if (!next)
    {
        // Leaving hunt — restore all draws (crash-safe recovery).
        s_hidden.store(0, std::memory_order_release);
    }
    else
    {
        s_flashFrame.store(0, std::memory_order_relaxed);
    }
    HLog("[hunt-vk] %s\n", next ? "ENTER" : "EXIT");
}

void HunterOnCyclePrev()
{
    if (!PathIsOn()) { HLog("[hunt-vk] prev: hunt mode is off (Numpad 0 to enter)\n"); return; }
    std::lock_guard<std::mutex> g(s_lock);
    const auto gran = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    if (gran == HuntGranularity::Draw)
    {
        if (!s_drawCycleSize) { HLog("[hunt-vk] prev: no draws of selected CRC this frame\n"); return; }
        if (s_drawCycleIdx <= 1) s_drawCycleIdx = s_drawCycleSize;
        else                     s_drawCycleIdx--;
        s_flashFrame.store(0, std::memory_order_relaxed);
        HLog("[hunt-vk] prev -> draw %zu/%zu of CRC=0x%08X\n",
             s_drawCycleIdx, s_drawCycleSize,
             (uint32_t)(s_hidden.load(std::memory_order_relaxed) >> 1));
        return;
    }
    if (s_cycle.empty()) { HLog("[hunt-vk] prev: cycle empty (no draws observed this frame yet)\n"); return; }
    if (s_cycleIdx == 0) s_cycleIdx = s_cycle.size() - 1;
    else                 s_cycleIdx--;
    const CrcStageKey k = s_cycle[s_cycleIdx];
    s_hidden.store(k, std::memory_order_release);
    s_flashFrame.store(0, std::memory_order_relaxed);
    s_drawCycleIdx = 1;
    HLog("[hunt-vk] prev -> CRC=0x%08X stage=%s (%zu/%zu)\n",
         (uint32_t)(k >> 1),
         ((k & 1) ? "FS" : "VS"),
         s_cycleIdx + 1, s_cycle.size());
}

void HunterOnCycleNext()
{
    if (!PathIsOn()) { HLog("[hunt-vk] next: hunt mode is off (Numpad 0 to enter)\n"); return; }
    std::lock_guard<std::mutex> g(s_lock);
    const auto gran = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    if (gran == HuntGranularity::Draw)
    {
        if (!s_drawCycleSize) { HLog("[hunt-vk] next: no draws of selected CRC this frame\n"); return; }
        if (s_drawCycleIdx == 0 || s_drawCycleIdx >= s_drawCycleSize) s_drawCycleIdx = 1;
        else                                                           s_drawCycleIdx++;
        s_flashFrame.store(0, std::memory_order_relaxed);
        HLog("[hunt-vk] next -> draw %zu/%zu of CRC=0x%08X\n",
             s_drawCycleIdx, s_drawCycleSize,
             (uint32_t)(s_hidden.load(std::memory_order_relaxed) >> 1));
        return;
    }
    if (s_cycle.empty()) { HLog("[hunt-vk] next: cycle empty (no draws observed this frame yet)\n"); return; }
    s_cycleIdx = (s_cycleIdx + 1) % s_cycle.size();
    const CrcStageKey k = s_cycle[s_cycleIdx];
    s_hidden.store(k, std::memory_order_release);
    s_flashFrame.store(0, std::memory_order_relaxed);
    s_drawCycleIdx = 1;
    HLog("[hunt-vk] next -> CRC=0x%08X stage=%s (%zu/%zu)\n",
         (uint32_t)(k >> 1),
         ((k & 1) ? "FS" : "VS"),
         s_cycleIdx + 1, s_cycle.size());
}

void HunterOnToggleGranularity()
{
    if (!PathIsOn()) { HLog("[hunt-vk] granularity: hunt mode is off (Numpad 0 to enter)\n"); return; }
    std::lock_guard<std::mutex> g(s_lock);
    const auto cur = (HuntGranularity)s_granularity.load(std::memory_order_relaxed);
    const auto next = (cur == HuntGranularity::CRC) ? HuntGranularity::Draw : HuntGranularity::CRC;
    s_granularity.store((uint8_t)next, std::memory_order_release);
    if (next == HuntGranularity::Draw && s_drawCycleIdx == 0 && s_drawCycleSize) s_drawCycleIdx = 1;
    s_flashFrame.store(0, std::memory_order_relaxed);
    HLog("[hunt-vk] granularity -> %s (draws of selected CRC last frame: %zu)\n",
         next == HuntGranularity::CRC ? "CRC" : "Draw", s_drawCycleSize);
}

HunterState HunterGetState()
{
    HunterState out = {};
    std::lock_guard<std::mutex> g(s_lock);
    if (s_flashDeadline) { out.flashDeadline = s_flashDeadline; std::memcpy(out.flashLeaf, s_flashLeaf, sizeof(out.flashLeaf)); }
    if (!PathIsOn()) return out;
    out.active = true;
    const CrcStageKey hidden = s_hidden.load(std::memory_order_relaxed);
    if (hidden)
    {
        out.hiddenCRC   = (uint32_t)(hidden >> 1);
        out.hiddenStage = (HuntStage)(hidden & 1);
        auto it = s_drawCountForFrame.find(hidden);
        out.drawsForHidden = (it == s_drawCountForFrame.end()) ? 0 : it->second;
        out.cycleIdx = s_cycleIdx + 1;
    }
    out.cycleSize = s_cycle.size();
    out.drawGranularity = ((HuntGranularity)s_granularity.load(std::memory_order_relaxed)
                            == HuntGranularity::Draw);
    out.drawCycleIdx    = s_drawCycleIdx;
    out.drawCycleSize   = s_drawCycleSize;
    return out;
}

}}  // namespace wiz3d::vk
