#pragma once
#include "common.h"

namespace dkms {

// Scans <GameDir>\DK_ModSettings\*.ini for drop-in declarative mod settings files.
// Safe to call at startup and whenever the Mod Settings panel opens (fast no-op when unchanged on disk).
// Never overrides a mod ID already registered natively via the C ABI (DKMS_GetAPI).
void IniModsReload();

}  // namespace dkms
