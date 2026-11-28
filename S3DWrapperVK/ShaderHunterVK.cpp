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
#include <windows.h>
#include <shlwapi.h>
#pragma comment(lib, "Shlwapi.lib")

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

// Stage-2 capture bytes, keyed on CRC alone (stage is unknown at
// vkCreateShaderModule time; the capture path derives it from the hidden
// key's stage field set at NoteDraw time).
std::unordered_map<uint32_t, std::shared_ptr<std::vector<uint8_t>>> s_spirvByCrc;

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

void HunterNoteSpirv(uint32_t crc, const void* spirv, uint32_t sizeBytes)
{
    if (!crc || !spirv || !sizeBytes) return;
    // 4 MiB size guard: ray-tracing-heavy UE5 modules can push past this;
    // skip retention there and let the capture report note the gap.
    if (sizeBytes > 4u * 1024u * 1024u) return;
    std::lock_guard<std::mutex> g(s_lock);
    if (s_spirvByCrc.count(crc)) return;  // first-seen wins; SPIR-V is content-addressed
    s_spirvByCrc[crc] = std::make_shared<std::vector<uint8_t>>(
        (const uint8_t*)spirv, (const uint8_t*)spirv + sizeBytes);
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

namespace {

// Game exe directory. Vulkan layers don't carry gInfo.DriverDirectory the way
// the DX wrappers do (layer-DLL path != game path when the loader injects us
// from a system dir), so we derive from the main exe module. Returns false
// if GetModuleFileName fails.
bool GameExeDir(wchar_t* out, size_t cap)
{
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return false;
    *(slash + 1) = L'\0';
    if (wcslen(path) + 1 > cap) return false;
    wcscpy_s(out, cap, path);
    return true;
}

// Game exe name without extension. "Blah\Game.exe" -> "Game". Falls back to
// "Game" on any failure so the capture path always writes somewhere.
void GameName(wchar_t* out, size_t cap)
{
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) { wcscpy_s(out, cap, L"Game"); return; }
    wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* leaf = slash ? slash + 1 : path;
    wcscpy_s(out, cap, leaf);
    wchar_t* dot = wcsrchr(out, L'.');
    if (dot) *dot = L'\0';
    if (out[0] == L'\0') wcscpy_s(out, cap, L"Game");
}

// Build the Hunter output directory, creating each level. Fallback to
// %LOCALAPPDATA%\wiz3D\Shaders\<Game>\Hunter if the game folder refuses writes
// (same policy as the layer's log OpenLog).
bool BuildHunterDir(wchar_t* out, size_t cap)
{
    wchar_t game[MAX_PATH];
    GameName(game, _countof(game));

    wchar_t dir[MAX_PATH];
    if (GameExeDir(dir, _countof(dir)))
    {
        wcscat_s(dir, L"wiz3D_Shaders");
        CreateDirectoryW(dir, nullptr);
        wcscat_s(dir, L"\\");
        wcscat_s(dir, game);
        if (CreateDirectoryW(dir, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
        {
            wcscat_s(dir, L"\\Hunter");
            if (CreateDirectoryW(dir, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
            {
                if (wcslen(dir) + 1 <= cap) { wcscpy_s(out, cap, dir); return true; }
            }
        }
    }

    // Fallback: LOCALAPPDATA.
    wchar_t local[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return false;
    wcscat_s(local, L"\\wiz3D");                        CreateDirectoryW(local, nullptr);
    wcscat_s(local, L"\\Shaders");                      CreateDirectoryW(local, nullptr);
    wcscat_s(local, L"\\"); wcscat_s(local, game);      CreateDirectoryW(local, nullptr);
    wcscat_s(local, L"\\Hunter");                       CreateDirectoryW(local, nullptr);
    if (wcslen(local) + 1 > cap) return false;
    wcscpy_s(out, cap, local);
    return true;
}

// Locate spirv-dis.exe. Tries %VULKAN_SDK%\Bin\ then PATH. Returns false if
// neither is accessible. The caller writes a "disassembly unavailable" note
// to the capture report when this fails.
bool FindSpirvDis(wchar_t* out, size_t cap)
{
    wchar_t sdk[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"VULKAN_SDK", sdk, MAX_PATH))
    {
        wchar_t p[MAX_PATH];
        _snwprintf_s(p, _countof(p), _TRUNCATE, L"%s\\Bin\\spirv-dis.exe", sdk);
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES)
        { if (wcslen(p) + 1 <= cap) { wcscpy_s(out, cap, p); return true; } }
    }
    // PATH search via SearchPath — returns needed length on short buffer.
    DWORD n = SearchPathW(nullptr, L"spirv-dis.exe", nullptr, (DWORD)cap, out, nullptr);
    return n != 0 && n < cap;
}

// Shell out to spirv-dis.exe to produce a text disassembly of the .spv file.
// Appends stdout to the already-open capture report. Returns true on success.
bool AppendSpirvDisassembly(FILE* fp, const wchar_t* spirvDis, const wchar_t* spvPath)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) return false;
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);

    wchar_t cmd[MAX_PATH * 3];
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\" --raw-id \"%s\"", spirvDis, spvPath);

    STARTUPINFOW si = {}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi = {};
    const BOOL ok = CreateProcessW(nullptr, cmd, nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writeEnd);
    if (!ok) { CloseHandle(readEnd); return false; }

    char buf[4096];
    DWORD got = 0;
    while (ReadFile(readEnd, buf, sizeof(buf), &got, nullptr) && got)
        fwrite(buf, 1, got, fp);
    CloseHandle(readEnd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

}  // anon namespace

void HunterOnCapture()
{
    if (!PathIsOn()) { HLog("[hunt-vk] capture: hunt mode is off (Numpad 0 to enter)\n"); return; }

    CrcStageKey hidden;
    std::shared_ptr<std::vector<uint8_t>> spirv;
    uint32_t drawsSeen = 0;
    {
        std::lock_guard<std::mutex> g(s_lock);
        // Auto-pick first cycle entry if nothing is hunted yet (mirrors DX9/DX11).
        CrcStageKey cur = s_hidden.load(std::memory_order_relaxed);
        if (!cur && !s_cycle.empty())
        {
            s_cycleIdx = 0;
            cur = s_cycle[0];
            s_hidden.store(cur, std::memory_order_release);
        }
        hidden = cur;
        if (!hidden) { HLog("[hunt-vk] capture: nothing hidden and no draws seen yet\n"); return; }
        const uint32_t crc = (uint32_t)(hidden >> 1);
        auto it = s_spirvByCrc.find(crc);
        if (it != s_spirvByCrc.end()) spirv = it->second;
        auto dit = s_drawCountForFrame.find(hidden);
        if (dit != s_drawCountForFrame.end()) drawsSeen = dit->second;
    }

    const uint32_t crc   = (uint32_t)(hidden >> 1);
    const HuntStage stg  = (HuntStage)(hidden & 1);
    const wchar_t* stgW  = (stg == HuntStage::VS ? L"VS" : L"FS");
    const char*    stgA  = (stg == HuntStage::VS ? "VS" : "FS");

    wchar_t dir[MAX_PATH];
    if (!BuildHunterDir(dir, _countof(dir)))
    {
        HLog("[hunt-vk] capture: no writable Hunter directory (neither game folder nor %%LOCALAPPDATA%%)\n");
        return;
    }

    SYSTEMTIME now; GetLocalTime(&now);
    wchar_t spvPath[MAX_PATH], txtPath[MAX_PATH];
    _snwprintf_s(spvPath, _countof(spvPath), _TRUNCATE,
                 L"%s\\0x%08X_%s_%04u%02u%02u_%02u%02u%02u.spv",
                 dir, crc, stgW,
                 now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    _snwprintf_s(txtPath, _countof(txtPath), _TRUNCATE,
                 L"%s\\0x%08X_%s_%04u%02u%02u_%02u%02u%02u.txt",
                 dir, crc, stgW,
                 now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);

    // Write raw SPIR-V (if we have it).
    bool spvWritten = false;
    if (spirv && !spirv->empty())
    {
        FILE* bp = _wfopen(spvPath, L"wb");
        if (bp)
        {
            fwrite(spirv->data(), 1, spirv->size(), bp);
            fclose(bp);
            spvWritten = true;
        }
    }

    // Write human-readable report.
    FILE* fp = _wfopen(txtPath, L"w");
    if (!fp) { HLog("[hunt-vk] capture: fopen .txt failed\n"); return; }

    fprintf(fp, "Shader CRC:   0x%08X\n", crc);
    fprintf(fp, "Stage:        %s\n", stgA);
    fprintf(fp, "Draws seen:   %u (this frame)\n", drawsSeen);
    fprintf(fp, "API:          Vulkan (SPIR-V)\n");
    if (spvWritten) fprintf(fp, "SPIR-V file:  %ls\n\n", PathFindFileNameW(spvPath));
    else           fprintf(fp, "SPIR-V file:  <not retained -- module exceeded 4 MiB size guard>\n\n");

    if (spvWritten)
    {
        wchar_t disPath[MAX_PATH];
        if (FindSpirvDis(disPath, _countof(disPath)))
        {
            fprintf(fp, "---- spirv-dis disassembly ----\n");
            fflush(fp);
            if (!AppendSpirvDisassembly(fp, disPath, spvPath))
                fprintf(fp, "(spirv-dis.exe launch failed; the .spv file is next to this report)\n");
            fprintf(fp, "\n");
        }
        else
        {
            fprintf(fp, "spirv-dis.exe not found (set %%VULKAN_SDK%% or add it to PATH).\n");
            fprintf(fp, "The raw SPIR-V is in the .spv file next to this report; feed it to\n");
            fprintf(fp, "spirv-dis / spirv-cross / your SPIR-V tool of choice.\n\n");
        }
    }

    // Authoring skeleton. The Vulkan primitive schema doesn't exist yet
    // (Stage 5 / 0.6.0+) -- when it does, this is where the <ShaderPatch>
    // skeleton will land. For now, note the CRC + stage so the author can
    // write a profile entry by hand once the schema is in.
    fprintf(fp, "---- Authoring skeleton (Vulkan primitives land in 0.6.0+) ----\n");
    fprintf(fp, "  <!-- When wiz3D ships <ShaderPatch> for Vulkan, you'll be able to say: -->\n");
    fprintf(fp, "  <!-- <ShaderPatch CRC=\"0x%08X\" Stage=\"%s\"><SkipStereo/></ShaderPatch> -->\n", crc, stgA);
    fprintf(fp, "\n");
    fprintf(fp, "  CRC   = 0x%08X\n", crc);
    fprintf(fp, "  Stage = %s  (VS = vertex, FS = fragment)\n", stgA);

    fclose(fp);

    HLog("[hunt-vk] captured CRC=0x%08X stage=%s to %ls\n", crc, stgA, txtPath);

    // Save-toast: brief leaf-name hint in the OSD strip.
    const wchar_t* leafW = PathFindFileNameW(txtPath);
    char leafA[128] = {};
    WideCharToMultiByte(CP_ACP, 0, leafW, -1, leafA, (int)sizeof(leafA) - 1, nullptr, nullptr);
    std::lock_guard<std::mutex> g(s_lock);
    s_flashDeadline = (uint64_t)GetTickCount64() + 2500;
    strncpy_s(s_flashLeaf, leafA, _TRUNCATE);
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
