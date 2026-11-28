#pragma once

#include <cstdint>

#include "hwui_hooks.h"
#include "hwui_profile.h"

namespace hyperround {

InstallResult installMaterialBloomHook(const HookBackend& backend, const HwuiProfile& profile);

} // namespace hyperround
