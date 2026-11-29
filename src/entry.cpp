#include "hwui_hooks.h"

#include <sys/types.h>

#include "zygisk.hpp"
#include "zygisk_next_api.h"

#include <android/log.h>
#include <dlfcn.h>
#include <dobby.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace {

constexpr char kLogTag[] = "HyperRoundCorners";
constexpr char kScopeFile[] = "scope.conf";
constexpr char kSystemPackagesFile[] = "system-packages.list";
constexpr char kHwuiCacheFile[] = "hwui-profile.cache";
constexpr char kDefaultModuleDir[] = "/data/adb/modules/hyperroundcorners";
constexpr size_t kMaxScopeBytes = 16 * 1024;
constexpr size_t kMaxSystemPackageBytes = 128 * 1024;
constexpr size_t kMaxHwuiCacheBytes = 4 * 1024;

std::string readConfig(int directory, const char* name, size_t limit) {
    const int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return {};
    }

    std::string config;
    struct stat info{};
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
        info.st_size > 0 && info.st_size <= static_cast<off_t>(limit)) {
        config.resize(static_cast<size_t>(info.st_size));
        size_t offset = 0;
        while (offset < config.size()) {
            const auto count = read(fd, config.data() + offset, config.size() - offset);
            if (count > 0) {
                offset += static_cast<size_t>(count);
            } else if (count == 0 || errno != EINTR) {
                config.clear();
                break;
            }
        }
    }
    close(fd);
    return config;
}

std::string_view nextField(std::string_view& text, char separator) {
    const auto end = text.find(separator);
    const auto field = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    return field;
}

bool containsField(std::string_view text, char separator, std::string_view field) {
    while (!text.empty()) {
        if (nextField(text, separator) == field) {
            return true;
        }
    }
    return false;
}

enum class ScopeMatch {
    Excluded,
    Included,
    SystemPackage,
};

ScopeMatch matchScope(std::string_view config, std::string_view package) {
    if (config.starts_with("\xef\xbb\xbf")) {
        config.remove_prefix(3);
    }
    bool whitelist = true;
    bool excluded = false;
    bool included = false;
    std::string_view rules = "system,xiaomi,miui";
    while (!config.empty()) {
        auto line = nextField(config, '\n');
        constexpr std::string_view whitespace = " \t\r";
        const auto start = line.find_first_not_of(whitespace);
        if (start == std::string_view::npos) {
            continue;
        }
        line = line.substr(start, line.find_last_not_of(whitespace) - start + 1);
        const auto key = nextField(line, '=');
        if (key == "mode") {
            whitelist = line != "exclude";
        } else if (key == "rules") {
            rules = line;
        } else if (key == "exclude" && !package.empty()) {
            excluded |= line == package;
        } else if (key == "include" && !package.empty()) {
            included |= line == package;
        }
    }

    if (!whitelist) {
        return excluded ? ScopeMatch::Excluded : ScopeMatch::Included;
    }
    if (package.empty()) {
        return ScopeMatch::Excluded;
    }
    if (included ||
        (package.starts_with("com.xiaomi.") && containsField(rules, ',', "xiaomi")) ||
        (package.starts_with("com.miui.") && containsField(rules, ',', "miui"))) {
        return ScopeMatch::Included;
    }
    return containsField(rules, ',', "system") ? ScopeMatch::SystemPackage : ScopeMatch::Excluded;
}

bool permitsScope(ScopeMatch scope, std::string_view package, std::string_view systemPackages) {
    return scope == ScopeMatch::Included ||
           (scope == ScopeMatch::SystemPackage && containsField(systemPackages, '\n', package));
}

bool hasSystemPartition(std::string_view seInfo) {
    // PackageManager adds the system partition to the trusted specialization label.
    nextField(seInfo, ':'); // Skip the base SELinux label.
    while (!seInfo.empty()) {
        const auto field = nextField(seInfo, ':');
        if (field == "complete") {
            break;
        }
        if (field == "partition=system" || field == "partition=system_ext" ||
            field == "partition=product" || field == "partition=vendor" ||
            field == "partition=odm" || field == "partition=oem") {
            return true;
        }
    }
    return false;
}

std::string readJavaString(JNIEnv* env, jstring value) {
    if (!value) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (!chars) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return {};
    }
    std::string result(chars);
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

std::string appPackage(JNIEnv* env, const zygisk::AppSpecializeArgs& args) {
    // The app data directory identifies packages with custom process names.
    auto package = readJavaString(env, args.app_data_dir);
    const auto separator = package.rfind('/');
    if (separator != std::string::npos && separator + 1 < package.size()) {
        package.erase(0, separator + 1);
        return package;
    }
    package = readJavaString(env, args.nice_name);
    if (const auto colon = package.find(':'); colon != std::string::npos) {
        package.resize(colon);
    }
    return package;
}

bool prepareZygiskScope(zygisk::Api* api, JNIEnv* env, const zygisk::AppSpecializeArgs& args,
                        std::string& hwuiCache) {
    const auto package = appPackage(env, args);
    const int directory = api->getModuleDir();
    if (directory < 0) {
        const auto match = matchScope({}, package);
        if (match == ScopeMatch::SystemPackage) {
            return hasSystemPartition(readJavaString(env, args.se_info));
        }
        return permitsScope(match, package, {});
    }
    const auto config = readConfig(directory, kScopeFile, kMaxScopeBytes);
    const auto match = matchScope(config, package);
    const auto systemPackages = match == ScopeMatch::SystemPackage
        ? readConfig(directory, kSystemPackagesFile, kMaxSystemPackageBytes) : std::string{};
    const bool permitted = match == ScopeMatch::SystemPackage && systemPackages.empty()
        ? hasSystemPartition(readJavaString(env, args.se_info))
        : permitsScope(match, package, systemPackages);
    if (permitted) {
        hwuiCache = readConfig(directory, kHwuiCacheFile, kMaxHwuiCacheBytes);
    }
    close(directory);
    return permitted;
}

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
        std::string hwuiCache;
        if ((args->is_child_zygote && *args->is_child_zygote) ||
            !prepareZygiskScope(api_, env_, *args, hwuiCache)) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        const auto result = hyperround::installHwuiHooks({installDobbyHook, DobbyDestroy}, hwuiCache);
        if (result == hyperround::InstallResult::Skipped) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
        } else if (result == hyperround::InstallResult::Installed &&
                   hyperround::hwuiDiagnosticsEnabled() && args->nice_name) {
            const auto name = readJavaString(env_, args->nice_name);
            if (!name.empty()) {
                __android_log_print(ANDROID_LOG_DEBUG, kLogTag, "Installed Zygisk HWUI hooks in %s",
                                    name.c_str());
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
std::string hyosScope;
std::string hyosSystemPackages;
std::string hyosHwuiCache;

int openHyosModuleDir(const void* moduleAddress) {
    Dl_info info{};
    if (dladdr(moduleAddress, &info) != 0 && info.dli_fname) {
        const std::string_view path(info.dli_fname);
        const auto suffix = path.rfind("/zygisk/");
        if (suffix != std::string_view::npos && path.starts_with('/')) {
            const std::string moduleDir(path.substr(0, suffix));
            const int directory = open(moduleDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (directory >= 0) {
                return directory;
            }
            __android_log_print(ANDROID_LOG_WARN, kLogTag,
                                "Could not open derived HyOS module directory (%d); trying fallback",
                                errno);
        } else {
            __android_log_write(ANDROID_LOG_WARN, kLogTag,
                                "Could not derive HyOS module directory from library path; trying fallback");
        }
    } else {
        __android_log_write(ANDROID_LOG_WARN, kLogTag,
                            "Could not resolve HyOS module library path; trying fallback");
    }
    const int fallback = open(kDefaultModuleDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fallback < 0) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "Could not open fallback HyOS module directory (%d)", errno);
    }
    return fallback;
}

void loadHyosScope(const void* moduleAddress) {
    const int directory = openHyosModuleDir(moduleAddress);
    if (directory < 0) {
        return;
    }
    hyosScope = readConfig(directory, kScopeFile, kMaxScopeBytes);
    hyosSystemPackages = readConfig(directory, kSystemPackagesFile, kMaxSystemPackageBytes);
    hyosHwuiCache = readConfig(directory, kHwuiCacheFile, kMaxHwuiCacheBytes);
    close(directory);
}

void onHyosAppSpecialized(const ZnHyosAppSpecializeArgs* args) {
    if (!args) {
        return;
    }
    const std::string_view package = args->package_name ? args->package_name : "";
    const auto match = matchScope(hyosScope, package);
    const bool permits = match == ScopeMatch::SystemPackage && hyosSystemPackages.empty()
        ? args->se_info && hasSystemPartition(args->se_info)
        : permitsScope(match, package, hyosSystemPackages);
    if (!permits) {
        return;
    }
    const auto result = hyperround::installHwuiHooks(hyosBackend, hyosHwuiCache);
    if (result == hyperround::InstallResult::Installed && hyperround::hwuiDiagnosticsEnabled()) {
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                            "Installed HyOS HWUI hooks in %s", args->process_name ? args->process_name : "(unknown)");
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
    // Read module settings into the spawner before the app sandbox is applied.
    loadHyosScope(reinterpret_cast<const void*>(onZnLoaded));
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
