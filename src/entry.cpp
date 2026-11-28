#include "hwui_hooks.h"

#include <sys/types.h>

#include "zygisk.hpp"
#include "zygisk_next_api.h"

#include <android/log.h>
#include <dobby.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>

namespace {

constexpr char kLogTag[] = "HyperRoundCorners";

int installDobbyHook(void* target, void* replacement, void** original) {
    const auto pageSize = static_cast<uintptr_t>(getpagesize());
    const auto address = reinterpret_cast<uintptr_t>(target);
    const auto pageOffset = address % pageSize;
    const size_t span = pageSize - pageOffset < 32 ? pageSize * 2 : pageSize;
    auto* page = reinterpret_cast<void*>(address - pageOffset);

    // Dobby's POSIX code writer assumes mprotect succeeds. Check the target's
    // page before handing it to Dobby in this freshly forked app process.
    if (mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return -errno;
    }
    uint64_t originalEntry;
    std::memcpy(&originalEntry, target, sizeof(originalEntry));
    const int result = DobbyHook(target, replacement, original);
    const bool patched = std::memcmp(&originalEntry, target, sizeof(originalEntry)) != 0;
    if (mprotect(page, span, PROT_READ | PROT_EXEC) != 0) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "Could not restore HWUI page protection (%d)", errno);
    }
    if (result != 0 || !*original || !patched) {
        return result != 0 ? result : -EIO;
    }
    return 0;
}

class GlobalCornersModule final : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api* api, JNIEnv* env) override {
        api_ = api;
        env_ = env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs* args) override {
        // Zygisk Next decides whether to inject for the active denylist policy.
        // Its unmount-only mode still loads modules in listed applications.
        if (args->is_child_zygote && *args->is_child_zygote) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        const auto result = hyperround::installHwuiHooks({installDobbyHook, DobbyDestroy});
        if (result == hyperround::InstallResult::Skipped) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
        } else if (result == hyperround::InstallResult::Installed &&
                   hyperround::hwuiDiagnosticsEnabled() && args->nice_name) {
            const char* name = env_->GetStringUTFChars(args->nice_name, nullptr);
            if (name) {
                __android_log_print(ANDROID_LOG_DEBUG, kLogTag, "Installed Zygisk HWUI hooks in %s", name);
                env_->ReleaseStringUTFChars(args->nice_name, name);
            } else if (env_->ExceptionCheck()) {
                env_->ExceptionClear();
            }
        }
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs*) override {
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api* api_ = nullptr;
    JNIEnv* env_ = nullptr;
};

hyperround::HookBackend hyosBackend;

void onHyosAppSpecialized(const ZnHyosAppSpecializeArgs* args) {
    const auto result = hyperround::installHwuiHooks(hyosBackend);
    if (result == hyperround::InstallResult::Installed && hyperround::hwuiDiagnosticsEnabled()) {
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                            "Installed HyOS HWUI hooks in %s", args->process_name);
    }
}

void onZnLoaded(void*, const ZygiskNextAPI* api) {
    if (!api || !api->getRuntime || !api->inlineHook || !api->inlineUnhook) {
        return;
    }
    const auto* runtime = api->getRuntime();
    if (!runtime || runtime->type != ZN_RUNTIME_HYOS ||
        runtime->api_version < ZYGISK_NEXT_HYOS_API_VERSION || !runtime->registerModule) {
        return;
    }
    // Register a child callback without modifying rendering code in the spawner.
    hyosBackend = {api->inlineHook, api->inlineUnhook};
    static constexpr ZygiskNextHyosModule module{ZYGISK_NEXT_HYOS_API_VERSION, onHyosAppSpecialized};
    if (runtime->registerModule(&module) != ZN_SUCCESS) {
        __android_log_write(ANDROID_LOG_WARN, kLogTag, "HyOS child callback registration failed");
    }
}

} // namespace

REGISTER_ZYGISK_MODULE(GlobalCornersModule)

extern "C" {
ZygiskNextModule zn_module{ZYGISK_NEXT_API_VERSION, onZnLoaded};
}
