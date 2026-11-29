#pragma once

#include <string_view>

#ifdef __ANDROID__
#include <android/trace.h>
#endif

namespace hyperround {

struct HookBackend {
    int (*hook)(void* target, void* replacement, void** original);
    int (*unhook)(void* target);
};

enum class InstallResult {
    Skipped,
    Failed,
    Installed,
};

InstallResult installHwuiHooks(const HookBackend& backend, std::string_view profileCache = {});
bool hwuiDiagnosticsEnabled();

class HwuiTraceSection {
public:
    explicit HwuiTraceSection(const char* name) {
#ifdef __ANDROID__
        active_ = hwuiDiagnosticsEnabled() && ATrace_isEnabled();
        if (active_) {
            ATrace_beginSection(name);
        }
#else
        (void)name;
#endif
    }

    ~HwuiTraceSection() {
#ifdef __ANDROID__
        if (active_) {
            ATrace_endSection();
        }
#endif
    }

    HwuiTraceSection(const HwuiTraceSection&) = delete;
    HwuiTraceSection& operator=(const HwuiTraceSection&) = delete;

private:
#ifdef __ANDROID__
    bool active_ = false;
#endif
};

} // namespace hyperround
