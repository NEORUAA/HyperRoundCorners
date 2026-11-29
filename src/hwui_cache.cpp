#include "hwui_profile.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

constexpr size_t kMaxCacheBytes = 4096;

std::string readFile(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return {};
    }
    std::string data;
    struct stat st{};
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size > 0 && st.st_size <= static_cast<off_t>(kMaxCacheBytes)) {
        data.resize(static_cast<size_t>(st.st_size));
        size_t offset = 0;
        while (offset < data.size()) {
            const auto count = read(fd, data.data() + offset, data.size() - offset);
            if (count > 0) {
                offset += static_cast<size_t>(count);
            } else if (count == 0 || errno != EINTR) {
                data.clear();
                break;
            }
        }
    }
    close(fd);
    return data;
}

bool writeAll(int fd, const char* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const auto written = write(fd, data + offset, size - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
        } else if (written < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::strcmp(argv[1], "--match") == 0) {
        const auto cached = readFile(argv[3]);
        return hyperround::hwuiCacheMatchesFile(argv[2], cached) ? 0 : 1;
    }
    if (argc != 2) {
        std::fprintf(stderr, "Usage: %s [--match LIBHWUI_SO CACHE_FILE | LIBHWUI_SO]\n", argv[0]);
        return 2;
    }
    const auto cache = hyperround::buildHwuiProfileCache(argv[1]);
    if (cache.empty()) {
        return 1;
    }
    return writeAll(STDOUT_FILENO, cache.data(), cache.size()) ? 0 : 1;
}
