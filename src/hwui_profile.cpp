#include "hwui_profile.h"

#include <link.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>

namespace hyperround {
namespace {

using BuildId = std::array<uint8_t, 16>;

struct Fingerprint {
    uint16_t anchorOffset;
    uint64_t anchor;
    uint16_t extent;
    uint64_t hash;
};

struct KnownLayout {
    std::string_view name;
    BuildId id;
    uint32_t shader;
    std::array<uint32_t, kHwuiFunctionCount> offsets;
    std::array<Fingerprint, kHwuiFunctionCount> fingerprints;
};

#include "hwui_profiles.inc"

constexpr uint64_t kHashOffset = 0xcbf29ce484222325ULL;
constexpr uint64_t kHashPrime = 0x100000001b3ULL;

template<typename T>
T read(const void* address) {
    T value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

struct Segment {
    const uint8_t* data;
    size_t size;

    bool contains(uintptr_t address, size_t extent) const {
        const auto base = reinterpret_cast<uintptr_t>(data);
        return address >= base && extent <= size && address - base <= size - extent;
    }
};

Segment mappedSegment(const dl_phdr_info& image, const ElfW(Phdr)& header) {
    return {reinterpret_cast<const uint8_t*>(image.dlpi_addr + header.p_vaddr), header.p_filesz};
}

BuildId readBuildId(const dl_phdr_info& image) {
    BuildId id{};
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        const auto& header = image.dlpi_phdr[i];
        if (header.p_type != PT_NOTE) {
            continue;
        }
        auto [cursor, remaining] = mappedSegment(image, header);
        bool mapped = false;
        for (size_t load = 0; load < image.dlpi_phnum; ++load) {
            const auto& segment = image.dlpi_phdr[load];
            if (segment.p_type == PT_LOAD && (segment.p_flags & PF_R) &&
                mappedSegment(image, segment).contains(reinterpret_cast<uintptr_t>(cursor), remaining)) {
                mapped = true;
                break;
            }
        }
        if (!mapped) {
            continue;
        }
        while (remaining >= sizeof(ElfW(Nhdr))) {
            const auto note = read<ElfW(Nhdr)>(cursor);
            cursor += sizeof(note);
            remaining -= sizeof(note);
            const auto name = (size_t{note.n_namesz} + 3) & ~size_t{3};
            const auto description = (size_t{note.n_descsz} + 3) & ~size_t{3};
            if (name > remaining || description > remaining - name) {
                break;
            }
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                note.n_descsz == id.size() && std::memcmp(cursor, "GNU", 4) == 0) {
                std::memcpy(id.data(), cursor + name, id.size());
                return id;
            }
            cursor += name + description;
            remaining -= name + description;
        }
    }
    return id;
}

uint64_t codeHash(const uint8_t* code, size_t extent) {
    uint64_t hash = kHashOffset;
    for (size_t i = 0; i < extent; i += 4) {
        uint32_t instruction = read<uint32_t>(code + i);
        // Keep local branch distances, register operands and object field offsets.
        // Ignore only linked address operands on direct external branches and ADR/ADRP.
        if ((instruction & 0x7c000000U) == 0x14000000U) {
            const auto delta = static_cast<int32_t>(instruction << 6) >> 4;
            const auto target = static_cast<int64_t>(i) + delta;
            if (target < 0 || target >= static_cast<int64_t>(extent)) {
                instruction &= 0xfc000000U;
            }
        } else if ((instruction & 0x1f000000U) == 0x10000000U) {
            instruction &= 0x9f00001fU;
        }
        for (int shift = 0; shift < 32; shift += 8) {
            hash = (hash ^ ((instruction >> shift) & 0xffU)) * kHashPrime;
        }
    }
    return hash;
}

bool matches(Segment segment, uintptr_t address, const Fingerprint& fingerprint) {
    if (!segment.contains(address, fingerprint.extent)) {
        return false;
    }
    const auto* code = reinterpret_cast<const uint8_t*>(address);
    return read<uint64_t>(code + fingerprint.anchorOffset) == fingerprint.anchor &&
           codeHash(code, fingerprint.extent) == fingerprint.hash;
}

std::string_view shaderAt(Segment segment, uintptr_t address) {
    if (!segment.contains(address, kBloomShaderSize + 1)) {
        return {};
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(address);
    constexpr std::string_view prefix = "\n        uniform shader blurTex;";
    if (std::memcmp(bytes, prefix.data(), prefix.size()) != 0 || bytes[kBloomShaderSize] != 0) {
        return {};
    }
    uint64_t hash = kHashOffset;
    for (size_t i = 0; i < kBloomShaderSize; ++i) {
        hash = (hash ^ bytes[i]) * kHashPrime;
    }
    return hash == kBloomShaderHash
        ? std::string_view(reinterpret_cast<const char*>(bytes), kBloomShaderSize) : std::string_view{};
}

std::string_view findShader(Segment segment) {
    if (segment.size <= kBloomShaderSize) {
        return {};
    }
    const auto* cursor = segment.data;
    const auto* end = cursor + segment.size - kBloomShaderSize;
    while (cursor < end) {
        const auto* candidate = static_cast<const uint8_t*>(std::memchr(cursor, '\n', end - cursor));
        if (!candidate) {
            break;
        }
        if (const auto shader = shaderAt(segment, reinterpret_cast<uintptr_t>(candidate)); !shader.empty()) {
            return shader;
        }
        cursor = candidate + 1;
    }
    return {};
}

struct FunctionMatches {
    static constexpr size_t kRecipeCount = kLayouts.size() * kHwuiFunctionCount;
    static constexpr size_t kBuckets = 256;

    struct Recipe {
        const Fingerprint* signature;
        uint8_t function;
        int16_t next;
    };

    std::array<int16_t, kBuckets> buckets;
    std::array<Recipe, kRecipeCount> recipes;
    std::array<uintptr_t, kHwuiFunctionCount> addresses{};
    std::array<bool, kHwuiFunctionCount> ambiguous{};

    static uint8_t bucket(uint32_t instruction) {
        return static_cast<uint8_t>((instruction ^ (instruction >> 16)) * 0x9e3779b1U >> 24);
    }

    FunctionMatches() {
        buckets.fill(-1);
        size_t i = 0;
        for (const auto& layout : kLayouts) {
            for (uint8_t function = 0; function < kHwuiFunctionCount; ++function) {
                const auto& signature = layout.fingerprints[function];
                auto& head = buckets[bucket(static_cast<uint32_t>(signature.anchor))];
                recipes[i] = {&signature, function, head};
                head = static_cast<int16_t>(i++);
            }
        }
    }

    void scan(Segment segment) {
        if (segment.size < sizeof(uint64_t)) {
            return;
        }
        for (size_t i = 0; i <= segment.size - sizeof(uint64_t); i += 4) {
            const auto* cursor = segment.data + i;
            const auto instruction = read<uint32_t>(cursor);
            for (int16_t current = buckets[bucket(instruction)]; current >= 0; current = recipes[current].next) {
                const auto& [signature, function, next] = recipes[current];
                if (ambiguous[function] || instruction != static_cast<uint32_t>(signature->anchor) ||
                    i < signature->anchorOffset || read<uint64_t>(cursor) != signature->anchor) {
                    continue;
                }
                const auto address = reinterpret_cast<uintptr_t>(cursor - signature->anchorOffset);
                if (address != addresses[function] && matches(segment, address, *signature)) {
                    ambiguous[function] = addresses[function] != 0;
                    addresses[function] = ambiguous[function] ? 0 : address;
                }
            }
        }
    }
};

uintptr_t callTarget(const HwuiProfile& profile, HwuiFunction from, size_t offset) {
    const auto entry = profile.code[static_cast<size_t>(from)];
    if (!entry) {
        return 0;
    }
    const uintptr_t branch = entry + offset;
    const auto instruction = read<uint32_t>(reinterpret_cast<const void*>(branch));
    const auto delta = static_cast<int32_t>(instruction << 6) >> 4;
    return (instruction & 0xfc000000U) == 0x94000000U ? branch + delta : 0;
}

bool calls(const HwuiProfile& profile, HwuiFunction from, size_t offset, HwuiFunction to) {
    const auto target = profile.code[static_cast<size_t>(to)];
    return target && callTarget(profile, from, offset) == target;
}

void checkSmoothChain(HwuiProfile& profile) {
    auto& draw = profile.code[static_cast<size_t>(HwuiFunction::SmoothDraw)];
    auto& clip = profile.code[static_cast<size_t>(HwuiFunction::SmoothClip)];
    auto& blur = profile.code[static_cast<size_t>(HwuiFunction::BlurClip)];
    if (clip && blur && !calls(profile, HwuiFunction::BlurClip, 0x94, HwuiFunction::SmoothClip)) {
        blur = 0;
    }
    if (draw && clip) {
        const auto cache = callTarget(profile, HwuiFunction::SmoothDraw, 0x464);
        if (!cache || cache != callTarget(profile, HwuiFunction::SmoothClip, 0x398)) {
            draw = clip = 0;
        }
    }
}

bool validGlassChain(const HwuiProfile& profile) {
    return calls(profile, HwuiFunction::GlassDraw, 0xbf0, HwuiFunction::GlassLookup) &&
           calls(profile, HwuiFunction::GlassLookup, 0x170, HwuiFunction::GlassNormal);
}

HwuiProfile matchLayout(const dl_phdr_info& image, const KnownLayout& layout) {
    HwuiProfile profile;
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        const auto& header = image.dlpi_phdr[i];
        if (header.p_type != PT_LOAD) {
            continue;
        }
        const auto segment = mappedSegment(image, header);
        if ((header.p_flags & (PF_R | PF_X)) == (PF_R | PF_X)) {
            for (size_t j = 0; j < kHwuiFunctionCount; ++j) {
                const auto address = image.dlpi_addr + layout.offsets[j];
                if (matches(segment, address, layout.fingerprints[j])) {
                    profile.code[j] = address;
                }
            }
        } else if ((header.p_flags & (PF_R | PF_W)) == PF_R) {
            if (auto shader = shaderAt(segment, image.dlpi_addr + layout.shader); !shader.empty()) {
                profile.bloomShader = shader;
            }
        }
    }
    return profile;
}

int findHwui(dl_phdr_info* image, size_t, void* out) {
    const std::string_view name(image->dlpi_name);
    if (name != "libhwui.so" && !name.ends_with("/libhwui.so")) {
        return 0;
    }
    auto& profile = *static_cast<HwuiProfile*>(out);
    const auto id = readBuildId(*image);
    for (const auto& layout : kLayouts) {
        if (id == layout.id) {
            profile = matchLayout(*image, layout);
            checkSmoothChain(profile);
            if (profile.get(HwuiFunction::GlassLookup) && profile.get(HwuiFunction::GlassNormal) &&
                !validGlassChain(profile)) {
                profile.code[static_cast<size_t>(HwuiFunction::GlassDraw)] = 0;
            }
            profile.match = layout.name;
            return 1;
        }
    }

    // A firmware may ship the same linked HWUI with a different Build ID.
    // Check the complete layout before scanning, including its call relationships.
    for (const auto& layout : kLayouts) {
        auto candidate = matchLayout(*image, layout);
        checkSmoothChain(candidate);
        if (!candidate.bloomShader.empty() &&
            std::all_of(candidate.code.begin(), candidate.code.end(), [](auto address) { return address != 0; }) &&
            validGlassChain(candidate)) {
            profile = candidate;
            profile.match = "verified layout";
            return 1;
        }
    }

    // Scan text once for all roles. Ambiguous matches are never used as hook targets.
    FunctionMatches found;
    for (size_t i = 0; i < image->dlpi_phnum; ++i) {
        const auto& header = image->dlpi_phdr[i];
        if (header.p_type == PT_LOAD && (header.p_flags & (PF_R | PF_X)) == (PF_R | PF_X)) {
            found.scan(mappedSegment(*image, header));
        }
    }
    profile.code = found.addresses;
    checkSmoothChain(profile);
    if (!validGlassChain(profile)) {
        profile.code[static_cast<size_t>(HwuiFunction::GlassDraw)] = 0;
    }
    if (profile.get(HwuiFunction::BloomDraw)) {
        for (size_t i = 0; i < image->dlpi_phnum && profile.bloomShader.empty(); ++i) {
            const auto& header = image->dlpi_phdr[i];
            if (header.p_type == PT_LOAD && (header.p_flags & (PF_R | PF_W | PF_X)) == PF_R) {
                profile.bloomShader = findShader(mappedSegment(*image, header));
            }
        }
    }
    profile.match = "instruction signatures";
    return 1;
}

} // namespace

HwuiProfile resolveHwuiProfile() {
    HwuiProfile profile;
    dl_iterate_phdr(findHwui, &profile);
    return profile;
}

} // namespace hyperround
