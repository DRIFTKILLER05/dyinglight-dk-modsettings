#pragma once
#include "common.h"

namespace dkms {

typedef bool(__cdecl* FsAddSourceFn)(const char* path, uint32_t flags);

// Called by dsound.dll proxy before DKMS_Start if it already hooked engine_x64_rwdi.dll's fs::add_source IAT.
void PakLoaderSetProxyAddSource(FsAddSourceFn origAddSource);

// Called from DKMS_Start: initializes config/discovery and installs fallback IAT hook if not using our dsound.dll proxy.
void PakLoaderInit();

// Called on every engine_x64_rwdi.dll -> fs::add_source(path, flags) call.
bool PakLoaderOnAddSource(const char* path, uint32_t flags, FsAddSourceFn origAddSource);

// Fallback trigger once game hooks are up (in case a third-party ASI loader loaded DK_ModSettings after Data3.pak).
void PakLoaderEnsureMountedAndRegisterUi();

#ifdef DKMS_DEV
// Dev test commands: queries live Chrome Engine 6 VFS (fs::get_source_name + fs::open/read) and dumps pak loader state.
void DevPakDump();
void DevPakCheckFile(const char* virtPath);
void DevPakToggle(int idx, int enableVal);
void DevPakMove(int idx, int newPos1Based);
void DevPakRescan();
#endif

}  // namespace dkms
