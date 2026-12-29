#pragma once
#include "common.h"

namespace dkms {
#ifdef DKMS_DEV
void DevInit();
void DevTickUpdate();
bool DevEnabled();
#else
inline void DevInit() {}
inline void DevTickUpdate() {}
inline bool DevEnabled() { return false; }
#endif
}  // namespace dkms
