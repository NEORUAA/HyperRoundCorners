#pragma once

#include "hwui_hooks.h"
#include "hwui_profile.h"

#include <cstdint>

namespace hyperround {

InstallResult installGlassNormalHooks(const HookBackend& backend, const HwuiProfile& profile);

} // namespace hyperround
