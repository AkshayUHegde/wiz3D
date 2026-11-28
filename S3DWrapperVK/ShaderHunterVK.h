// -----------------------------------------------------------------------------
// wiz3D ShaderHunter — Vulkan layer
//
// Mirror of S3DWrapper9/ShaderHunter9.{h,cpp} with Vulkan-shaped shader identity.
// Vulkan pipelines bundle both stages so NoteDraw takes (vsCrc, fsCrc) directly
// from the bound VkPipeline's cached PipelineInfo; no separate Set*Shader hop.
//
// Stage 1 (0.4.4) scope:
//   - Numpad 0  enter / exit hunt mode
//   - Numpad 1  previous CRC in cycle (or previous draw of CRC in Draw mode)
//   - Numpad 2  next CRC in cycle    (or next draw of CRC in Draw mode)
//   - Numpad 5  toggle CRC-level / Draw-level granularity
//
// Deferred to Stage 2 (0.5.0): Numpad 3 capture + SPIR-V disassembly, Numpad 4
// mono-force persistence (blocks on Vulkan <Mono> primitive schema).
//
// See docs/shaderhunter_vk_porting_plan.md for the full staging breakdown.
// -----------------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <cstddef>

namespace wiz3d { namespace vk {

enum class HuntStage : uint8_t { VS = 0, FS = 1, _Count };

// Fast-path gate used by hot callers. One relaxed atomic load — no lock.
bool HunterIsActive();

// Record a newly created shader module so the Numpad 3 capture path can
// recover its SPIR-V by CRC. Called from Pipelines.cpp at the top of
// vkCreateShaderModule with the raw (unpatched) bytes. Stage is unknown at
// module creation; the capture path derives it from the Hunter's hidden-key
// stage field (set at NoteDraw time by CmdBindPipeline / CmdDraw*).
// bytecode is retained by shared_ptr with a 4 MiB size guard so RT-heavy
// UE5-style modules don't bloat Hunter state.
void HunterNoteSpirv(uint32_t crc, const void* spirv, uint32_t sizeBytes);

// Numpad 3: capture the currently hunted shader to
//   wiz3D_Logs/Shaders/Hunter/<CRC>_<stage>_<ts>.{spv,txt}
// .spv is the raw bytes; .txt is a human-readable report with the CRC,
// disassembly via spirv-dis (if available), and an authoring skeleton.
// If no CRC is hunted but the cycle isn't empty, auto-picks the first one
// (mirrors DX9/DX11 convenience).
void HunterOnCapture();

// Record that a draw used these two bound shaders (0 = stage unbound).
// Called at every CmdDraw* variant with the (vsCrc, fsCrc) stashed on the
// per-command-buffer CmdState by the CmdBindPipeline hook.
void HunterNoteDraw(uint32_t vsCrc, uint32_t fsCrc);

// Returns true if the currently hunted CRC matches either bound shader and the
// 2 Hz cycle-flash currently has the shader in its hidden half. Draws return
// early on the hot path when the atomic hidden-key is zero.
bool HunterShouldSkipDraw(uint32_t vsCrc, uint32_t fsCrc);

// Called from Hook_QueuePresentKHR each frame. Rebuilds the sorted CRC cycle
// from draws observed this frame, advances the flash counter, snapshots the
// per-draw counter for Draw-mode cycling.
void HunterFrameEnd();

// Hotkey handlers (KeyboardHook thread -- the S3DAPI shim calls these via
// gInfo.Hunt*Handler function pointers set at layer-init time).
void HunterOnToggle();
void HunterOnCyclePrev();
void HunterOnCycleNext();
void HunterOnToggleGranularity();

// OSD read API — POD snapshot, no locks held across GDI (Stage 3 uses this).
struct HunterState
{
    bool     active;
    uint32_t hiddenCRC;
    HuntStage hiddenStage;
    uint32_t drawsForHidden;
    size_t   cycleIdx;
    size_t   cycleSize;
    bool     drawGranularity;
    size_t   drawCycleIdx;
    size_t   drawCycleSize;
    // 0.4.1 save-toast parity (unused in Stage 1; kept so OSD struct matches
    // DX9/DX11 and Stage-2 capture can wire it up without a header churn).
    uint64_t flashDeadline;
    char     flashLeaf[128];
};
HunterState HunterGetState();

}}  // namespace wiz3d::vk
