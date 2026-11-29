# ShaderHunter → Vulkan port plan

**Status (2026-11-28):** Stages 1-4 shipped in 0.4.4 (commits df15d5d3 + ac2ccc27). Stage 5 (ShaderOverride loader) still blocks on the Vulkan primitive schema (0.6.0+).
**Author:** Effie + Claude Opus 4.7
**Based on:** `S3DWrapper9/ShaderHunter9.{h,cpp}` (DX9) and `S3DWrapper10/ShaderHunter.{h,cpp}` (DX10/11 shared), plus `docs/SHADER_HUNTER_DESIGN.md`.
**Headline:** most of the mechanism is already there — the Vulkan layer already hashes every `VkShaderModule`, already dumps SPIR-V, already pins `(vsCrc, fsCrc, csCrc)` into each `PipelineInfo` at `CreateGraphicsPipelines` / `CreateComputePipelines`, and already hooks every `CmdDraw*` variant. The ShaderHunterVK module is mostly a thin front-end on top.

---

## 1. Feature inventory

For each capability, cite DX9 file:line and DX11 file:line. Every DX11 feature was ported into DX9 at 0.5.0 (task #53 + #86), so parity is close to total.

| Capability | DX11 (S3DWrapper10/ShaderHunter.cpp) | DX9 (S3DWrapper9/ShaderHunter9.cpp) | Notes |
|---|---|---|---|
| Fast-path gate (atomic `g_active`) | line 50, `IsActive()` at 174 | line 46, `HunterIsActive()` at 149 | identical model |
| `NoteCreated` records bytecode + analyser result | 179–198 | 151–163 | DX11 keeps `ShaderAnalysis11Result`; DX9 keeps just the bytecode blob |
| `NoteDraw` bumps per-frame draw set + per-CRC draw count | 200–234 | 165–193 | DX9 keyed on `(crc, stage)`, same shape as DX11 |
| `ShouldSkipDraw` with atomic hidden CRC + 2 Hz flash | 236–267 | 195–218 | `kFlashPeriod = 30`, `kFlashHidden = 15` — identical both paths |
| `FrameEnd` rebuilds sorted cycle, advances flash counter | 269–325 | 220–247 | DX11 also logs `[hunt] frame-end: notedDraws=...` diagnostic |
| `OnToggleHunt` / `OnCyclePrev` / `OnCycleNext` | 327–413 | 249–321 | identical semantics; DX11 logs via `DDILog`, DX9 via its own `HLog` |
| Numpad 3 capture + authoring-skeleton report | 512–725 | 392–498 | DX11 emits `<ShaderPatch>` + iZ3D `<Mono>` + matrix hints; DX9 emits iZ3D `<Mono>` only |
| Numpad 4 `OnMonoCurrent` with toggle-remove semantics | 447–510 | 336–390 | writes `UserProfile.xml`; persistent across restart |
| Numpad 5 `OnToggleGranularity` (CRC vs Draw) | 434–445 | 323–334 | atomic `s_granularity` |
| Sub-draw hunt (per-CRC draw index) | `s_currentDrawIdx` 119, cycle at 262 | `s_currentDrawIdx` 82, cycle at 213 | uses atomic counter bumped in `NoteDraw`, snapshotted in `FrameEnd` |
| `ShouldCaptureFingerprint` / `StoreCurrentDrawFingerprint` | 415–432 | **not present** | DX11-only in 0.5.0. See task #106 for DX9 parity. |
| Save-toast (OSD 2 s pulse after capture / mono) | `s_flashDeadline` 130, 712–724 | `s_flashDeadline` 87, 485–497 | parity |
| `GetState` POD snapshot for OSD | 727–757 | 500–529 | parity |
| Runtime `BaseProfile.xml` + `UserProfile.xml` reload (Ctrl+F5) | lives in `S3DWrapperD3D10.cpp`, not ShaderHunter.cpp | 539–576 (`RequestProfileReload` / `MaybeReloadProfileBetweenFrames`) | a bolt-on next to Hunter but not strictly a Hunter feature |

The 0.5.0 DX9 port dropped exactly one DX11 feature: the `ShouldCaptureFingerprint` / `StoreCurrentDrawFingerprint` sub-draw `<When TextureCRC="..."/>` filter. It's still a pending task for DX9 (#106); Vulkan can ship without it on day one.

---

## 2. Hotkey + OSD surface

Shipped hotkey wiring (Numpad codes from `docs/SHADER_HUNTER_DESIGN.md:21-37`):

| Hotkey | Function | DX11 handler | DX9 handler |
|---|---|---|---|
| Numpad 0 | Toggle hunt mode | `OnToggleHunt` | `HunterOnToggle` |
| Numpad 1 | Prev CRC (or prev draw of CRC in Draw mode) | `OnCyclePrev` | `HunterOnCyclePrev` |
| Numpad 2 | Next CRC (or next draw of CRC in Draw mode) | `OnCycleNext` | `HunterOnCycleNext` |
| Numpad 3 | Capture current to `wiz3D_Shaders/<Game>/Hunter/<CRC>_<stage>_<ts>.txt` | `OnCapture` | `HunterOnCapture` |
| Numpad 4 | Mono-force + persist to `UserProfile.xml` (toggle-remove on second press) | `OnMonoCurrent` | `HunterOnMonoCurrent` |
| Numpad 5 | Toggle CRC-level ↔ Draw-level granularity | `OnToggleGranularity` | `HunterOnToggleGranularity` |
| Ctrl+F5 | Runtime `BaseProfile.xml` + `UserProfile.xml` reload | in `S3DWrapperD3D10.cpp` | `RequestProfileReload` |

Wiring is through function-pointer fields on `gInfo` set at DLL-attach time. Grep hits:

- `S3DWrapper10/S3DWrapperD3D10.cpp:77-82` — six assignments to `gInfo.HuntToggleHandler` through `gInfo.HuntToggleGranularityHandler`.
- `S3DWrapper9/S3DWrapperD3D9.cpp:117-122` — mirror.

The `KeyboardHook` module in `S3DAPI` calls these function pointers on the hotkey event. Vulkan just needs equivalent wiring in `S3DWrapperVK/Layer.cpp` (or `S3DWrapperVK.cpp`) at layer-attach time.

**OSD integration is loose.** `OSDRenderer.cpp:646-707` polls `ShaderHunter::IsActive()` + `ShaderHunter::GetState()` and renders accordingly. `OSDRenderer9.cpp:403` is identical. Hunter publishes a POD snapshot (`State` / `HunterState`); OSD reads it. No shared mutex held across GDI. Vulkan OSD (`OSDRendererVK.cpp`) will follow the same pattern — one function to query, render on top of it.

OSD state fields (from the `State` struct, DX11 header lines 137–156):

```
active          — hunt mode on
hiddenCRC       — currently hidden CRC (0 = none)
hiddenStage     — VS or PS
drawsForHidden  — how many draws of hiddenCRC this frame
cycleIdx        — 1-based position in cycle (0 = none)
cycleSize       — total CRCs in last frame's cycle
drawGranularity — true in Draw mode (Numpad 5)
drawCycleIdx    — 1-based "which draw of selected CRC"
drawCycleSize   — total draws of the selected CRC last frame
flashDeadline   — non-zero means render toast until this GetTickCount64
flashLeaf[128]  — ASCII basename of last capture (or mono toast text)
```

---

## 3. Shader interception model

**DX11 model** (ShaderHunter.cpp lines 179–198, called from `Device11Proxy.cpp:582`):
1. `Device11Proxy::CreateVertexShader` / `CreatePixelShader` runs the Feature engine analyser, computes a CRC32 of the DXBC, calls `NoteCreated(crc, stage, info)`. The analyser result is captured by value; its `bytecode` field is a `shared_ptr<vector<BYTE>>` so the capture-report path can disassemble on demand without re-copying.
2. `Context11Proxy::Set{V,P}Shader` stashes the current shader's CRC on the context object (`_huntVS`, `_huntPS`). Shader identity-at-bind differs from identity-at-create only in that the context has to look up the wrapper → CRC via Device11Proxy's `shaderProjections` map (which Device11Proxy filled at `AnalyzeAndCreate`).
3. `Context11Proxy::ApplyFeatures` entry calls `NoteDraw(_huntVS, _huntPS)` then `ShouldSkipDraw`; if true, the context records a no-op closure instead of the real draw closure, symmetric across both eyes so replay stays in sync (SHADER_HUNTER_DESIGN.md:141-144).

**Vulkan equivalent is already most of the way there:**
- `vkCreateShaderModule` hook (`S3DWrapperVK/Pipelines.cpp` — `CompositeCompute.cpp:200` only creates layer-internal modules; the game-facing hook is in Pipelines.cpp at `Crc32(pCreateInfo->pCode, pCreateInfo->codeSize)` lines 178 and 199 and 211) already computes CRC32 of SPIR-V bytecode and stores it in `ShaderModuleInfo.crc` (Layer.h:394).
- `vkCreateGraphicsPipelines` (Pipelines.cpp:856) and `vkCreateComputePipelines` (Pipelines.cpp:944) propagate the per-stage module CRCs into `PipelineInfo.vsCrc` / `.fsCrc` / `.csCrc` (Layer.h:439–440).
- `vkCmdBindPipeline` hook (CommandBuffer.cpp:1085) already knows which `PipelineInfo` is active — it just needs to stash `(vsCrc, fsCrc)` onto a per-command-buffer state slot.
- Every `CmdDraw*` variant (CommandBuffer.cpp:1573, 1662, 1678, 1687, 1714, 1724, 1735, 1751, 1769) is already a wiz3D hook — a clean spot to call `NoteDraw` + `ShouldSkipDraw`.

**Shader identity difference vs DX11.** In DX11 a shader is bound by its D3D11 interface pointer; in Vulkan a shader lives inside a *pipeline*, bound by a `VkPipeline` handle. That's a feature, not a bug for Hunter — we already have `(vsCrc, fsCrc)` resolved at pipeline-create time, so `CmdBindPipeline` is cheaper than DX11 (one lookup, not two). The one DX11 wrinkle that disappears: no need to track Set*Shader binding stage separately, since the pipeline bundles it.

**CRC input.** `Crc32(pCreateInfo->pCode, pCreateInfo->codeSize)` over the raw SPIR-V words (Pipelines.cpp:178). This is the same CRC32 polynomial used in DX9 / DX10 / DX11 wiz3D paths, so cross-API shader lists (and future wiz3D-wide fix libraries) stay comparable in principle. Note: SPIR-V has no equivalent to DXBC's compiler-header-strip problem (DXBC embeds a creation timestamp that reshade-crc32 strips). SPIR-V is nominally deterministic as long as the game recompiles the same way — but driver-side pipeline caching plus app-side shuffling of entry-point name, OpName debug strings, and OpSource debug info can all perturb the hash. Document this as a known limitation; if it bites, add an optional "strip debug info before hashing" path parallel to ReShade's DXBC header strip (task #21 is the DX11 analogue).

---

## 4. Draw hunt vs sub-draw hunt (Numpad 5)

"A draw within a CRC" is a per-frame ordinal — the N-th time this frame that the selected CRC gets bound-and-drawn. Implementation (both DX11 and DX9, see the identical `s_currentDrawIdx` logic at ShaderHunter.cpp:200–234 / ShaderHunter9.cpp:165–193):

1. `NoteDraw`, on every draw: if the currently-hidden CRC matches either bound shader, `s_currentDrawIdx.fetch_add(1)` (atomic, acq_rel). This is the per-draw index.
2. `ShouldSkipDraw`, on every draw: when granularity is Draw, compare `s_currentDrawIdx.load()` to `s_drawCycleIdx` (1-based target set by Numpad 1/2). Only flash if they match.
3. `FrameEnd`: `s_drawCycleSize = s_currentDrawIdx.exchange(0)`. Next frame's Numpad 1/2 wraps against this snapshot.

Deferred flush: not needed; everything settles in the next frame. DX11 explicitly scopes out deferred contexts (SHADER_HUNTER_DESIGN.md:146-147). Vulkan secondary command buffers are conceptually similar — defer their support to a follow-up (see §8).

---

## 5. State lifetime

All ShaderHunter state is **per-process, in-memory**. No serialization:

- `s_known`, `s_drewThisFrame`, `s_drawCountForFrame`, `s_cycle`, `s_cycleIdx`, `s_hidden`, `s_flashFrame`, `s_granularity`, `s_currentDrawIdx`, `s_drawCycleIdx`, `s_drawCycleSize` — all static namespace-level, cleared at process exit.
- `s_flashDeadline` + `s_flashLeaf` — same; just the UI pulse state.

**Persistence happens only through Numpad 4** (`OnMonoCurrent`): writes `<Mono>` entry to `UserProfile.xml` next to the game exe via `SaveMonoShaderCRCToUserProfile` (ShaderHunter.cpp:479 / ShaderHunter9.cpp:363). Removal via `RemoveMonoShaderCRCFromUserProfile` for the toggle-off case (0.5.0 addition). The capture report on Numpad 3 also persists to `wiz3D_Shaders/<Game>/Hunter/<CRC>_<stage>_<ts>.txt` but that's an authoring artefact, not reloaded.

**Sync model.** One `std::mutex s_lock` + three lock-free atomics:
- `std::atomic<bool> g_active` — the fast-path gate, relaxed load.
- `std::atomic<uint64_t> s_hidden` — hidden (crc, stage) key, acq_rel on writes, relaxed on hot-path reads. Promoted to atomic in 0.5.0 specifically so `ShouldSkipDraw` is lock-free.
- `std::atomic<uint32_t> s_flashFrame`, `s_currentDrawIdx`, `s_granularity` — all relaxed.

Hotkey handlers take the lock. `NoteDraw` takes the lock only when `g_active == true` AND we need to update the per-frame maps (which is every draw in hunt mode, but hunt mode is rare and short-lived in practice).

---

## 6. Dump format

**DX11** (ShaderHunter.cpp:569–699) emits:
- Header: `Shader CRC`, `Stage`, `Draws seen`
- Feature-engine summary: `SV_Position reg=oN`, matrix CB locations from `info.projection.matrixData.cb`
- `---- D3DDisassemble ----` section with full disassembled HLSL assembly
- Authoring entries A, B, C, D:
  - A: `<ShaderPatch CRC=".." Stage=".."><SkipStereo/></ShaderPatch>` (Akshay PR#31 shorthand)
  - B: iZ3D-native `<Mono><VertexShader CRC=".."/></Mono>` block
  - C: Projection-matrix hints with `<Matrices>` / `<Multiplier>` pointers
  - D: `<When TextureCRC=".."/>` sub-draw filter, when captured in Draw mode

**DX9** (ShaderHunter9.cpp:439–478) emits:
- Header: same shape
- `---- D3DXDisassembleShader ----` section (SM1-3 asm)
- One authoring entry: iZ3D `<Mono>` block only. DX9 doesn't have Akshay's PR#31 `<ShaderPatch>` system yet (task #87 — port DXBC-twin / SpriteDepth engine to DX9).

**Suitable for BaseProfile ShaderOverride round-trip?** Yes on DX11: entry A is the authoritative format. On DX9: not yet, but task #87 will close the gap.

**Vulkan should emit SPIR-V disassembly** (SPIRV-Cross or spirv-dis from SPIRV-Tools), plus the equivalent `<ShaderPatch>` skeleton — which doesn't yet exist as a Vulkan primitive but is the natural next step after Hunter lands.

---

## 7. Porting plan for Vulkan — staged

### Stage 1: MVP — "I can see which pipeline drew the broken effect"
**Scope.** `ShaderHunterVK.{h,cpp}` with these pieces:
- Public API: `IsActive`, `NoteDraw(vsCrc, fsCrc)`, `ShouldSkipDraw(vsCrc, fsCrc)`, `FrameEnd`, `OnToggleHunt`, `OnCyclePrev`, `OnCycleNext`.
- State: identical to DX9/DX11 (atomic `g_active`, mutex `s_lock`, atomic `s_hidden`, `s_cycle`, etc.).
- CRC-level granularity only; no draw-level.
- Wiring:
  - `CmdBindPipeline` (CommandBuffer.cpp:1085): stash `(vsCrc, fsCrc)` from `d->pipelines[pipeline]` onto a per-command-buffer state slot (needs a `CmdBufInfo` field; the layer already has per-cmdbuf state via `d->commandBuffers`, add `uint32_t huntVsCrc, huntFsCrc`).
  - Every `CmdDraw*` hook (CommandBuffer.cpp:1573…1769): at the top of the hook, `ShaderHunterVK::NoteDraw(cb->huntVsCrc, cb->huntFsCrc)` and `if (ShaderHunterVK::ShouldSkipDraw(...)) return;` — skipping the real `d->CmdDraw*()` call entirely. Order matters: NoteDraw first (bumps counter), then ShouldSkipDraw.
  - `vkQueuePresentKHR` end (Composite.cpp or wherever the layer does per-frame work): `ShaderHunterVK::FrameEnd()`.
  - Hotkeys: at device-create or layer-init, `gInfo.HuntToggleHandler = &ShaderHunterVK::OnToggleHunt`, etc. Verify `gInfo` is available in the layer — if not, provide a thin shim.

**Est.** ~400 lines new (ShaderHunterVK.cpp mirror of DX9 minus capture), ~20 lines edits per `CmdDraw*` hook (8 variants in CommandBuffer.cpp), ~10 lines edit in CmdBindPipeline, ~5 lines edit at frame-end call site, ~15 lines at layer-init for hotkey wiring. **Total: ~500 lines, one new file, five existing files edited.**

**Risks.** (a) The `d->commandBuffers` map might or might not exist as a lookup for per-cb state — need to verify. (b) FrameEnd placement: Vulkan has no `Present` on the device side; `vkQueuePresentKHR` is a device function but called infrequently with multiple swapchains. Pick the first swapchain's present or the `vkAcquireNextImageKHR` call as the per-frame tick. (c) Skipping `CmdDraw` is cleaner than DX11's record-a-no-op because Vulkan has no replay sweep per-eye in the DX11 sense — we just don't invoke the real function. But: FrameGen (NgxVK / FrameGenVK) re-replays command buffers, and if a hidden-draw was skipped only during capture but the FG replay does invoke it, the flash effect won't show in the generated frame. Acceptable; document as a known limitation.

### Stage 2: SPIR-V capture + authoring report
**Scope.** `ShaderHunterVK::NoteCreated(crc, stage, module, spvCode, codeBytes)` called from the existing `vkCreateShaderModule` path in Pipelines.cpp — retain the SPIR-V blob in a `shared_ptr<vector<uint32_t>>` keyed on CRC. `OnCapture` writes:
- `wiz3D_Shaders/<Game>/Hunter/<CRC>_<stage>_<ts>.txt` with:
  - Header: CRC, stage (VS/FS/CS/mesh/task), draws seen
  - Disassembly: via SPIRV-Tools `spv::Disassembler` (already vendored? check) or shell out to `spirv-dis.exe` sitting next to the DLL
  - Authoring skeleton: placeholder `<ShaderPatch>` block for the future Vulkan primitive system (0.6.0+)
  - Raw SPIR-V dump as `wiz3D_Shaders/<Game>/Hunter/<CRC>_<stage>_<ts>.spv` sibling file, so authors can run their own tools on it.

Note: Pipelines.cpp already does `DumpSpirv` under `VKDumpModifiedShaders`, writing `vk_<crc>_orig.spv` / `vk_<crc>_patched.spv` into `wiz3D_Shaders/<Game>/Dump`. Hunter capture complements this — it's the *selective* capture driven by hunt-mode cycling, not the dump-everything path.

**Est.** ~200 lines in ShaderHunterVK.cpp for capture; `NoteCreated` call-site addition is ~5 lines in Pipelines.cpp at the three CRC-computed sites (lines 178, 199, 211). **Total: ~210 lines.**

**Risks.** (a) SPIRV-Tools disassembler adds a dependency — lighter alternative: shell out to the bundled `spirv-dis.exe` (SDK runtime). (b) Long SPIR-V blobs on huge modern games (RayTracing-heavy UE5) could bloat `s_known` — add a size guard (e.g., skip retention for modules > 4 MB; configurable via `VKShaderHunterMaxBytes`).

### Stage 3: OSD integration
**Scope.** `OSDRendererVK.cpp` polls `ShaderHunterVK::IsActive()` + `GetState()` identical to DX11 OSDRenderer (lines 646–707). Render a two-line HUD block with the hunt state. Flash toast on `flashDeadline` non-zero.

**Est.** ~60 lines in OSDRendererVK.cpp, mirroring the DX11 block. **Total: ~60 lines, one file edit.**

**Risks.** The Vulkan compute OSD path writes to a format-agnostic scratch image already; hunt lines are just more text in the same stream. No new geometry.

### Stage 4: Sub-draw hunt (Numpad 5)
**Scope.** Add `s_granularity`, `s_currentDrawIdx`, `s_drawCycleIdx`, `s_drawCycleSize` atomics; add `OnToggleGranularity` handler. `NoteDraw` and `ShouldSkipDraw` gain the draw-level branch. Semantics identical to DX9/DX11.

**Est.** ~80 lines addition to ShaderHunterVK.cpp. **Total: ~80 lines.**

**Risks.** Per-draw counter is cheap but each `CmdDraw*` variant needs to hit the same `NoteDraw`; already covered by Stage 1. Fingerprint / `<When TextureCRC>` is deferred (DX9 still doesn't have it — not blocking).

### Stage 5: ShaderOverride loader
**Scope.** At `vkCreateShaderModule`, if the game's SPIR-V CRC matches a `<ShaderOverride CRC=".."/>` entry in `BaseProfile.xml` with inline SPIR-V (hex-encoded CDATA? separate .spv next to BaseProfile?), substitute the user's bytes for the game's. This is the Vulkan analogue of DX11's inline-CDATA ShaderOverride (task #51 completed).

**Est.** Large — 500+ lines across new ProfileVK schema, loader, substitution point, OSD acknowledgement. Depends on the Vulkan equivalent of `<ShaderPatch>` / `<ShaderOverride>` primitive design, which doesn't exist yet. **Strictly out of scope for the Hunter port; file as 0.6.0+ follow-up.**

---

## 8. Vulkan-specific challenges

1. **Shaders live in pipelines, not standalone.** Already solved by `PipelineInfo.{vsCrc,fsCrc,csCrc}` (Layer.h:439-440). One lookup at `CmdBindPipeline` time — cleaner than DX11.

2. **`VkPipelineCache` + precompiled pipelines.** Modern engines (UE5, Unity HDRP, id Tech 7) ship pre-warmed pipeline caches that let `vkCreateGraphicsPipelines` skip SPIR-V recompilation. The hook still fires with `pStages` pointing at the original `VkShaderModule` handles, so CRCs are still captured — but if the game ever uses `VK_EXT_shader_object` or `VK_KHR_maintenance5`'s inline SPIR-V on pipeline creation (bypassing `vkCreateShaderModule`), Hunter will miss those shaders. Layer.h:815 already hints at this (`"whose SPIR-V never reached CreateShaderModule"`). Mitigation: hash SPIR-V at pipeline-create time as a fallback; file as a follow-up task.

3. **Dynamic rendering vs render passes.** Irrelevant to Hunter — both paths still submit `CmdDraw*`, which is where we attach.

4. **Secondary command buffers (`VK_COMMAND_BUFFER_LEVEL_SECONDARY`).** **Already handled** (verified 2026-11-29). Each secondary gets its own `CmdState` in `d->cmdStates` (CommandBuffer.cpp:1024 marks `s->secondary = s->secondaryLevel = true` at allocation), every `Hook_CmdDraw*` resolves `State(d, cb)` to that secondary's state and calls HunterNoteDraw on the secondary's own `huntVsCrc`/`huntFsCrc`, and skipped draws are elided from both the real `d->CmdDraw*` call AND the Rec push — so the executed secondary has no record of them either. One residual limit: a secondary recorded while shader X was hidden, then re-executed later after cycling to Y, still omits the old draw. Workaround: toggle hunt off/on to invalidate. Acceptable.

5. **Pipeline derivatives + pipeline libraries (`VK_KHR_pipeline_library`).** A derivative pipeline inherits stages from a parent — but since we're hashing SPIR-V at module-create time and attaching CRCs to each `PipelineInfo` at `CreateGraphicsPipelines`, derivatives get their own `PipelineInfo` entry and their own cached CRCs, independent of the parent. No special handling.

6. **FrameGen (DLSS / FSR / FrameGenVK).** Not a Hunter concern (verified 2026-11-29). DLSS-G via Streamline sits above the layer (`FrameGenVK.cpp:6`) and generates intermediate frames from already-composed left+right frames. It does not re-record or re-dispatch the game's Op stream. The layer's Op stream drives right-eye replay within the same frame, where Hunter's skip was already symmetric. The earlier "inconsistent between native and FG frames" caveat was wrong — no code changes needed.

7. **Validation layer compatibility.** `VK_LAYER_wiz3D_stereo` already runs cleanly alongside `VK_LAYER_KHRONOS_validation` (PR #53 tests). Hunter only adds reads from `d->pipelines` + conditional `CmdDraw` suppression — nothing that touches validation state. No expected impact.

---

## 9. What NOT to port

- **DX11 ShaderAnalysis11Result and its DXBC-specific projection analyser** (Context11Proxy / Device11Proxy's PR#31 feature engine). SPIR-V's equivalent — projection matrix detection, position-chain analysis, screen-triangle recognition — already exists in the Vulkan layer as the FamilyVK / Pipelines.cpp patching machinery (lines 193–289), and it's expressed in different vocabulary (`posSet`, `posBinding`, `posOffset`, `posMask`, etc.). The DX11 `ShaderAnalysis11Result` isn't portable. Hunter's capture report on Vulkan should surface *Vulkan-shaped* state: `ShaderModuleInfo.{model, posUsesMatrix, posSet, posBinding, posOffset, posMask, selfShifted, ndcVaryings, fsCamera, ...}`. Reuse what Pipelines.cpp already prints via its `[spv]` / `[ndc]` / `[spv] position chain` log lines — formalise those as fields on the capture report.

- **D3DDisassemble / D3DXDisassembleShader call-outs.** SPIRV-Tools disassembler replaces both.

- **DX11's `<ShaderPatch>` shorthand with `<SkipStereo/>`.** Doesn't exist as a Vulkan primitive yet; no system to load it against. Emit an inert placeholder in the capture report pointing to the future primitive; don't try to make it live in 0.4.4.

- **DX9-specific `<Mono><VertexShader CRC=".."/></Mono>`.** iZ3D-native format; doesn't apply on Vulkan where there's no legacy fix library in that schema. Vulkan should emit a comment-only "mono-force skeleton" placeholder.

- **`ShouldCaptureFingerprint` / PS texture fingerprint hashes.** DX11-only; even DX9 skipped it. Don't build the `<When TextureCRC>` fingerprint path into the first Vulkan cut; file as a follow-up if Vulkan ever gets a `<When>` sub-filter in its primitive system.

- **The RSX / Decal / Glass / Tile / Velocity "twin" machinery under `ShaderModuleInfo`.** Those are *stereo-patching* twins, not hunt twins; Hunter neither creates nor needs them. It just reads `.crc` and (for authoring hints) a few booleans.

---

## Summary

The Vulkan port is small because 90% of the infrastructure already exists:
- SPIR-V CRC32 keying — done (Pipelines.cpp:178, 199, 211).
- Per-pipeline `(vsCrc, fsCrc, csCrc)` — done (PipelineInfo, Layer.h:439).
- Per-shader bytecode retention — done (SPIR-V stored for patching anyway).
- Hooked `CmdBindPipeline` + every `CmdDraw*` variant — done.
- Hotkey plumbing via `gInfo.HuntXxxHandler` function pointers — just needs wiring at layer-init.
- SPIR-V disassembly tool — SPIRV-Tools runtime or shell-out to `spirv-dis.exe`.

Estimated full port: **~850 lines of new code** across one new file (`S3DWrapperVK/ShaderHunterVK.{h,cpp}`, ~650 lines) and small edits to Pipelines.cpp (3 sites, ~15 lines), CommandBuffer.cpp (9 sites, ~30 lines), OSDRendererVK.cpp (~60 lines), S3DWrapperVK.cpp / Layer.cpp (~15 lines init wiring), and per-cmdbuf state struct (~10 lines). Stages 1–4 are the shippable ShaderHunter; Stage 5 (ShaderOverride loader) blocks on a Vulkan primitive system that doesn't yet exist and is explicitly 0.6.0+.

Recommend shipping Stages 1 + 3 as the 0.4.4 minimum (cycle + flash + OSD, no capture report yet), then 2 + 4 as the 0.5.0 completion. That matches the DX9 / DX11 rollout cadence and keeps each commit reviewable.
