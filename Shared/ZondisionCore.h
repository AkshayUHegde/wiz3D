// Shared/ZondisionCore.h
//
// Self-contained Zondision-output helper for proxies that don't depend on
// S3DAPI.dll (AmdQbProxy, NvDirectMode backends). Mirrors S3DAPI/Zondision.h
// but without the gInfo-reading convenience wrappers -- the caller passes the
// selected OutputMode and the current StereoActive flag directly.
//
// The Zondision display's own driver weaves the on-screen image through the
// 3DS SDK (ZimoAdapter.dll -> 3DS_SDK.dll). The proxy just produces a normal
// Half-SBS screen output and tells the SDK "3D on"; the SDK's weaving does
// the rest. If any step of the SDK path fails (DLL missing, no Zondision
// display, Start failed), the proxy still produces stereo on screen -- the
// output just isn't woven on the Zondision display.
//
// Every wrapper that produces a Half-SBS screen output can share this:
//   - include Shared/ZondisionCore.h
//   - add Shared/ZondisionCore.cpp to its vcxproj
//   - call wiz3d::ZondisionCore_Tick(outputMode, stereoActive) once per
//     present, where outputMode is the proxy's current OutputMode id
//     (OUTMODE_ZONDISION == 13, Shared/OutputModeNames.h)
//   - call wiz3d::ZondisionCore_Shutdown() once at DLL detach
//
// The same process may load several wrappers that each compile their own
// ZondisionCore (different DLLs each hold their own static state). That's
// fine because they all target the same singleton ZimoAdapter.dll in the
// game directory; each DLL's state tracks its own Set3D-on counter so a
// transient teardown in one wrapper doesn't desync another's view.

#pragma once

namespace wiz3d {

// Returns true if the Zondision SDK session is up and 3D-enabled. First call
// lazy-loads ZimoAdapter.dll (expected next to the proxy DLL) and starts a
// session. outputMode must equal OUTMODE_ZONDISION (13) for the tick to do
// anything; any other value short-circuits to false.
bool ZondisionCore_Tick(unsigned outputMode, bool stereoActive);

// Stops the SDK session + unloads ZimoAdapter.dll. Idempotent. Safe to call
// without ZondisionCore_Tick() ever having run.
void ZondisionCore_Shutdown();

} // namespace wiz3d
