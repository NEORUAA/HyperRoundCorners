#include <charconv>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t kMaxSettingsSize = 16 * 1024 * 1024;
constexpr size_t kMaxSnapshotSize = 128 * 1024;
constexpr std::string_view kAbxMagic{"ABX\0", 4};
constexpr std::string_view kWhitespace = " \t\r\n";

// PackageManager persists these ApplicationInfo flags on top-level package records.
constexpr uint32_t kSystemFlag = 1;
constexpr uint32_t kStaticSharedLibraryFlag = 1U << 14;

class PackageList {
public:
    bool start(std::string_view tag) {
        if (tags_.empty()) {
            if (started_ || tag != "packages") {
                return false;
            }
            started_ = true;
        }
        if (tags_.size() == 64) {
            return false;
        }
        tags_.push_back(tag);
        if (inPackage()) {
            name_ = {};
            publicFlags_ = legacyFlags_ = privateFlags_ = 0;
            hasPublicFlags_ = sdkLibrary_ = false;
        }
        return true;
    }

    bool end(std::string_view tag) {
        if (tags_.empty() || tag != tags_.back()) {
            return false;
        }
        if (inPackage() && ((hasPublicFlags_ ? publicFlags_ : legacyFlags_) & kSystemFlag) &&
            !(privateFlags_ & kStaticSharedLibraryFlag) && !sdkLibrary_) {
            constexpr std::string_view packageCharacters =
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
            if (name_.empty() || name_.size() > 255 || name_.find_first_not_of(packageCharacters) != name_.npos ||
                snapshot_.size() + name_.size() + 1 > kMaxSnapshotSize) {
                return false;
            }
            snapshot_.append(name_);
            snapshot_.push_back('\n');
            hasAndroid_ |= name_ == "android";
        }
        tags_.pop_back();
        return true;
    }

    void attribute(std::string_view key, std::string_view value) {
        if (!inPackage()) {
            return;
        }
        if (key == "name") {
            name_ = value;
        } else if (key == "isSdkLibrary") {
            sdkLibrary_ = value == "true";
        } else if (key == "publicFlags" || key == "privateFlags" || key == "flags") {
            int32_t flags = 0;
            const auto* const end = value.data() + value.size();
            const auto [next, error] = std::from_chars(value.data(), end, flags);
            number(key, error == std::errc{} && next == end ? static_cast<uint32_t>(flags) : 0);
        }
    }

    void number(std::string_view key, uint32_t value) {
        if (!inPackage()) {
            return;
        }
        if (key == "publicFlags") {
            publicFlags_ = value;
            hasPublicFlags_ = true;
        } else if (key == "privateFlags") {
            privateFlags_ = value;
        } else if (key == "flags") {
            legacyFlags_ = value;
        }
    }

    bool complete() const { return started_ && tags_.empty() && hasAndroid_; }
    const std::string& snapshot() const { return snapshot_; }

private:
    bool inPackage() const { return tags_.size() == 2 && tags_.back() == "package"; }

    std::vector<std::string_view> tags_;
    std::string snapshot_;
    std::string_view name_;
    uint32_t publicFlags_ = 0;
    uint32_t privateFlags_ = 0;
    uint32_t legacyFlags_ = 0;
    bool started_ = false;
    bool hasAndroid_ = false;
    bool hasPublicFlags_ = false;
    bool sdkLibrary_ = false;
};

class AbxReader {
public:
    explicit AbxReader(std::string_view input) : input_(input.substr(kAbxMagic.size())) {}

    bool parse(PackageList& packages) {
        // ABX v0 stores the XML event in the low nibble and the value type in the high nibble.
        if (input_.empty() || static_cast<uint8_t>(input_.front()) != 0x10) {
            return false;
        }
        input_.remove_prefix(1);
        bool inStartTag = false;
        while (!input_.empty()) {
            const auto token = static_cast<uint8_t>(input_.front());
            input_.remove_prefix(1);
            const auto type = token >> 4;
            const auto event = token & 15;
            std::string_view name;
            if (event == 15) { // ATTRIBUTE
                if (!inStartTag || !string(name, true) || !attribute(packages, name, type)) {
                    return false;
                }
                continue;
            }
            inStartTag = event == 2;
            switch (event) {
                case 1: // END_DOCUMENT
                    return type == 1 && input_.empty() && packages.complete();
                case 2: // START_TAG
                case 3: // END_TAG
                    if (type != 3 || !string(name, true) ||
                        !(inStartTag ? packages.start(name) : packages.end(name))) {
                        return false;
                    }
                    break;
                case 4: case 5: case 6: case 7: case 8: case 9: case 10: // Text and markup.
                    if (type != 1 && (type != 2 || !string(name, false))) {
                        return false;
                    }
                    break;
                default:
                    return false;
            }
        }
        return false;
    }

private:
    bool take(size_t size, std::string_view& result) {
        if (size > input_.size()) {
            return false;
        }
        result = input_.substr(0, size);
        input_.remove_prefix(size);
        return true;
    }

    bool number(size_t size, uint32_t& value) {
        std::string_view bytes;
        if (!take(size, bytes)) {
            return false;
        }
        value = 0;
        for (const auto byte : bytes) {
            value = (value << 8) | static_cast<uint8_t>(byte);
        }
        return true;
    }

    bool string(std::string_view& value, bool interned) {
        uint32_t length;
        if (interned) {
            uint32_t index;
            if (!number(2, index)) {
                return false;
            }
            if (index != 0xffff) {
                if (index >= strings_.size()) {
                    return false;
                }
                value = strings_[index];
                return true;
            }
        }
        if (!number(2, length) || !take(length, value)) {
            return false;
        }
        if (interned && strings_.size() < 0xffff) {
            strings_.push_back(value);
        }
        return true;
    }

    bool attribute(PackageList& packages, std::string_view name, int type) {
        std::string_view value;
        uint32_t data;
        switch (type) {
            case 1: return true; // Null.
            case 2: case 3: // UTF string or interned string.
                if (!string(value, type == 3)) {
                    return false;
                }
                packages.attribute(name, value);
                return true;
            case 4: case 5: // Byte arrays.
                return number(2, data) && take(data, value);
            case 6: case 7: // Int and hex int.
                if (!number(4, data)) {
                    return false;
                }
                packages.number(name, data);
                return true;
            case 8: case 9: case 11: return take(8, value); // Long, hex long, double.
            case 10: return take(4, value); // Float.
            case 12: case 13:
                packages.attribute(name, type == 12 ? "true" : "false");
                return true;
            default: return false;
        }
    }

    std::string_view input_;
    std::vector<std::string_view> strings_;
};

void skipWhitespace(std::string_view& input) {
    const auto start = input.find_first_not_of(kWhitespace);
    input.remove_prefix(start == input.npos ? input.size() : start);
}

bool consume(std::string_view& input, std::string_view prefix) {
    if (!input.starts_with(prefix)) {
        return false;
    }
    input.remove_prefix(prefix.size());
    return true;
}

bool skipThrough(std::string_view& input, std::string_view delimiter) {
    const auto end = input.find(delimiter);
    if (end == input.npos) {
        return false;
    }
    input.remove_prefix(end + delimiter.size());
    return true;
}

std::string_view readName(std::string_view& input) {
    const auto end = input.find_first_of(" \t\r\n=/>");
    const auto name = input.substr(0, end);
    input.remove_prefix(name.size());
    return name;
}

bool readXmlTag(std::string_view& input, PackageList& packages) {
    const bool closing = consume(input, "/");
    const auto tag = readName(input);
    skipWhitespace(input);
    if (tag.empty()) {
        return false;
    }
    if (closing) {
        return consume(input, ">") && packages.end(tag);
    }
    if (!packages.start(tag)) {
        return false;
    }
    while (!input.empty()) {
        if (consume(input, ">")) {
            return true;
        }
        if (consume(input, "/>")) {
            return packages.end(tag);
        }
        const auto name = readName(input);
        skipWhitespace(input);
        if (name.empty() || !consume(input, "=")) {
            return false;
        }
        skipWhitespace(input);
        if (input.empty() || (input.front() != '"' && input.front() != '\'')) {
            return false;
        }
        const char quote = input.front();
        input.remove_prefix(1);
        const auto end = input.find(quote);
        if (end == input.npos) {
            return false;
        }
        // Package IDs, flags and booleans are written without XML escapes.
        packages.attribute(name, input.substr(0, end));
        input.remove_prefix(end + 1);
        skipWhitespace(input);
    }
    return false;
}

bool readXml(std::string_view input, PackageList& packages) {
    consume(input, "\xef\xbb\xbf");
    while (!input.empty()) {
        skipWhitespace(input);
        if (input.empty()) {
            break;
        }
        if (!consume(input, "<")) {
            return false;
        }
        if (consume(input, "!--")) {
            if (!skipThrough(input, "-->")) {
                return false;
            }
        } else if (consume(input, "?")) {
            if (!skipThrough(input, "?>")) {
                return false;
            }
        } else if (input.starts_with('!') || !readXmlTag(input, packages)) {
            return false;
        }
    }
    return packages.complete();
}

std::string readSettings(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return {};
    }
    std::string contents;
    struct stat info{};
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        info.st_size <= static_cast<off_t>(kMaxSettingsSize)) {
        contents.resize(static_cast<size_t>(info.st_size));
        size_t offset = 0;
        while (offset < contents.size()) {
            const auto count = read(fd, contents.data() + offset, contents.size() - offset);
            if (count > 0) {
                offset += static_cast<size_t>(count);
            } else if (count == 0 || errno != EINTR) {
                contents.clear();
                break;
            }
        }
    }
    close(fd);
    return contents;
}

} // namespace

int main(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        const auto contents = readSettings(argv[i]);
        PackageList packages;
        const bool valid = std::string_view(contents).starts_with(kAbxMagic)
            ? AbxReader(contents).parse(packages) : readXml(contents, packages);
        if (valid) {
            const auto& snapshot = packages.snapshot();
            return std::fwrite(snapshot.data(), 1, snapshot.size(), stdout) == snapshot.size() &&
                std::fflush(stdout) == 0 ? 0 : 1;
        }
    }
    return 1;
}
