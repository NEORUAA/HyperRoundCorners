// Compile on a little-endian 64-bit macOS or Linux host:
// cc -O2 -I src/xz -c src/xz/xz_crc32.c src/xz/xz_crc64.c src/xz/xz_dec_stream.c src/xz/xz_dec_lzma2.c src/xz/xz_dec_bcj.c
// c++ -std=c++20 -O2 -I tools/elf_compat -I src tools/verify_hwui_profiles.cpp src/hwui_profile.cpp xz_*.o -o verify_hwui_profiles
#include "hwui_profile.h"

#include <link.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using hyperround::HwuiFunction;
using hyperround::HwuiProfile;
using hyperround::buildHwuiProfileCache;
using hyperround::hwuiCacheMatchesFile;
using hyperround::resolveHwuiProfile;

constexpr size_t kPageSize = 0x1000;
constexpr size_t kShift = 0x2000;
constexpr size_t kMaxImageSize = 256 * 1024 * 1024;
dl_phdr_info image{};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <class T>
T read(const uint8_t* address) {
    T value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

class TempFile {
public:
    explicit TempFile(const std::vector<uint8_t>& bytes) {
        char tmpl[] = "/tmp/hrc-verify-XXXXXX";
        char* dir = mkdtemp(tmpl);
        require(dir != nullptr, "Could not create temporary directory");
        dir_ = dir;
        path_ = dir_ + "/libhwui.so";
        std::ofstream out(path_, std::ios::binary);
        require(static_cast<bool>(out.write(reinterpret_cast<const char*>(bytes.data()),
                                            static_cast<std::streamsize>(bytes.size()))),
                "Could not write temporary ELF copy");
    }

    ~TempFile() {
        if (!path_.empty()) {
            unlink(path_.c_str());
        }
        if (!dir_.empty()) {
            rmdir(dir_.c_str());
        }
    }

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;

    const char* c_str() const { return path_.c_str(); }

private:
    std::string dir_;
    std::string path_;
};

class Firmware {
public:
    explicit Firmware(const char* path) : path_(path) {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        require(size >= static_cast<std::streamoff>(sizeof(ElfW(Ehdr))) &&
                    size <= static_cast<std::streamoff>(kMaxImageSize), "Invalid firmware size");
        file_.resize(static_cast<size_t>(size));
        input.seekg(0);
        require(static_cast<bool>(input.read(reinterpret_cast<char*>(file_.data()), size)),
                "Could not read firmware");
        const auto elf = read<ElfW(Ehdr)>(file_.data());
        require(std::memcmp(elf.e_ident, "\x7f" "ELF\x02\x01", 6) == 0 && elf.e_machine == EM_AARCH64,
                "Expected a little-endian ARM64 ELF");
        require(elf.e_phnum && elf.e_phentsize == sizeof(ElfW(Phdr)) && elf.e_phoff <= file_.size() &&
                    elf.e_phnum <= (file_.size() - elf.e_phoff) / sizeof(ElfW(Phdr)),
                "Invalid program header table");

        headers_.resize(elf.e_phnum);
        std::memcpy(headers_.data(), file_.data() + elf.e_phoff, headers_.size() * sizeof(ElfW(Phdr)));
        for (const auto& header : headers_) {
            if (header.p_type == PT_LOAD) {
                require(header.p_vaddr <= kMaxImageSize && header.p_memsz <= kMaxImageSize - header.p_vaddr &&
                            header.p_filesz <= header.p_memsz && header.p_offset <= file_.size() &&
                            header.p_filesz <= file_.size() - header.p_offset, "Invalid load segment");
                size_ = std::max(size_, static_cast<size_t>(header.p_vaddr + header.p_memsz));
            }
        }
        require(size_ != 0, "Missing load segments");
        storage_.resize(size_ + kShift + kPageSize - 1);
        const auto address = reinterpret_cast<uintptr_t>(storage_.data());
        base_ = reinterpret_cast<uint8_t*>((address + kPageSize - 1) & ~(kPageSize - 1));
    }

    void map(size_t shift, bool changeId, const char* dlpiName = "libhwui.so") {
        std::fill(storage_.begin(), storage_.end(), 0);
        relocated_ = headers_;
        for (auto& header : relocated_) {
            require(header.p_vaddr <= kMaxImageSize, "Invalid segment address");
            header.p_vaddr += shift;
            if (header.p_type == PT_LOAD) {
                std::memcpy(base_ + header.p_vaddr, file_.data() + header.p_offset, header.p_filesz);
            }
        }
        if (changeId) {
            auto* buildId = findBuildIdInMapped(shift);
            require(buildId, "Missing GNU Build ID");
            *buildId ^= 0xe5;
        }
        dlpiName_ = dlpiName;
        image = {};
        image.dlpi_addr = reinterpret_cast<uintptr_t>(base_);
        image.dlpi_name = dlpiName_.c_str();
        image.dlpi_phdr = relocated_.data();
        image.dlpi_phnum = relocated_.size();
    }

    std::vector<uint8_t> copyWithChangedBuildId() const {
        auto copy = file_;
        for (const auto& header : headers_) {
            if (header.p_type != PT_NOTE || header.p_offset > copy.size() ||
                header.p_filesz > copy.size() - header.p_offset) {
                continue;
            }
            auto* cursor = copy.data() + header.p_offset;
            size_t remaining = header.p_filesz;
            while (remaining >= sizeof(ElfW(Nhdr))) {
                const auto note = read<ElfW(Nhdr)>(cursor);
                cursor += sizeof(note);
                remaining -= sizeof(note);
                const auto name = (size_t{note.n_namesz} + 3) & ~size_t{3};
                const auto desc = (size_t{note.n_descsz} + 3) & ~size_t{3};
                if (name > remaining || desc > remaining - name) {
                    break;
                }
                if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 && note.n_descsz != 0 &&
                    std::memcmp(cursor, "GNU", 4) == 0) {
                    cursor[name] ^= 0xe5;
                    return copy;
                }
                cursor += name + desc;
                remaining -= name + desc;
            }
        }
        throw std::runtime_error("Missing GNU Build ID in ELF file");
    }

    ElfW(Phdr)* writableBss(uintptr_t address, size_t width) {
        for (auto& header : relocated_) {
            const auto start = image.dlpi_addr + header.p_vaddr;
            if (header.p_type == PT_LOAD && (header.p_flags & (PF_R | PF_W | PF_X)) == (PF_R | PF_W) &&
                address >= start + header.p_filesz && width <= header.p_memsz &&
                address - start <= header.p_memsz - width) {
                return &header;
            }
        }
        return nullptr;
    }

    const char* path() const { return path_.c_str(); }

private:
    uint8_t* findBuildIdInMapped(size_t shift) {
        for (const auto& header : relocated_) {
            if (header.p_type != PT_NOTE || header.p_vaddr > size_ + shift ||
                header.p_filesz > size_ + shift - header.p_vaddr) {
                continue;
            }
            auto* cursor = base_ + header.p_vaddr;
            size_t remaining = header.p_filesz;
            while (remaining >= sizeof(ElfW(Nhdr))) {
                const auto note = read<ElfW(Nhdr)>(cursor);
                cursor += sizeof(note);
                remaining -= sizeof(note);
                const auto name = (size_t{note.n_namesz} + 3) & ~size_t{3};
                const auto desc = (size_t{note.n_descsz} + 3) & ~size_t{3};
                if (name > remaining || desc > remaining - name) {
                    break;
                }
                if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 && note.n_descsz != 0 &&
                    std::memcmp(cursor, "GNU", 4) == 0) {
                    return cursor + name;
                }
                cursor += name + desc;
                remaining -= name + desc;
            }
        }
        return nullptr;
    }

    std::string path_;
    std::string dlpiName_;
    std::vector<uint8_t> file_, storage_;
    std::vector<ElfW(Phdr)> headers_, relocated_;
    size_t size_ = 0;
    uint8_t* base_ = nullptr;
};

void requireFullProfile(const HwuiProfile& profile, const char* context) {
    for (size_t i = 0; i < profile.code.size(); ++i) {
        if (!profile.code[i] || !profile.sizes[i]) {
            throw std::runtime_error(std::string(context) + ": unresolved role #" + std::to_string(i));
        }
    }
    require(!profile.bloomShader.empty(), "Missing verified Bloom shader");
    require(profile.glassCacheTunable, "Expected MiGlass LRU cache tuning to verify");
}

void requireSameShift(const HwuiProfile& baseline, const HwuiProfile& other,
                      std::string_view shader, size_t shift) {
    for (size_t i = 0; i < baseline.code.size(); ++i) {
        require(other.code[i] == baseline.code[i] + shift, "Resolved address mismatch");
    }
    require(other.bloomShader == shader, "Resolved Bloom shader mismatch");
    require(other.glassHasOffscreen == baseline.glassHasOffscreen, "MiGlass offscreen flag mismatch");
    require(other.glassCacheTunable == baseline.glassCacheTunable, "MiGlass cache flag mismatch");
    require(other.bloomDepthFields.strokeWidth == baseline.bloomDepthFields.strokeWidth &&
            other.bloomDepthFields.innerBlurRadius == baseline.bloomDepthFields.innerBlurRadius,
            "Relocation changed the verified Bloom depth fields");
}

struct PatchedWord {
    uint8_t* address;
    uint32_t original;
};

void restoreWords(const std::vector<PatchedWord>& patched) {
    for (const auto& [addr, orig] : patched) {
        std::memcpy(addr, &orig, sizeof(orig));
    }
}

std::vector<PatchedWord> nopInstructions(uint8_t* code, uint32_t size, auto predicate) {
    constexpr uint32_t kNop = 0xd503201fU;
    std::vector<PatchedWord> patched;
    for (uint32_t off = 0; off + 4 <= size; off += 4) {
        const uint32_t word = read<uint32_t>(code + off);
        if (predicate(off, word)) {
            patched.push_back({code + off, word});
            std::memcpy(code + off, &kNop, sizeof(kNop));
        }
    }
    return patched;
}

void verifyStructuralAbiMutations(const HwuiProfile& baseline, std::string_view cache) {
    // 1. Corrupt SmoothDraw's kOptimizationDisabled (#0x9c LDRB) -> reject SmoothDraw only.
    {
        auto patched = nopInstructions(
            baseline.get<uint8_t*>(HwuiFunction::SmoothDraw),
            baseline.size(HwuiFunction::SmoothDraw),
            [](uint32_t, uint32_t w) {
                return ((w >> 5) & 31U) != 31U &&
                       (w & 0xffc00000U) == 0x39400000U && ((w >> 10) & 0xfffU) == 0x9cU;
            });
        require(!patched.empty(), "Expected LDRB #0x9c in SmoothDraw");
        const auto mutated = resolveHwuiProfile(cache);
        restoreWords(patched);
        require(!mutated.get(HwuiFunction::SmoothDraw), "Corrupted SmoothDraw +0x9c accepted");
        require(mutated.get(HwuiFunction::SmoothClip), "SmoothDraw mutation broke SmoothClip");
    }

    // 2. Corrupt SmoothClip's kDefaultClipDepth (#0x308 LDR W) -> reject SmoothClip & BlurClip.
    {
        auto patched = nopInstructions(
            baseline.get<uint8_t*>(HwuiFunction::SmoothClip),
            baseline.size(HwuiFunction::SmoothClip),
            [](uint32_t, uint32_t w) {
                return ((w >> 5) & 31U) != 31U &&
                       (w & 0xffc00000U) == 0xb9400000U && (((w >> 10) & 0xfffU) * 4U) == 0x308U;
            });
        require(!patched.empty(), "Expected LDR W #0x308 in SmoothClip");
        const auto mutated = resolveHwuiProfile(cache);
        restoreWords(patched);
        require(!mutated.get(HwuiFunction::SmoothClip), "Corrupted SmoothClip +0x308 accepted");
        require(!mutated.get(HwuiFunction::BlurClip), "BlurClip survived without SmoothClip");
        require(mutated.get(HwuiFunction::SmoothDraw), "SmoothClip mutation broke SmoothDraw");
    }

    // 3. Corrupt BlurClip -> SmoothClip call edge -> reject BlurClip only.
    {
        const auto clipAddr = baseline.get<uintptr_t>(HwuiFunction::SmoothClip);
        auto* blur = baseline.get<uint8_t*>(HwuiFunction::BlurClip);
        const auto blurAddr = reinterpret_cast<uintptr_t>(blur);
        auto patched = nopInstructions(
            blur, baseline.size(HwuiFunction::BlurClip),
            [&](uint32_t off, uint32_t w) {
                if ((w & 0xfc000000U) != 0x94000000U && (w & 0xfc000000U) != 0x14000000U) {
                    return false;
                }
                const int64_t delta = static_cast<int32_t>(w << 6) >> 4;
                return static_cast<uintptr_t>(static_cast<int64_t>(blurAddr + off) + delta) == clipAddr;
            });
        require(!patched.empty(), "Expected BlurClip -> SmoothClip branch");
        const auto mutated = resolveHwuiProfile(cache);
        restoreWords(patched);
        require(!mutated.get(HwuiFunction::BlurClip), "Broken BlurClip -> SmoothClip edge accepted");
        require(mutated.get(HwuiFunction::SmoothClip), "BlurClip mutation broke SmoothClip");
    }

    // 4. Corrupt GlassLookup -> GlassNormal call edge -> reject entire MiGlass chain.
    {
        const auto normalAddr = baseline.get<uintptr_t>(HwuiFunction::GlassNormal);
        auto* lookup = baseline.get<uint8_t*>(HwuiFunction::GlassLookup);
        const auto lookupAddr = reinterpret_cast<uintptr_t>(lookup);
        auto patched = nopInstructions(
            lookup, baseline.size(HwuiFunction::GlassLookup),
            [&](uint32_t off, uint32_t w) {
                if ((w & 0xfc000000U) != 0x94000000U && (w & 0xfc000000U) != 0x14000000U) {
                    return false;
                }
                const int64_t delta = static_cast<int32_t>(w << 6) >> 4;
                return static_cast<uintptr_t>(static_cast<int64_t>(lookupAddr + off) + delta) == normalAddr;
            });
        require(!patched.empty(), "Expected GlassLookup -> GlassNormal branch");
        const auto mutated = resolveHwuiProfile(cache);
        restoreWords(patched);
        require(!mutated.get(HwuiFunction::GlassDraw), "Broken Glass chain still exposed GlassDraw");
        require(!mutated.get(HwuiFunction::GlassLookup), "Broken Glass chain still exposed GlassLookup");
        require(!mutated.get(HwuiFunction::GlassNormal), "Broken Glass chain still exposed GlassNormal");
        require(mutated.get(HwuiFunction::SmoothDraw), "Glass mutation broke SmoothDraw");
    }

    if (baseline.bloomDepthFields.verified()) {
        auto* draw = baseline.get<uint8_t*>(HwuiFunction::BloomDraw);
        std::vector<PatchedWord> words;
        auto change = [&](size_t at, uint32_t replacement) {
            words.push_back({draw + at, read<uint32_t>(draw + at)});
            std::memcpy(draw + at, &replacement, sizeof(replacement));
        };
        // Move both source fields and change an unrelated gradient constant.
        change(0x88, (read<uint32_t>(draw + 0x88) & ~(0x7fU << 15)) | (2U << 15));
        change(0xa4, (read<uint32_t>(draw + 0xa4) & ~(0xfffU << 10)) | (9U << 10));
        change(0x728, read<uint32_t>(draw + 0x728) ^ (1U << 5));
        const auto moved = resolveHwuiProfile(cache);
        require(moved.bloomDepthFields.strokeWidth == 8 && moved.bloomDepthFields.innerBlurRadius == 36,
                "Ignored the relocated Bloom inputs");
        change(0xa4, read<uint32_t>(draw + 0xa4) ^ (1U << 5));
        const auto unrelated = resolveHwuiProfile(cache);
        std::reverse(words.begin(), words.end());
        restoreWords(words);
        require(unrelated.get(HwuiFunction::BloomDraw) && !unrelated.bloomDepthFields.verified(),
                "Unrelated base register enabled specialized Bloom");
        // A redirected reference still points into read-only string data.
        // Its identity, not its address range, must decide specialization.
        words.clear();
        change(0x6c4, read<uint32_t>(draw + 0x6c4) ^ (1U << 10));
        const auto wrongName = resolveHwuiProfile(cache);
        restoreWords(words);
        require(wrongName.get(HwuiFunction::BloomDraw) && !wrongName.bloomDepthFields.verified(),
                "Wrong uniform name enabled specialized Bloom");
    }

    // 5. Corrupt GlassEvict's +0x40 load -> disable glassCacheTunable while keeping GlassDraw.
    {
        auto patched = nopInstructions(
            baseline.get<uint8_t*>(HwuiFunction::GlassEvict),
            baseline.size(HwuiFunction::GlassEvict),
            [](uint32_t, uint32_t w) {
                return ((w >> 5) & 31U) != 31U &&
                       (w & 0xffc00000U) == 0xf9400000U && (((w >> 10) & 0xfffU) * 8U) == 0x40U;
            });
        require(!patched.empty(), "Expected LDR X #0x40 in GlassEvict");
        const auto mutated = resolveHwuiProfile(cache);
        restoreWords(patched);
        require(!mutated.glassCacheTunable, "Corrupted GlassEvict +0x40 kept cacheTuning enabled");
        require(mutated.get(HwuiFunction::GlassDraw), "GlassEvict mutation broke GlassDraw");
    }

    // 6. Corrupt BloomDraw's kSmoothCorners (#0x64 LDR W) -> reject BloomDraw + bloomShader.
    {
        auto patched = nopInstructions(
            baseline.get<uint8_t*>(HwuiFunction::BloomDraw),
            baseline.size(HwuiFunction::BloomDraw),
            [](uint32_t, uint32_t w) {
                return ((w >> 5) & 31U) != 31U &&
                       (w & 0xffc00000U) == 0xb9400000U && (((w >> 10) & 0xfffU) * 4U) == 0x64U;
            });
        require(!patched.empty(), "Expected LDR W #0x64 in BloomDraw");
        const auto mutated = resolveHwuiProfile(cache);
        restoreWords(patched);
        require(!mutated.get(HwuiFunction::BloomDraw), "Corrupted BloomDraw +0x64 accepted");
        require(mutated.bloomShader.empty(), "Corrupted BloomDraw kept bloomShader");
        require(mutated.get(HwuiFunction::SmoothDraw), "Bloom mutation broke SmoothDraw");
    }

    // 7. Corrupt Bloom shader anchor -> reject BloomDraw + bloomShader.
    {
        auto* shaderBytes = const_cast<char*>(baseline.bloomShader.data());
        const auto pos = baseline.bloomShader.find("uIsSmooth == 1");
        require(pos != std::string_view::npos, "Expected Bloom shader smooth anchor");
        const char saved = shaderBytes[pos + 13];
        shaderBytes[pos + 13] = '2';
        const auto mutated = resolveHwuiProfile(cache);
        shaderBytes[pos + 13] = saved;
        require(!mutated.get(HwuiFunction::BloomDraw), "Corrupted Bloom shader accepted");
        require(mutated.bloomShader.empty(), "Corrupted Bloom shader returned");
    }
}

unsigned verifyBssRelocations(Firmware& firmware, const HwuiProfile& profile) {
    constexpr struct {
        HwuiFunction role;
        size_t pageOffset;
        size_t accessOffset;
        uint32_t opcode;
        size_t width;
    } probes[] = {
        {HwuiFunction::SmoothClip, 0x28, 0x34, 0x39400000U, 1},
        {HwuiFunction::DrawPaint, 0x3c, 0x40, 0x39400000U, 1},
        {HwuiFunction::WritePixels, 0xf8, 0x104, 0xb9400000U, 4},
        {HwuiFunction::WritePixels, 0xf8, 0x11c, 0xb9000000U, 4},
    };
    constexpr uint32_t immediateMask = 0x003ffc00U;
    unsigned exercised = 0;
    for (const auto& [role, pageOffset, accessOffset, opcode, width] : probes) {
        auto* code = profile.get<uint8_t*>(role);
        const auto adrp = read<uint32_t>(code + pageOffset);
        auto* access = code + accessOffset;
        const auto word = read<uint32_t>(access);
        const auto immediate = (word & immediateMask) >> 10;
        if ((adrp & 0x9f000000U) != 0x90000000U || (word & 0xffc00000U) != opcode ||
            (adrp & 31U) != ((word >> 5) & 31U) || immediate == 0xfffU) {
            continue;
        }
        const auto page = reinterpret_cast<uintptr_t>(code + pageOffset) & ~uintptr_t{kPageSize - 1};
        const auto encodedPages = ((adrp >> 29) & 3U) | (((adrp >> 5) & 0x7ffffU) << 2);
        const auto pages = static_cast<int32_t>(encodedPages ^ 0x100000U) - 0x100000;
        const auto original = page + static_cast<int64_t>(pages) * static_cast<int64_t>(kPageSize) + immediate * width;
        const auto relocated = original + width;
        auto* segment = firmware.writableBss(original, width);
        if (!segment || firmware.writableBss(relocated, width) != segment) {
            continue;
        }

        const auto instruction = (word & ~immediateMask) | ((immediate + 1) << 10);
        std::memcpy(access, &instruction, sizeof(instruction));
        const auto matched = resolveHwuiProfile();
        require(matched.get(role) == profile.get(role), "Relocated .bss access rejected");
        ++exercised;

        const auto flags = segment->p_flags;
        segment->p_flags &= ~PF_W;
        const auto wrongPermissions = resolveHwuiProfile();
        segment->p_flags = flags;
        require(!wrongPermissions.get(role), "Writable .bss reference accepted in read-only segment");

        const auto size = segment->p_memsz;
        segment->p_memsz = relocated - image.dlpi_addr - segment->p_vaddr + width - 1;
        const auto outOfBounds = resolveHwuiProfile();
        segment->p_memsz = size;
        require(!outOfBounds.get(role), "Out-of-bounds .bss access accepted");
        std::memcpy(access, &word, sizeof(word));
    }
    return exercised;
}

void verify(const char* path) {
    Firmware firmware(path);

    // 1. Offline Build-ID cache build + match + tamper rejection.
    const std::string cache = buildHwuiProfileCache(path);
    require(!cache.empty(), "buildHwuiProfileCache failed");
    require(hwuiCacheMatchesFile(path, cache), "hwuiCacheMatchesFile rejected valid cache");
    {
        std::string tampered = cache;
        tampered[20] ^= 0x5a;
        require(!hwuiCacheMatchesFile(path, tampered), "hwuiCacheMatchesFile accepted tampered cache");
    }

    // 2. Tier 1: Cached symbols at shift=0 and shift=kShift.
    firmware.map(0, false, "libhwui.so");
    const auto cached = resolveHwuiProfile(cache);
    require(cached.match == "cached symbols", "Expected Tier 1 cached symbols match");
    requireFullProfile(cached, "Tier 1 cache");
    const std::string shader(cached.bloomShader);
    std::printf("%s: Bloom depth fields %u, %u\n", path, unsigned(cached.bloomDepthFields.strokeWidth),
                unsigned(cached.bloomDepthFields.innerBlurRadius));
    verifyStructuralAbiMutations(cached, cache);

    firmware.map(kShift, false, "libhwui.so");
    const auto cachedShifted = resolveHwuiProfile(cache);
    require(cachedShifted.match == "cached symbols", "Expected shifted Tier 1 cached symbols match");
    requireSameShift(cached, cachedShifted, shader, kShift);

    // 3. Tier 3: Universal MiniDebugInfo resolution with an unknown Build ID (bypassing Tier 2 kLayouts).
    const TempFile unknownBuildFile(firmware.copyWithChangedBuildId());
    require(!hwuiCacheMatchesFile(unknownBuildFile.c_str(), cache),
            "Cache matched ELF with different Build ID");

    firmware.map(0, true, unknownBuildFile.c_str());
    const auto miniDebug = resolveHwuiProfile();
    require(miniDebug.match == "minidebug symbols", "Expected Tier 3 minidebug symbols match");
    requireFullProfile(miniDebug, "Tier 3 minidebug");
    requireSameShift(cached, miniDebug, shader, 0);
    verifyStructuralAbiMutations(miniDebug, {});

    firmware.map(kShift, true, unknownBuildFile.c_str());
    const auto miniDebugShifted = resolveHwuiProfile();
    require(miniDebugShifted.match == "minidebug symbols", "Expected shifted Tier 3 minidebug match");
    requireSameShift(cached, miniDebugShifted, shader, kShift);

    // Build ID mismatch between live memory and on-disk file must NOT trust on-disk symbols.
    firmware.map(0, false, unknownBuildFile.c_str());
    const auto mismatchedFile = resolveHwuiProfile();
    require(mismatchedFile.match != "minidebug symbols", "Accepted minidebug file with mismatched Build ID");

    // 4. Tier 4: Stripped fallback (unknown Build ID, no ELF file path on disk).
    firmware.map(0, true, "libhwui.so");
    const auto stripped = resolveHwuiProfile();
    unsigned bssRelocations = 0;
    bool strippedMatched = false;
    if (!stripped.match.empty()) {
        requireFullProfile(stripped, "Tier 4 stripped");
        requireSameShift(cached, stripped, shader, 0);
        bssRelocations = verifyBssRelocations(firmware, stripped);
        firmware.map(kShift, true, "libhwui.so");
        const auto strippedShifted = resolveHwuiProfile();
        requireSameShift(cached, strippedShifted, shader, kShift);
        require(verifyBssRelocations(firmware, strippedShifted) == bssRelocations,
                "Shift changed .bss relocation coverage");
        strippedMatched = true;
    }

    std::printf("%s: 33/33 verified (cache+minidebug, offscreen=%d, lruTunable=%d, stripped=%s, bss=%u)\n",
                path, cached.glassHasOffscreen ? 1 : 0, cached.glassCacheTunable ? 1 : 0,
                strippedMatched ? "yes" : "n/a", bssRelocations);
}

} // namespace

extern "C" int dl_iterate_phdr(int (*callback)(dl_phdr_info*, size_t, void*), void* data) {
    return callback(&image, sizeof(image), data);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s LIBHWUI_SO...\n", argv[0]);
        return 2;
    }
    for (int i = 1; i < argc; ++i) {
        try {
            verify(argv[i]);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "%s: %s\n", argv[i], error.what());
            return 1;
        }
    }
}
