#include "hwui_profile.h"

#include "bloom_shader_anchors.h"
#define XZ_USE_CRC64
#include "xz/xz.h"

#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace hyperround {
namespace {

using BuildId = std::array<uint8_t, kHwuiBuildIdSize>;

struct Fingerprint {
    uint16_t anchorOffset;
    uint64_t anchor;
    uint16_t extent;
    uint64_t hash;
    uint16_t referenceStart;
    uint16_t referenceCount;
};

struct DataReference {
    uint16_t instruction;
    uint16_t adrp;
    bool writable;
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
constexpr size_t kMaxElfFileBytes = 256 * 1024 * 1024;
constexpr size_t kMaxMiniDebugBytes = 32 * 1024 * 1024;
constexpr size_t kMaxBloomShaderBytes = 32 * 1024;
constexpr uint32_t kMinFunctionSize = 4;
constexpr uint32_t kMaxFunctionSize = 65536;
constexpr uint32_t kCacheVersion = 1;
constexpr uint32_t kCacheFlagGlassHasOffscreen = 1U << 0;
constexpr uint32_t kCacheFlagGlassCacheTunable = 1U << 1;

struct CacheEntry {
    uint32_t rva;
    uint32_t size;
};

struct CacheRecord {
    char magic[4];
    uint32_t version;
    uint32_t functionCount;
    uint32_t flags;
    BuildId buildId;
    uint32_t bloomShaderRva;
    uint32_t bloomShaderSize;
    std::array<CacheEntry, kHwuiFunctionCount> entries;
    uint64_t checksum;
};
static_assert(sizeof(CacheRecord) == 4 + 4 + 4 + 4 + 16 + 8 + kHwuiFunctionCount * 8 + 8);

template<typename T>
T read(const void* address) {
    T value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

uint64_t fnv1a(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = kHashOffset;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ bytes[i]) * kHashPrime;
    }
    return hash;
}

bool hasBuildId(const BuildId& id) {
    return std::any_of(id.begin(), id.end(), [](uint8_t b) { return b != 0; });
}

bool validRange(size_t total, uint64_t offset, uint64_t length) {
    return offset <= total && length <= total - offset;
}

struct Segment {
    const uint8_t* data;
    size_t size;

    bool contains(uintptr_t address, size_t extent) const {
        const auto base = reinterpret_cast<uintptr_t>(data);
        return address >= base && extent <= size && address - base <= size - extent;
    }
};

struct ImageSegment {
    const uint8_t* data;
    uint64_t vaddr;
    size_t filesz;
    size_t memsz;
    uint32_t flags;

    bool containsVaddr(uint64_t address, size_t extent) const {
        return address >= vaddr && extent <= filesz && address - vaddr <= filesz - extent;
    }

    const uint8_t* ptrAt(uint64_t address, size_t extent) const {
        return containsVaddr(address, extent) ? data + (address - vaddr) : nullptr;
    }
};

struct ImageView {
    std::vector<ImageSegment> loads;
    uint64_t firstLoadVaddr = 0;
    uint64_t dynamicAddress = 0;
    size_t dynamicSize = 0;

    bool findVaddr(uint64_t address, size_t extent, uint32_t requiredFlags,
                   uint32_t forbiddenFlags, const uint8_t*& outPtr) const {
        for (const auto& seg : loads) {
            if ((seg.flags & requiredFlags) != requiredFlags || (seg.flags & forbiddenFlags) != 0) {
                continue;
            }
            if (const auto* ptr = seg.ptrAt(address, extent)) {
                outPtr = ptr;
                return true;
            }
        }
        return false;
    }

    bool findPtr(const uint8_t* ptr, size_t extent, uint32_t requiredFlags,
                 uint32_t forbiddenFlags, uint64_t& outVaddr) const {
        const auto addr = reinterpret_cast<uintptr_t>(ptr);
        for (const auto& seg : loads) {
            if ((seg.flags & requiredFlags) != requiredFlags || (seg.flags & forbiddenFlags) != 0) {
                continue;
            }
            const Segment s{seg.data, seg.filesz};
            if (s.contains(addr, extent)) {
                outVaddr = seg.vaddr + (addr - reinterpret_cast<uintptr_t>(seg.data));
                return true;
            }
        }
        return false;
    }
};

#ifndef HRC_OFFLINE_CACHE_ONLY
Segment mappedSegment(const dl_phdr_info& image, const ElfW(Phdr)& header) {
    return {reinterpret_cast<const uint8_t*>(image.dlpi_addr + header.p_vaddr), header.p_filesz};
}

ImageView makeImageView(const dl_phdr_info& image) {
    ImageView view;
    bool foundFirst = false;
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        const auto& header = image.dlpi_phdr[i];
        if (header.p_type == 2) { // PT_DYNAMIC
            view.dynamicAddress = header.p_vaddr;
            view.dynamicSize = header.p_filesz;
        }
        if (header.p_type != PT_LOAD) {
            continue;
        }
        if (!foundFirst) {
            view.firstLoadVaddr = header.p_vaddr;
            foundFirst = true;
        }
        view.loads.push_back({
            reinterpret_cast<const uint8_t*>(image.dlpi_addr + header.p_vaddr),
            header.p_vaddr,
            header.p_filesz,
            header.p_memsz,
            header.p_flags,
        });
    }
    return view;
}
#endif

BuildId parseBuildIdNotes(const uint8_t* cursor, size_t remaining) {
    BuildId id{};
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
    return id;
}

#ifndef HRC_OFFLINE_CACHE_ONLY
BuildId readBuildId(const dl_phdr_info& image) {
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        const auto& header = image.dlpi_phdr[i];
        if (header.p_type != PT_NOTE) {
            continue;
        }
        const auto [cursor, remaining] = mappedSegment(image, header);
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
        if (const auto id = parseBuildIdNotes(cursor, remaining); hasBuildId(id)) {
            return id;
        }
    }
    return {};
}
#endif

class MappedFile {
public:
    explicit MappedFile(const char* path) {
        if (!path || !*path) {
            return;
        }
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return;
        }
        struct stat st{};
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size >= static_cast<off_t>(sizeof(ElfW(Ehdr))) &&
            st.st_size <= static_cast<off_t>(kMaxElfFileBytes)) {
            void* mapping = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
            if (mapping != MAP_FAILED) {
                data_ = static_cast<const uint8_t*>(mapping);
                size_ = static_cast<size_t>(st.st_size);
            }
        }
        close(fd);
    }

    ~MappedFile() {
        if (data_) {
            munmap(const_cast<uint8_t*>(data_), size_);
        }
    }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    explicit operator bool() const { return data_ != nullptr; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

bool validArm64Elf(const uint8_t* data, size_t size, ElfW(Ehdr)& ehdr) {
    if (size < sizeof(ElfW(Ehdr))) {
        return false;
    }
    ehdr = read<ElfW(Ehdr)>(data);
    return std::memcmp(ehdr.e_ident, "\x7f" "ELF\x02\x01", 6) == 0 &&
           ehdr.e_machine == EM_AARCH64;
}

BuildId readElfFileBuildId(const uint8_t* data, size_t size, const ElfW(Ehdr)& ehdr) {
    if (!ehdr.e_phnum || ehdr.e_phentsize != sizeof(ElfW(Phdr)) ||
        !validRange(size, ehdr.e_phoff, uint64_t{ehdr.e_phnum} * sizeof(ElfW(Phdr)))) {
        return {};
    }
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        const auto ph = read<ElfW(Phdr)>(data + ehdr.e_phoff + i * sizeof(ElfW(Phdr)));
        if (ph.p_type != PT_NOTE || !validRange(size, ph.p_offset, ph.p_filesz)) {
            continue;
        }
        if (const auto id = parseBuildIdNotes(data + ph.p_offset, ph.p_filesz); hasBuildId(id)) {
            return id;
        }
    }
    return {};
}

bool makeFileImageView(const uint8_t* data, size_t size, const ElfW(Ehdr)& ehdr, ImageView& out) {
    if (!ehdr.e_phnum || ehdr.e_phentsize != sizeof(ElfW(Phdr)) ||
        !validRange(size, ehdr.e_phoff, uint64_t{ehdr.e_phnum} * sizeof(ElfW(Phdr)))) {
        return false;
    }
    out = {};
    bool foundFirst = false;
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        const auto ph = read<ElfW(Phdr)>(data + ehdr.e_phoff + i * sizeof(ElfW(Phdr)));
        if (ph.p_type != PT_LOAD) {
            continue;
        }
        if (ph.p_filesz > ph.p_memsz || !validRange(size, ph.p_offset, ph.p_filesz)) {
            return false;
        }
        if (!foundFirst) {
            out.firstLoadVaddr = ph.p_vaddr;
            foundFirst = true;
        }
        out.loads.push_back({
            data + ph.p_offset,
            ph.p_vaddr,
            ph.p_filesz,
            ph.p_memsz,
            ph.p_flags,
        });
    }
    return foundFirst;
}

std::string_view readElfString(const uint8_t* strtab, size_t strtabSize, uint32_t offset) {
    if (offset >= strtabSize) {
        return {};
    }
    const auto* start = strtab + offset;
    const auto* end = static_cast<const uint8_t*>(std::memchr(start, '\0', strtabSize - offset));
    if (!end) {
        return {};
    }
    return {reinterpret_cast<const char*>(start), static_cast<size_t>(end - start)};
}

struct SymbolSpec {
    HwuiFunction role;
    std::string_view primary;
    std::string_view secondary;
    bool prefix;
};

constexpr std::array<SymbolSpec, kHwuiFunctionCount> kSymbolSpecs{{
    {HwuiFunction::SmoothDraw,
     "_ZN7android10uirenderer12skiapipeline12SmoothCorner16drawSmoothCornerEP8SkCanvasR7SkPaintRK7SkRRectRK5sk_spI7SkImageERK6SkRectRK8SkMatrixPf",
     {}, false},
    {HwuiFunction::SmoothClip,
     "_ZN7android10uirenderer12skiapipeline12SmoothCorner16clipSmoothCornerEP8SkCanvasRK7SkRRect8SkClipOpbi",
     {}, false},
    {HwuiFunction::RawPath,
     "_ZN6SkPath3RawE6SkSpanIK7SkPointES0_IK10SkPathVerbES0_IKfE14SkPathFillTypeb",
     {}, false},
    {HwuiFunction::CopyPath, "_ZN6SkPathC2ERKS_", "_ZN6SkPathC1ERKS_", false},
    {HwuiFunction::DestroyPath, "_ZN6SkPathD2Ev", "_ZN6SkPathD1Ev", false},
    {HwuiFunction::DrawPath, "_ZN8SkCanvas8drawPathERK6SkPathRK7SkPaint", {}, false},
    {HwuiFunction::ClipPath, "_ZN8SkCanvas8clipPathERK6SkPath8SkClipOpb", {}, false},
    {HwuiFunction::Save, "_ZN8SkCanvas4saveEv", {}, false},
    {HwuiFunction::Restore, "_ZN8SkCanvas14restoreToCountEi", {}, false},
    {HwuiFunction::BlurClip,
     "_ZN7android10uirenderer12skiapipelineL18clipOutlineForBlurERKNS0_7OutlineEP8SkCanvas",
     {}, true},
    {HwuiFunction::OutlinePath, "_ZNK7android10uirenderer7Outline7getPathEv", {}, false},
    {HwuiFunction::IsRoundRect, "_ZNK6SkPath7isRRectEP7SkRRect", {}, false},
    {HwuiFunction::GlassDraw,
     "_ZN13MiGlassFilter9drawImageEP8SkCanvasRK6SkRectS4_RK15ContainerExtendRK5sk_spI7SkImageESC_SC_SC_R7SkPaintRK18MiGlassFilterParamb",
     "_ZN13MiGlassFilter9drawImageEP8SkCanvasRK6SkRectS4_RK15ContainerExtendRK5sk_spI7SkImageESC_SC_SC_R7SkPaintRK18MiGlassFilterParam",
     false},
    {HwuiFunction::GlassLookup,
     "_ZN23MiGlassNormalImageCache15findNormalImageEP18GrRecordingContextRK21MiGlassNormalImageKey",
     {}, false},
    {HwuiFunction::GlassNormal,
     "_ZN23MiGlassNormalImageCache10drawNormalEP8SkCanvasRK21MiGlassNormalImageKey",
     {}, false},
    {HwuiFunction::ImageInfo, "_ZNK8SkCanvas9imageInfoEv", {}, false},
    {HwuiFunction::DestroyImageInfo, "_ZN11SkImageInfoD2Ev", "_ZN11SkImageInfoD1Ev", false},
    {HwuiFunction::WritePixels, "_ZN8SkCanvas11writePixelsERK11SkImageInfoPKvmii", {}, false},
    {HwuiFunction::ReleaseImage, "_ZN5sk_spI7SkImageED2Ev", "_ZN5sk_spI7SkImageED1Ev", false},
    {HwuiFunction::BloomDraw,
     "_ZN19MiBloomStrokeFilter9drawImageEP8SkCanvas6SkRectS2_5sk_spI7SkImageER7SkPaint16BloomStrokeParam",
     {}, false},
    {HwuiFunction::StringCreate, "_ZN8SkStringC1EPKcm", "_ZN8SkStringC2EPKcm", false},
    {HwuiFunction::StringDestroy, "_ZN8SkStringD1Ev", "_ZN8SkStringD2Ev", false},
    {HwuiFunction::ShaderCreate, "_ZN15SkRuntimeEffect13MakeForShaderE8SkString", {}, false},
    {HwuiFunction::ShaderDestroy, "_ZN15SkRuntimeEffect6ResultD2Ev", "_ZN15SkRuntimeEffect6ResultD1Ev", false},
    {HwuiFunction::MakeShader,
     "_ZNK15SkRuntimeEffect10makeShaderE5sk_spIK6SkDataE6SkSpanIKNS_8ChildPtrEEPK8SkMatrix",
     {}, false},
    {HwuiFunction::DataMakeWithCopy, "_ZN6SkData12MakeWithCopyEPKvm", {}, false},
    {HwuiFunction::DataRelease, "_ZN5sk_spIK6SkDataED2Ev", "_ZN5sk_spIK6SkDataED1Ev", false},
    {HwuiFunction::PaintReset, "_ZN7SkPaint5resetEv", {}, false},
    {HwuiFunction::PaintDestroy, "_ZN7SkPaintD2Ev", "_ZN7SkPaintD1Ev", false},
    {HwuiFunction::PaintSetShader, "_ZN7SkPaint9setShaderE5sk_spI8SkShaderE", {}, false},
    {HwuiFunction::PaintSetBlendMode, "_ZN7SkPaint12setBlendModeE11SkBlendMode", {}, false},
    {HwuiFunction::DrawPaint, "_ZN8SkCanvas9drawPaintERK7SkPaint", {}, false},
    {HwuiFunction::GlassEvict, "_ZN26MiGlassNormalImageLRUCache13evictIfNeededEm", {}, false},
}};

struct ResolvedSymbols {
    std::array<uint64_t, kHwuiFunctionCount> vaddr{};
    std::array<uint32_t, kHwuiFunctionCount> sizes{};
    std::array<bool, kHwuiFunctionCount> ambiguous{};
    bool glassHasOffscreen = true;

    void record(HwuiFunction role, uint64_t value, uint64_t size, bool secondaryHit) {
        const auto idx = static_cast<size_t>(role);
        if (ambiguous[idx] || value == 0 || (value & 3U) != 0 ||
            size < kMinFunctionSize || size > kMaxFunctionSize) {
            return;
        }
        if (vaddr[idx] != 0 && vaddr[idx] != value) {
            ambiguous[idx] = true;
            vaddr[idx] = 0;
            sizes[idx] = 0;
            return;
        }
        vaddr[idx] = value;
        sizes[idx] = static_cast<uint32_t>(size);
        if (role == HwuiFunction::GlassDraw) {
            glassHasOffscreen = !secondaryHit;
        }
    }
};

void scanElfSymbolTable(const uint8_t* elf, size_t elfSize, uint32_t wantedType, ResolvedSymbols& out) {
    ElfW(Ehdr) ehdr{};
    if (!validArm64Elf(elf, elfSize, ehdr) || !ehdr.e_shnum ||
        ehdr.e_shentsize != sizeof(ElfW(Shdr)) ||
        !validRange(elfSize, ehdr.e_shoff, uint64_t{ehdr.e_shnum} * sizeof(ElfW(Shdr)))) {
        return;
    }
    for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
        const auto symSec = read<ElfW(Shdr)>(elf + ehdr.e_shoff + i * sizeof(ElfW(Shdr)));
        if (symSec.sh_type != wantedType || symSec.sh_entsize < sizeof(ElfW(Sym)) ||
            symSec.sh_link >= ehdr.e_shnum || !validRange(elfSize, symSec.sh_offset, symSec.sh_size)) {
            continue;
        }
        const auto strSec = read<ElfW(Shdr)>(elf + ehdr.e_shoff + symSec.sh_link * sizeof(ElfW(Shdr)));
        if (strSec.sh_type != SHT_STRTAB || !validRange(elfSize, strSec.sh_offset, strSec.sh_size)) {
            continue;
        }
        const auto* strtab = elf + strSec.sh_offset;
        const size_t strtabSize = strSec.sh_size;
        const size_t count = symSec.sh_size / symSec.sh_entsize;
        for (size_t s = 0; s < count; ++s) {
            const auto sym = read<ElfW(Sym)>(elf + symSec.sh_offset + s * symSec.sh_entsize);
            if (sym.st_value == 0 || sym.st_shndx == SHN_UNDEF ||
                sym.st_size < kMinFunctionSize || sym.st_size > kMaxFunctionSize) {
                continue;
            }
            const auto name = readElfString(strtab, strtabSize, sym.st_name);
            if (name.empty() || name[0] != '_') {
                continue;
            }
            for (const auto& spec : kSymbolSpecs) {
                if (spec.prefix) {
                    if (name == spec.primary ||
                        (name.starts_with(spec.primary) && name.size() > spec.primary.size() &&
                         name[spec.primary.size()] == '.')) {
                        out.record(spec.role, sym.st_value, sym.st_size, false);
                    }
                } else if (name == spec.primary) {
                    out.record(spec.role, sym.st_value, sym.st_size, false);
                } else if (!spec.secondary.empty() && name == spec.secondary) {
                    out.record(spec.role, sym.st_value, sym.st_size, true);
                }
            }
        }
    }
}

bool findSectionByName(const uint8_t* elf, size_t elfSize, const ElfW(Ehdr)& ehdr,
                       std::string_view wanted, ElfW(Shdr)& out) {
    if (!ehdr.e_shnum || ehdr.e_shentsize != sizeof(ElfW(Shdr)) ||
        ehdr.e_shstrndx >= ehdr.e_shnum ||
        !validRange(elfSize, ehdr.e_shoff, uint64_t{ehdr.e_shnum} * sizeof(ElfW(Shdr)))) {
        return false;
    }
    const auto shstrSec = read<ElfW(Shdr)>(elf + ehdr.e_shoff + ehdr.e_shstrndx * sizeof(ElfW(Shdr)));
    if (shstrSec.sh_type != SHT_STRTAB || !validRange(elfSize, shstrSec.sh_offset, shstrSec.sh_size)) {
        return false;
    }
    const auto* shstr = elf + shstrSec.sh_offset;
    for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
        const auto sec = read<ElfW(Shdr)>(elf + ehdr.e_shoff + i * sizeof(ElfW(Shdr)));
        if (readElfString(shstr, shstrSec.sh_size, sec.sh_name) == wanted) {
            if (!validRange(elfSize, sec.sh_offset, sec.sh_size)) {
                return false;
            }
            out = sec;
            return true;
        }
    }
    return false;
}

bool decompressXz(const uint8_t* input, size_t inputSize, std::vector<uint8_t>& output) {
    static std::once_flag crcOnce;
    std::call_once(crcOnce, [] {
        xz_crc32_init();
        xz_crc64_init();
    });

    std::unique_ptr<xz_dec, decltype(&xz_dec_end)> decoder(
        xz_dec_init(XZ_DYNALLOC, 16 * 1024 * 1024), &xz_dec_end);
    if (!decoder) {
        return false;
    }

    output.clear();
    output.reserve(std::min(kMaxMiniDebugBytes, std::max<size_t>(inputSize * 4, 65536)));
    std::array<uint8_t, 65536> chunk{};
    xz_buf buf{};
    buf.in = input;
    buf.in_pos = 0;
    buf.in_size = inputSize;
    buf.out = chunk.data();
    buf.out_pos = 0;
    buf.out_size = chunk.size();

    while (true) {
        const xz_ret ret = xz_dec_run(decoder.get(), &buf);
        if (buf.out_pos > 0) {
            if (buf.out_pos > kMaxMiniDebugBytes - output.size()) {
                output.clear();
                return false;
            }
            output.insert(output.end(), chunk.data(), chunk.data() + buf.out_pos);
            buf.out_pos = 0;
        }
        if (ret == XZ_STREAM_END) {
            return true;
        }
        if (ret != XZ_OK) {
            output.clear();
            return false;
        }
        if (buf.in_pos == buf.in_size) {
            output.clear();
            return false;
        }
    }
}

bool resolveSymbolsFromElf(const uint8_t* elf, size_t elfSize, const ElfW(Ehdr)& ehdr,
                           ResolvedSymbols& out) {
    out = {};
    scanElfSymbolTable(elf, elfSize, SHT_DYNSYM, out);
    scanElfSymbolTable(elf, elfSize, SHT_SYMTAB, out);

    ElfW(Shdr) debugData{};
    if (findSectionByName(elf, elfSize, ehdr, ".gnu_debugdata", debugData) && debugData.sh_size > 0) {
        std::vector<uint8_t> miniElf;
        if (decompressXz(elf + debugData.sh_offset, debugData.sh_size, miniElf)) {
            scanElfSymbolTable(miniElf.data(), miniElf.size(), SHT_SYMTAB, out);
        }
    }
    return std::any_of(out.vaddr.begin(), out.vaddr.end(), [](uint64_t v) { return v != 0; });
}

// --- Structural ABI verification over ARM64 machine code ---

struct CodeStructure {
    bool hasNonSpLdrB(int32_t offset) const { return contains(ldrbOffsets, offset); }
    bool hasNonSpLdrW(int32_t offset) const { return contains(ldrwOffsets, offset); }
    bool hasNonSpLdrX(int32_t offset) const { return contains(ldrxOffsets, offset); }
    bool hasNonSpLoad(int32_t offset) const { return contains(anyLoadOffsets, offset); }
    bool calls(uint64_t target) const { return contains(branchTargets, target); }
    bool sharesCalleeWith(const CodeStructure& other) const {
        for (uint64_t target : branchTargets) {
            if (other.calls(target)) {
                return true;
            }
        }
        return false;
    }

    std::vector<int32_t> ldrbOffsets;
    std::vector<int32_t> ldrwOffsets;
    std::vector<int32_t> ldrxOffsets;
    std::vector<int32_t> anyLoadOffsets;
    std::vector<uint64_t> branchTargets;

private:
    template<typename T>
    static bool contains(const std::vector<T>& items, T value) {
        return std::find(items.begin(), items.end(), value) != items.end();
    }
};

CodeStructure inspectFunction(const uint8_t* code, uint32_t size, uint64_t entryVaddr) {
    CodeStructure info;
    for (uint32_t off = 0; off + 4 <= size; off += 4) {
        const uint32_t w = read<uint32_t>(code + off);
        const uint32_t rn = (w >> 5) & 31U;

        // Direct BL or tail-call B.
        if ((w & 0xfc000000U) == 0x94000000U || (w & 0xfc000000U) == 0x14000000U) {
            const int64_t delta = static_cast<int32_t>(w << 6) >> 4;
            info.branchTargets.push_back(static_cast<uint64_t>(static_cast<int64_t>(entryVaddr + off) + delta));
            continue;
        }
        if (rn == 31U) {
            // Exclude SP-relative stack frame loads so stack spills cannot spoof struct offsets.
            continue;
        }
        // Scaled unsigned-immediate LDR* (GPR or SIMD/FP).
        if ((w & 0x3b000000U) == 0x39000000U) {
            const uint32_t sz = (w >> 30) & 3U;
            const uint32_t vec = (w >> 26) & 1U;
            const uint32_t opc = (w >> 22) & 3U;
            const bool isLoad = vec == 0 ? (opc != 0U) : ((opc & 1U) == 1U);
            if (isLoad) {
                const uint32_t scale = (sz == 0U && vec == 1U && (opc & 2U)) ? 4U : sz;
                const auto imm = static_cast<int32_t>(((w >> 10) & 0xfffU) << scale);
                info.anyLoadOffsets.push_back(imm);
                if (vec == 0U && sz == 0U) {
                    info.ldrbOffsets.push_back(imm);
                } else if (vec == 0U && sz == 2U) {
                    info.ldrwOffsets.push_back(imm);
                } else if (vec == 0U && sz == 3U) {
                    info.ldrxOffsets.push_back(imm);
                }
            }
            continue;
        }
        // Unscaled LDUR* (bits [11:10] == 0) or pre-indexed LDR* [Xn, #imm9]! (bits [11:10] == 3).
        if ((w & 0x3b200c00U) == 0x38000000U || (w & 0x3b200c00U) == 0x38000c00U) {
            const uint32_t sz = (w >> 30) & 3U;
            const uint32_t vec = (w >> 26) & 1U;
            const uint32_t opc = (w >> 22) & 3U;
            const bool isLoad = vec == 0 ? (opc != 0U) : ((opc & 1U) == 1U);
            if (isLoad) {
                const uint32_t raw9 = (w >> 12) & 0x1ffU;
                const auto imm = static_cast<int32_t>(raw9 ^ 0x100U) - 0x100;
                info.anyLoadOffsets.push_back(imm);
                if (vec == 0U && sz == 0U) {
                    info.ldrbOffsets.push_back(imm);
                } else if (vec == 0U && sz == 2U) {
                    info.ldrwOffsets.push_back(imm);
                } else if (vec == 0U && sz == 3U) {
                    info.ldrxOffsets.push_back(imm);
                }
            }
            continue;
        }
        // LDP (signed offset or pre-index; exclude post-index whose access offset is 0).
        if ((w & 0x3a400000U) == 0x28400000U) {
            const uint32_t mode = (w >> 23) & 3U;
            if (mode == 2U || mode == 3U) {
                const uint32_t opc = (w >> 30) & 3U;
                const uint32_t vec = (w >> 26) & 1U;
                const uint32_t scale = vec ? (2U + opc) : (2U + (opc >> 1));
                const uint32_t raw7 = (w >> 15) & 0x7fU;
                const int32_t imm7 = static_cast<int32_t>(raw7 ^ 0x40U) - 0x40;
                const int32_t first = imm7 << scale;
                const int32_t second = first + (1 << scale);
                info.anyLoadOffsets.push_back(first);
                info.anyLoadOffsets.push_back(second);
                if (vec == 0U && scale == 2U) {
                    info.ldrwOffsets.push_back(first);
                    info.ldrwOffsets.push_back(second);
                } else if (vec == 0U && scale == 3U) {
                    info.ldrxOffsets.push_back(first);
                    info.ldrxOffsets.push_back(second);
                }
            }
        }
    }
    return info;
}

bool isHookableEntry(const uint8_t* code, uint32_t size, uint32_t offset = 0) {
    if (!code || size < offset + 16U) {
        return false;
    }
    const uint32_t first = read<uint32_t>(code + offset);
    if (first == 0U || first == 0xd65f03c0U || (first & 0xffe0001fU) == 0xd4200000U) {
        return false;
    }
    return true;
}

void clearRole(HwuiProfile& profile, HwuiFunction role) {
    const auto idx = static_cast<size_t>(role);
    profile.code[idx] = 0;
    profile.sizes[idx] = 0;
}

bool bloomUniformName(const ImageView& view, uint64_t pc, uint32_t pageOp, uint32_t addOp,
                      std::string_view name) {
    if ((pageOp & 0x9f00001fU) != 0x90000002U || (addOp & 0xffc003ffU) != 0x91000042U) return false;
    const uint32_t pages = ((pageOp >> 29) & 3U) | (((pageOp >> 5) & 0x7ffffU) << 2);
    const int64_t delta = (static_cast<int64_t>(pages ^ 0x100000U) - 0x100000) * 4096;
    const auto address = (pc & ~uint64_t{4095}) + delta + ((addOp >> 10) & 0xfffU);
    const uint8_t* text = nullptr;
    return view.findVaddr(address, name.size() + 1, PF_R, PF_W | PF_X, text) &&
           std::memcmp(text, name.data(), name.size()) == 0 && text[name.size()] == 0;
}

uint64_t bloomPage(uint64_t pc, uint32_t op) {
    const uint32_t imm = ((op >> 29) & 3U) | (((op >> 5) & 0x7ffffU) << 2);
    const int64_t delta = (static_cast<int64_t>(imm ^ 0x100000U) - 0x100000) * 4096;
    return (pc & ~uint64_t{4095}) + delta;
}

bool bloomGlobalReference(const ImageView& view, const uint8_t* code, uint64_t entry,
                          DataReference ref, uint32_t word) {
    const uint32_t page = read<uint32_t>(code + ref.adrp);
    const unsigned base = (word >> 5) & 31U;
    if (base == 31 || (page & 0x9f00001fU) != (0x90000000U | base)) return false;
    const auto op = word & 0xffc00000U;
    const unsigned scale = op == 0x91000000U ? 0 : (word >> 30);
    const unsigned width = 1U << scale;
    const uint64_t va = bloomPage(entry + ref.adrp, page) + ((word >> 10) & 0xfffU) * width;
    const uint32_t flags = PF_R | (ref.writable ? PF_W : 0);
    for (const auto& seg : view.loads) {
        if ((seg.flags & (PF_R | PF_W | PF_X)) != flags || va < seg.vaddr) continue;
        const uint64_t length = ref.writable ? seg.memsz : seg.filesz;
        if (width <= length && va - seg.vaddr <= length - width) {
            if (!ref.writable && op == 0x91000000U) {
                for (const auto& [name, use] : {std::pair{"uStrokeWidth", 0x6c4}, {"uInnerBlurRadius", 0x780}}) {
                    const size_t size = std::strlen(name) + 1;
                    if (ref.instruction != use && seg.containsVaddr(va, size) &&
                        std::memcmp(seg.data + (va - seg.vaddr), name, size) == 0) return false;
                }
            }
            return true;
        }
    }
    return false;
}

bool bloomCallTarget(const ImageView& view, uint64_t pc, uint32_t branch, size_t size,
                     uint64_t& address, const uint8_t*& code) {
    if ((branch & 0xfc000000U) != 0x94000000U) return false;
    const uint32_t imm = branch & 0x3ffffffU;
    address = pc + (static_cast<int64_t>(imm ^ 0x2000000U) - 0x2000000) * 4;
    return view.findVaddr(address, size, PF_R | PF_X, PF_W, code);
}

uint64_t bloomHashWord(uint64_t hash, uint32_t word) {
    for (unsigned shift = 0; shift != 32; shift += 8) {
        hash = (hash ^ ((word >> shift) & 0xffU)) * kHashPrime;
    }
    return hash;
}

// The scalar source is passed to this Skia assignment by const address. Verify
// the library imports used by its name lookup and copy-on-write implementation.
struct BloomImports {
    const uint8_t* relocations = nullptr;
    size_t count = 0;
    uint64_t symbols = 0;
    uint64_t strings = 0;
    uint64_t stringSize = 0;
};

BloomImports bloomImports(const ImageView& view) {
    BloomImports out;
    const uint8_t* dynamic = nullptr;
    if (view.dynamicSize < 16 || !view.findVaddr(view.dynamicAddress, view.dynamicSize, PF_R, 0, dynamic)) return {};
    uint64_t table = 0, bytes = 0, relKind = 0;
    for (size_t i = 0; i <= view.dynamicSize - 16; i += 16) {
        const auto tag = read<uint64_t>(dynamic + i);
        const auto val = read<uint64_t>(dynamic + i + 8);
        if (!tag) break;
        switch (tag) {
        case 2: bytes = val; break;                            // DT_PLTRELSZ
        case 5: out.strings = view.firstLoadVaddr + val; break; // DT_STRTAB
        case 6: out.symbols = view.firstLoadVaddr + val; break; // DT_SYMTAB
        case 10: out.stringSize = val; break;                  // DT_STRSZ
        case 20: relKind = val; break;                         // DT_PLTREL
        case 23: table = view.firstLoadVaddr + val; break;     // DT_JMPREL
        }
    }
    constexpr size_t relaSize = 24;
    if (relKind != 7 || !out.symbols || !out.strings || !out.stringSize ||
        !bytes || bytes % relaSize || !view.findVaddr(table, bytes, PF_R, PF_W | PF_X, out.relocations)) return {};
    out.count = bytes / relaSize;
    return out;
}

bool bloomImportMatches(const ImageView& view, const BloomImports& imports, uint64_t address,
                        const uint8_t* stub, std::string_view expected) {
    const auto page = read<uint32_t>(stub);
    const auto load = read<uint32_t>(stub + 4);
    if ((page & 0x9f00001fU) != 0x90000010U || (load & 0xffc003ffU) != 0xf9400211U ||
        read<uint32_t>(stub + 8) != (0x91000210U | (((load >> 10) & 0xfffU) * 8U << 10)) ||
        read<uint32_t>(stub + 12) != 0xd61f0220U) return false;
    const auto slot = bloomPage(address, page) + ((load >> 10) & 0xfffU) * 8U;
    for (size_t i = 0; i < imports.count; ++i) {
        const auto* rel = imports.relocations + i * 24;
        if (read<uint64_t>(rel) + view.firstLoadVaddr != slot) continue;
        const auto info = read<uint64_t>(rel + 8);
        const uint8_t* sym;
        if (uint32_t(info) != 1026U || !view.findVaddr(imports.symbols + (info >> 32) * sizeof(ElfW(Sym)),
                                                      sizeof(ElfW(Sym)), PF_R, PF_W | PF_X, sym)) return false;
        const auto name = read<uint32_t>(sym);
        const uint8_t* actual;
        return name < imports.stringSize && expected.size() < imports.stringSize - name &&
               view.findVaddr(imports.strings + name, expected.size() + 1, PF_R, PF_W | PF_X, actual) &&
               std::memcmp(actual, expected.data(), expected.size()) == 0 && actual[expected.size()] == 0;
    }
    return false;
}

bool bloomScalarCallee(const ImageView& view, const BloomImports& imports, uint64_t pc, uint32_t branch, bool setter) {
    const size_t length = setter ? 0x168 : 0x78;
    uint64_t address;
    const uint8_t* target;
    if (!bloomCallTarget(view, pc, branch, length, address, target)) return false;
    uint64_t hash = kHashOffset;
    for (uint16_t i = 0; i < length; i += 4) {
        uint32_t w = read<uint32_t>(target + i);
        if ((w & 0xfc000000U) == 0x94000000U) {
            uint64_t va;
            const uint8_t* called;
            if (!bloomCallTarget(view, address + i, w, 16, va, called)) return false;
            const char* name = nullptr;
            if (!setter && i == 0x54) name = "memcmp";
            if (setter && i == 0x84) name = "_Znwm";
            if (setter && i == 0x10c) name = "__android_log_assert";
            if (setter && i == 0x11c) name = "_ZN6SkData9MakeEmptyEv";
            if (setter && i == 0x13c) name = "memcpy";
            if (name) {
                if (!bloomImportMatches(view, imports, va, called, name)) return false;
            } else {
                // The internal unref overwrites X1 with the old data object
                // before its first call. It never receives the scalar address.
                if (!setter || i != 0x154 ||
                    !view.findVaddr(va, 28, PF_R | PF_X, PF_W, called) ||
                    fnv1a(called, 28) != 0xaa98327ed2f99eabULL) return false;
            }
            w &= 0xfc000000U;
        } else if ((w & 0x9f000000U) == 0x90000000U) {
            w &= 0x9f00001fU;
        } else if (setter && (i == 0x34 || i == 0xec || i == 0xf4 || i == 0xfc || i == 0x104)) {
            if (!bloomGlobalReference(view, target, address, {i, static_cast<uint16_t>(i - 4), false}, w)) return false;
            if (i == 0x34) {
                constexpr std::array<uint64_t, 11> sizes{4, 8, 12, 16, 16, 36, 64, 4, 8, 12, 16};
                const auto table = bloomPage(address + i - 4, read<uint32_t>(target + i - 4)) + ((w >> 10) & 0xfffU);
                const uint8_t* actual;
                if (!view.findVaddr(table, sizeof(sizes), PF_R, PF_W | PF_X, actual) ||
                    std::memcmp(actual, sizes.data(), sizeof(sizes)) != 0) return false;
            }
            w &= ~(0xfffU << 10);
        }
        hash = bloomHashWord(hash, w);
    }
    return hash == (setter ? 0x8b8b9e515b7de599ULL : 0xe260dab0eb3e7961ULL);
}

// These are the complete live ranges of the two scalar copies in the audited
// Bloom draw implementation, including its out-of-line predecessors. They start
// before x4 is saved in x19. Frame slots -0x54 and -0x74 feed the two
// named assignments; an additional use of -0x54 only replicates a read.
// The captured ranges end at the second assignment. The draw and
// compositing tail does not participate. Unknown code on a live path is rejected.
BloomDepthFields bloomDepthBindings(const ImageView& view, const uint8_t* code,
                                    size_t size, uint64_t entry) {
    struct Range { uint16_t begin, end; };
    constexpr std::array<Range, 3> live{{{0, 0x7ac}, {0xa24, 0xb98}, {0xc84, 0xd20}}};
    constexpr size_t strokeLoad = 0x88;
    constexpr size_t blurLoad = 0xa4;
    if (size < live.back().end || size % 4 != 0) return {};
    // The input-lifetime shape also fixes the locations of global references.
    // Reuse the existing relocation list for that shape independent of product.
    constexpr auto draws = kLayouts.front().fingerprints[static_cast<size_t>(HwuiFunction::BloomDraw)];
    constexpr auto refs = std::span{kDataReferences}.subspan(draws.referenceStart, draws.referenceCount);
    size_t refIndex = 0;
    uint64_t hash = kHashOffset;
    for (const auto range : live) {
        for (size_t i = range.begin; i < range.end; i += 4) {
            auto word = read<uint32_t>(code + i);
            // LDP S1,S8,[parameter,#offset] and LDR S1,[parameter,#offset].
            // Only the two input displacements may vary. Register provenance,
            // the paired load, stores, stack aliases and all branches are checked.
            if (i == strokeLoad) word &= ~(0x7fU << 15);
            if (i == blurLoad) word &= ~(0xfffU << 10);
            if (i == 0x728) word &= ~(0xffffU << 5); // Unrelated gradient angle.
            while (refIndex < refs.size() && refs[refIndex].instruction < i) ++refIndex;
            if (refIndex < refs.size() && refs[refIndex].instruction == i) {
                if (!bloomGlobalReference(view, code, entry, refs[refIndex], word)) return {};
                word &= ~(0xfffU << 10);
            } else if ((word & 0xfc000000U) == 0x94000000U) {
                uint64_t va;
                const uint8_t* target;
                if (!bloomCallTarget(view, entry + i, word, 4, va, target) ||
                    (va >= entry && va - entry < size)) return {};
                word &= 0xfc000000U;
            } else if ((word & 0x9f000000U) == 0x90000000U) {
                word &= 0x9f00001fU;
            }
            hash = bloomHashWord(hash, word);
        }
    }
    if (hash != 0xccd2a8b19d5c726fULL) {
        return {};
    }

    // Both scalar locals pass by const address to the same setter. The only
    // other use of the stroke slot is a replicated load in the checked region.
    // Verify the actual read-only names and callees, not just their call sites.
    auto named = [&](size_t at, std::string_view name) {
        return bloomUniformName(view, entry + at, read<uint32_t>(code + at), read<uint32_t>(code + at + 4), name);
    };
    const auto imports = bloomImports(view);
    auto called = [&](size_t at, bool setter) {
        return bloomScalarCallee(view, imports, entry + at, read<uint32_t>(code + at), setter);
    };
    if (!named(0x6c0, "uStrokeWidth") || !named(0x77c, "uInnerBlurRadius") ||
        !called(0x6d4, false) || !called(0x6ec, true) ||
        !called(0x790, false) || !called(0x7a8, true)) {
        return {};
    }
    // Tail changes are independent only if they cannot re-enter a captured
    // path after mutating its locals, or bind the same names a second time.
    auto captured = [&](int64_t at) {
        return std::any_of(live.begin(), live.end(), [at](Range r) { return at >= r.begin && at < r.end; });
    };
    for (size_t i = live.front().end; i < size; i += 4) {
        if (captured(i)) continue;
        const auto w = read<uint32_t>(code + i);
        if ((w & 0xfffffc1fU) == 0xd61f0000U) return {};
        unsigned bits;
        uint32_t imm;
        if ((w & 0xfc000000U) == 0x14000000U) {
            bits = 26; imm = w & 0x3ffffffU;
        } else if ((w & 0xff000010U) == 0x54000000U || (w & 0x7e000000U) == 0x34000000U) {
            bits = 19; imm = (w >> 5) & 0x7ffffU;
        } else if ((w & 0x7e000000U) == 0x36000000U) {
            bits = 14; imm = (w >> 5) & 0x3fffU;
        } else {
            if (i + 8 <= size && (named(i, "uStrokeWidth") || named(i, "uInnerBlurRadius"))) return {};
            continue;
        }
        const uint32_t sign = 1U << (bits - 1);
        const int64_t target = static_cast<int64_t>(i) + (static_cast<int64_t>(imm ^ sign) - sign) * 4;
        if (captured(target)) return {};
    }
    const unsigned stroke = ((read<uint32_t>(code + strokeLoad) >> 15) & 0x7fU) * 4;
    const unsigned blur = ((read<uint32_t>(code + blurLoad) >> 10) & 0xfffU) * 4;
    // The pair must fit before the four corner radii. Neither depth can alias
    // the other scalar or its paired angle.
    if (stroke + 8 > 84 || blur + 4 > 84 || (blur >= stroke && blur < stroke + 8)) {
        return {};
    }
    return {static_cast<uint8_t>(stroke), static_cast<uint8_t>(blur)};
}

void verifyStructuralAbi(const ImageView& view, HwuiProfile& profile) {
    profile.glassCacheTunable = false;

    const auto lookupRole = [&](HwuiFunction role, const uint8_t*& code, uint32_t& size,
                                uint64_t& vaddr) -> bool {
        const auto idx = static_cast<size_t>(role);
        code = reinterpret_cast<const uint8_t*>(profile.code[idx]);
        size = profile.sizes[idx];
        if (!code || size < kMinFunctionSize || size > kMaxFunctionSize) {
            return false;
        }
        return view.findPtr(code, size, PF_R | PF_X, 0, vaddr);
    };

    // 1. SmoothCorner::drawSmoothCorner & SmoothCorner::clipSmoothCorner
    const uint8_t* sdCode = nullptr;
    uint32_t sdSize = 0;
    uint64_t sdVaddr = 0;
    CodeStructure sdStruct;
    bool sdOk = false;
    if (lookupRole(HwuiFunction::SmoothDraw, sdCode, sdSize, sdVaddr) &&
        sdSize >= 64U && isHookableEntry(sdCode, sdSize)) {
        sdStruct = inspectFunction(sdCode, sdSize, sdVaddr);
        sdOk = sdStruct.hasNonSpLdrB(0x9c) && sdStruct.hasNonSpLdrB(0x9d) &&
               sdStruct.hasNonSpLdrX(0x10);
    }
    if (!sdOk) {
        clearRole(profile, HwuiFunction::SmoothDraw);
    }

    const uint8_t* scCode = nullptr;
    uint32_t scSize = 0;
    uint64_t scVaddr = 0;
    CodeStructure scStruct;
    bool scOk = false;
    if (lookupRole(HwuiFunction::SmoothClip, scCode, scSize, scVaddr) &&
        scSize >= 64U && isHookableEntry(scCode, scSize)) {
        scStruct = inspectFunction(scCode, scSize, scVaddr);
        scOk = scStruct.hasNonSpLdrB(0x9c) && scStruct.hasNonSpLdrB(0x9d) &&
               scStruct.hasNonSpLdrW(0x308);
    }
    if (!scOk) {
        clearRole(profile, HwuiFunction::SmoothClip);
    }

    if (sdOk && scOk && !sdStruct.sharesCalleeWith(scStruct)) {
        clearRole(profile, HwuiFunction::SmoothDraw);
        clearRole(profile, HwuiFunction::SmoothClip);
        sdOk = scOk = false;
    }

    // 2. clipOutlineForBlur -> SmoothCorner::clipSmoothCorner
    const uint8_t* blurCode = nullptr;
    uint32_t blurSize = 0;
    uint64_t blurVaddr = 0;
    bool blurOk = false;
    if (scOk && lookupRole(HwuiFunction::BlurClip, blurCode, blurSize, blurVaddr) &&
        blurSize >= 64U && isHookableEntry(blurCode, blurSize)) {
        const auto blurStruct = inspectFunction(blurCode, blurSize, blurVaddr);
        blurOk = blurStruct.hasNonSpLdrW(0x4) && blurStruct.hasNonSpLoad(0x8) &&
                 blurStruct.hasNonSpLoad(0x18) && blurStruct.hasNonSpLdrB(0x38) &&
                 blurStruct.calls(scVaddr);
    }
    if (!blurOk) {
        clearRole(profile, HwuiFunction::BlurClip);
    }

    // 3. MiGlassFilter::drawImage -> MiGlassNormalImageCache::findNormalImage -> drawNormal
    const uint8_t* gdCode = nullptr;
    uint32_t gdSize = 0;
    uint64_t gdVaddr = 0;
    const uint8_t* glCode = nullptr;
    uint32_t glSize = 0;
    uint64_t glVaddr = 0;
    const uint8_t* gnCode = nullptr;
    uint32_t gnSize = 0;
    uint64_t gnVaddr = 0;

    bool glassDrawStructOk = false;
    CodeStructure gdStruct;
    if (lookupRole(HwuiFunction::GlassDraw, gdCode, gdSize, gdVaddr) &&
        gdSize >= 64U && isHookableEntry(gdCode, gdSize)) {
        gdStruct = inspectFunction(gdCode, gdSize, gdVaddr);
        glassDrawStructOk = gdStruct.hasNonSpLoad(0xa8) && gdStruct.hasNonSpLoad(0xac) &&
                            gdStruct.hasNonSpLoad(0xbc) && gdStruct.hasNonSpLoad(0xcc);
    }

    bool glassChainOk = false;
    if (glassDrawStructOk &&
        lookupRole(HwuiFunction::GlassLookup, glCode, glSize, glVaddr) &&
        glSize >= 32U && isHookableEntry(glCode, glSize) &&
        lookupRole(HwuiFunction::GlassNormal, gnCode, gnSize, gnVaddr) &&
        gnSize >= 32U) {
        const uint32_t gnFirst = read<uint32_t>(gnCode);
        const uint32_t gnHookOffset = (gnFirst & 0xff00001fU) == 0xb4000001U ? 4U : 0U;
        if (isHookableEntry(gnCode, gnSize, gnHookOffset)) {
            const auto glStruct = inspectFunction(glCode, glSize, glVaddr);
            glassChainOk = gdStruct.calls(glVaddr) && glStruct.calls(gnVaddr);
        }
    }
    if (!glassChainOk) {
        clearRole(profile, HwuiFunction::GlassDraw);
        clearRole(profile, HwuiFunction::GlassLookup);
        clearRole(profile, HwuiFunction::GlassNormal);
    }

    // 4. MiGlassNormalImageLRUCache::evictIfNeeded cache-limit offsets (+0x40, +0x48).
    const uint8_t* geCode = nullptr;
    uint32_t geSize = 0;
    uint64_t geVaddr = 0;
    if (lookupRole(HwuiFunction::GlassEvict, geCode, geSize, geVaddr) && geSize >= 32U) {
        const auto geStruct = inspectFunction(geCode, geSize, geVaddr);
        profile.glassCacheTunable = geStruct.hasNonSpLdrX(0x40) && geStruct.hasNonSpLdrX(0x48);
    }

    // 5. MiBloomStrokeFilter::drawImage + SkSL shader
    const uint8_t* bloomCode = nullptr;
    uint32_t bloomSize = 0;
    uint64_t bloomVaddr = 0;
    bool bloomOk = false;
    profile.bloomDepthFields = {};
    if (!profile.bloomShader.empty() && hasCompatibleBloomShaderAnchors(profile.bloomShader) &&
        lookupRole(HwuiFunction::BloomDraw, bloomCode, bloomSize, bloomVaddr) &&
        bloomSize >= 64U && isHookableEntry(bloomCode, bloomSize)) {
        const auto bloomStruct = inspectFunction(bloomCode, bloomSize, bloomVaddr);
        bloomOk = bloomStruct.hasNonSpLdrX(0x10) && bloomStruct.hasNonSpLoad(0x54) &&
                  bloomStruct.hasNonSpLdrW(0x64);
        if (bloomOk) {
            profile.bloomDepthFields = bloomDepthBindings(view, bloomCode, bloomSize, bloomVaddr);
        }
    }
    if (!bloomOk) {
        clearRole(profile, HwuiFunction::BloomDraw);
        profile.bloomShader = {};
    }
}

bool hasAnyHookableFeature(const HwuiProfile& profile) {
    return profile.get(HwuiFunction::SmoothDraw) || profile.get(HwuiFunction::SmoothClip) ||
           profile.get(HwuiFunction::BlurClip) || profile.get(HwuiFunction::GlassDraw) ||
           profile.get(HwuiFunction::BloomDraw);
}

// --- Bloom shader scanning ---

std::string_view shaderAt(Segment segment, uintptr_t address, size_t expectedSize = 0) {
    const auto base = reinterpret_cast<uintptr_t>(segment.data);
    if (address < base || address >= base + segment.size) {
        return {};
    }
    const size_t offset = address - base;
    const size_t remaining = segment.size - offset;
    const auto* bytes = segment.data + offset;
    if (remaining <= kBloomShaderPrefix.size() ||
        std::memcmp(bytes, kBloomShaderPrefix.data(), kBloomShaderPrefix.size()) != 0) {
        return {};
    }

#ifndef HRC_OFFLINE_CACHE_ONLY
    // Fast path for the exact stock OS4 shader hash.
    if ((expectedSize == 0 || expectedSize == kBloomShaderSize) &&
        remaining > kBloomShaderSize && bytes[kBloomShaderSize] == 0 &&
        isReferenceBloomShader({reinterpret_cast<const char*>(bytes), kBloomShaderSize})) {
        return {reinterpret_cast<const char*>(bytes), kBloomShaderSize};
    }
#endif

    // General anchor-verified path for OS4.x shader revisions with compatible anchors.
    const size_t limit = std::min(remaining, kMaxBloomShaderBytes + 1);
    const auto* nul = static_cast<const uint8_t*>(std::memchr(bytes, '\0', limit));
    if (!nul) {
        return {};
    }
    const size_t len = static_cast<size_t>(nul - bytes);
    if (len == 0 || len > kMaxBloomShaderBytes || (expectedSize != 0 && len != expectedSize)) {
        return {};
    }
    const std::string_view candidate(reinterpret_cast<const char*>(bytes), len);
    return hasCompatibleBloomShaderAnchors(candidate) ? candidate : std::string_view{};
}

std::string_view findShaderInView(const ImageView& view) {
    for (const auto& seg : view.loads) {
        if ((seg.flags & (PF_R | PF_W | PF_X)) != PF_R || seg.filesz <= kBloomShaderPrefix.size()) {
            continue;
        }
        const Segment segment{seg.data, seg.filesz};
        const auto* cursor = seg.data;
        const auto* end = seg.data + seg.filesz - kBloomShaderPrefix.size();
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
    }
    return {};
}

// --- Binary cache helpers ---

bool parseCacheRecord(std::string_view raw, CacheRecord& out) {
    if (raw.size() != sizeof(CacheRecord)) {
        return false;
    }
    std::memcpy(&out, raw.data(), sizeof(out));
    if (std::memcmp(out.magic, "HRC4", 4) != 0 ||
        out.version != kCacheVersion ||
        out.functionCount != kHwuiFunctionCount ||
        !hasBuildId(out.buildId)) {
        return false;
    }
    const uint64_t expected = fnv1a(&out, offsetof(CacheRecord, checksum));
    return out.checksum == expected;
}

std::string serializeCacheRecord(const BuildId& id, const ImageView& view, const HwuiProfile& profile) {
    if (!hasBuildId(id) || !hasAnyHookableFeature(profile)) {
        return {};
    }
    CacheRecord record{};
    std::memcpy(record.magic, "HRC4", 4);
    record.version = kCacheVersion;
    record.functionCount = kHwuiFunctionCount;
    record.flags = (profile.glassHasOffscreen ? kCacheFlagGlassHasOffscreen : 0U) |
                   (profile.glassCacheTunable ? kCacheFlagGlassCacheTunable : 0U);
    record.buildId = id;

    for (size_t i = 0; i < kHwuiFunctionCount; ++i) {
        if (!profile.code[i] || !profile.sizes[i]) {
            continue;
        }
        uint64_t vaddr = 0;
        if (!view.findPtr(reinterpret_cast<const uint8_t*>(profile.code[i]), profile.sizes[i],
                          PF_R | PF_X, 0, vaddr) ||
            vaddr < view.firstLoadVaddr || (vaddr - view.firstLoadVaddr) > UINT32_MAX) {
            continue;
        }
        record.entries[i] = {static_cast<uint32_t>(vaddr - view.firstLoadVaddr), profile.sizes[i]};
    }

    if (!profile.bloomShader.empty() && profile.bloomShader.size() <= UINT32_MAX) {
        uint64_t shaderVaddr = 0;
        if (view.findPtr(reinterpret_cast<const uint8_t*>(profile.bloomShader.data()),
                         profile.bloomShader.size() + 1, PF_R, PF_W | PF_X, shaderVaddr) &&
            shaderVaddr >= view.firstLoadVaddr && (shaderVaddr - view.firstLoadVaddr) <= UINT32_MAX) {
            record.bloomShaderRva = static_cast<uint32_t>(shaderVaddr - view.firstLoadVaddr);
            record.bloomShaderSize = static_cast<uint32_t>(profile.bloomShader.size());
        }
    }

    record.checksum = fnv1a(&record, offsetof(CacheRecord, checksum));
    return std::string(reinterpret_cast<const char*>(&record), sizeof(record));
}

#ifndef HRC_OFFLINE_CACHE_ONLY
bool applyCacheRecord(const ImageView& view, const BuildId& liveId, const CacheRecord& record,
                      HwuiProfile& out) {
    if (!hasBuildId(liveId) || record.buildId != liveId) {
        return false;
    }
    HwuiProfile candidate;
    candidate.glassHasOffscreen = (record.flags & kCacheFlagGlassHasOffscreen) != 0U;
    for (size_t i = 0; i < kHwuiFunctionCount; ++i) {
        const auto [rva, size] = record.entries[i];
        if (!rva || size < kMinFunctionSize || size > kMaxFunctionSize) {
            continue;
        }
        const uint8_t* ptr = nullptr;
        if (view.findVaddr(view.firstLoadVaddr + rva, size, PF_R | PF_X, 0, ptr)) {
            candidate.code[i] = reinterpret_cast<uintptr_t>(ptr);
            candidate.sizes[i] = size;
        }
    }
    if (record.bloomShaderRva && record.bloomShaderSize) {
        const uint8_t* ptr = nullptr;
        if (view.findVaddr(view.firstLoadVaddr + record.bloomShaderRva,
                           size_t{record.bloomShaderSize} + 1, PF_R, PF_W | PF_X, ptr)) {
            const Segment seg{ptr, size_t{record.bloomShaderSize} + 1};
            candidate.bloomShader = shaderAt(seg, reinterpret_cast<uintptr_t>(ptr), record.bloomShaderSize);
        }
    }
    verifyStructuralAbi(view, candidate);
    if (!hasAnyHookableFeature(candidate)) {
        return false;
    }
    candidate.match = "cached symbols";
    out = candidate;
    return true;
}

// --- Relocation-aware stripped-ROM fallback ---

bool linkedDataReference(const dl_phdr_info& image, const uint8_t* code, const DataReference& reference,
                         uint32_t instruction) {
    constexpr uint32_t adrpOpcode = 0x90000000;
    const auto* producer = code + reference.adrp;
    const auto adrp = read<uint32_t>(producer);
    const auto baseRegister = (instruction >> 5) & 31U;
    if (baseRegister == 31U || (adrp & 0x9f00001fU) != (adrpOpcode | baseRegister)) {
        return false;
    }

    const auto opcode = instruction & 0xffc00000U;
    size_t width;
    switch (opcode) {
        case 0x91000000U:                  // ADD Xd, Xn, #imm12
        case 0x39400000U: width = 1; break; // LDRB Wt, [Xn, #imm12]
        case 0xb9400000U:                  // LDR Wt, [Xn, #imm12 * 4]
        case 0xb9000000U:                  // STR Wt, [Xn, #imm12 * 4]
        case 0xbd400000U: width = 4; break; // LDR St, [Xn, #imm12 * 4]
        case 0xf9400000U: width = 8; break; // LDR Xd, [Xn, #imm12 * 8]
        default: return false;
    }
    if (opcode == 0xb9000000U && !reference.writable) {
        return false;
    }
    constexpr uintptr_t pageMask = ~uintptr_t{0xfff}; // ADRP always uses 4 KiB pages.
    const auto pageImmediate = ((adrp >> 29) & 3U) | (((adrp >> 5) & 0x7ffffU) << 2);
    const auto signedPages = static_cast<int32_t>(pageImmediate ^ 0x100000U) - 0x100000;
    const auto address = (reinterpret_cast<uintptr_t>(producer) & pageMask) +
                         static_cast<int64_t>(signedPages) * 4096 + ((instruction >> 10) & 0xfffU) * width;
    const auto flags = PF_R | (reference.writable ? PF_W : 0);
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        const auto& segment = image.dlpi_phdr[i];
        if (segment.p_type != PT_LOAD || (segment.p_flags & (PF_R | PF_W | PF_X)) != flags) {
            continue;
        }
        // Data references can point into the mapped zero-filled tail of PT_LOAD.
        const Segment memory{reinterpret_cast<const uint8_t*>(image.dlpi_addr + segment.p_vaddr),
                             segment.p_memsz};
        if (memory.contains(address, width)) {
            return true;
        }
    }
    return false;
}

bool matchesCode(const dl_phdr_info& image, const uint8_t* code, const Fingerprint& fingerprint) {
    uint64_t hash = kHashOffset;
    auto reference = fingerprint.referenceStart;
    const size_t referenceEnd = reference + fingerprint.referenceCount;
    for (size_t i = 0; i < fingerprint.extent; i += 4) {
        uint32_t instruction = read<uint32_t>(code + i);
        // Only remove data immediates linked to a verified ADRP producer. Object fields,
        // register operands and local branch distances remain part of the fingerprint.
        if (reference < referenceEnd && kDataReferences[reference].instruction == i) {
            if (!linkedDataReference(image, code, kDataReferences[reference++], instruction)) {
                return false;
            }
            instruction &= ~0x003ffc00U;
        } else if ((instruction & 0x7c000000U) == 0x14000000U) {
            const auto delta = static_cast<int32_t>(instruction << 6) >> 4;
            const auto target = static_cast<int64_t>(i) + delta;
            if (target < 0 || target >= fingerprint.extent) {
                instruction &= 0xfc000000U;
            }
        } else if ((instruction & 0x1f000000U) == 0x10000000U) {
            instruction &= 0x9f00001fU;
        }
        for (int shift = 0; shift < 32; shift += 8) {
            hash = (hash ^ ((instruction >> shift) & 0xffU)) * kHashPrime;
        }
    }
    return hash == fingerprint.hash;
}

bool matches(const dl_phdr_info& image, Segment segment, uintptr_t address, const Fingerprint& fingerprint) {
    if (!segment.contains(address, fingerprint.extent)) {
        return false;
    }
    const auto* code = reinterpret_cast<const uint8_t*>(address);
    return read<uint64_t>(code + fingerprint.anchorOffset) == fingerprint.anchor &&
           matchesCode(image, code, fingerprint);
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
    std::array<uint32_t, kHwuiFunctionCount> sizes{};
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

    void scan(const dl_phdr_info& image, Segment segment) {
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
                if (address != addresses[function] && matches(image, segment, address, *signature)) {
                    ambiguous[function] = addresses[function] != 0;
                    addresses[function] = ambiguous[function] ? 0 : address;
                    sizes[function] = ambiguous[function] ? 0 : signature->extent;
                }
            }
        }
    }
};

HwuiProfile matchLayout(const dl_phdr_info& image, const KnownLayout& layout) {
    HwuiProfile profile;
    profile.glassHasOffscreen = true;
    for (size_t i = 0; i < image.dlpi_phnum; ++i) {
        const auto& header = image.dlpi_phdr[i];
        if (header.p_type != PT_LOAD) {
            continue;
        }
        const auto segment = mappedSegment(image, header);
        if ((header.p_flags & (PF_R | PF_X)) == (PF_R | PF_X)) {
            for (size_t j = 0; j < kHwuiFunctionCount; ++j) {
                const auto address = image.dlpi_addr + layout.offsets[j];
                if (matches(image, segment, address, layout.fingerprints[j])) {
                    profile.code[j] = address;
                    profile.sizes[j] = layout.fingerprints[j].extent;
                }
            }
        } else if ((header.p_flags & (PF_R | PF_W | PF_X)) == PF_R) {
            if (auto shader = shaderAt(segment, image.dlpi_addr + layout.shader); !shader.empty()) {
                profile.bloomShader = shader;
            }
        }
    }
    return profile;
}

bool resolveFromMiniDebugFile(const ImageView& view, const BuildId& liveId, const char* elfPath,
                              HwuiProfile& out) {
    const MappedFile file(elfPath);
    if (!file) {
        return false;
    }
    ElfW(Ehdr) ehdr{};
    if (!validArm64Elf(file.data(), file.size(), ehdr)) {
        return false;
    }
    const auto fileId = readElfFileBuildId(file.data(), file.size(), ehdr);
    if (!hasBuildId(liveId) || fileId != liveId) {
        return false;
    }
    ImageView fileView;
    if (!makeFileImageView(file.data(), file.size(), ehdr, fileView)) {
        return false;
    }

    ResolvedSymbols syms;
    if (!resolveSymbolsFromElf(file.data(), file.size(), ehdr, syms)) {
        return false;
    }

    HwuiProfile candidate;
    candidate.glassHasOffscreen = syms.glassHasOffscreen;
    for (size_t i = 0; i < kHwuiFunctionCount; ++i) {
        if (!syms.vaddr[i] || syms.vaddr[i] < fileView.firstLoadVaddr) {
            continue;
        }
        const uint64_t rva = syms.vaddr[i] - fileView.firstLoadVaddr;
        const uint8_t* ptr = nullptr;
        if (view.findVaddr(view.firstLoadVaddr + rva, syms.sizes[i], PF_R | PF_X, 0, ptr)) {
            candidate.code[i] = reinterpret_cast<uintptr_t>(ptr);
            candidate.sizes[i] = syms.sizes[i];
        }
    }
    if (candidate.get(HwuiFunction::BloomDraw)) {
        candidate.bloomShader = findShaderInView(view);
    }
    verifyStructuralAbi(view, candidate);
    if (!hasAnyHookableFeature(candidate)) {
        return false;
    }
    candidate.match = "minidebug symbols";
    out = candidate;
    return true;
}

struct ResolveRequest {
    std::string_view cachedProfile;
    HwuiProfile profile;
};

int findHwui(dl_phdr_info* image, size_t, void* data) {
    if (!image || !image->dlpi_name) {
        return 0;
    }
    const std::string_view name(image->dlpi_name);
    if (name != "libhwui.so" && !name.ends_with("/libhwui.so")) {
        return 0;
    }

    auto& request = *static_cast<ResolveRequest*>(data);
    auto& profile = request.profile;
    const auto view = makeImageView(*image);
    const auto id = readBuildId(*image);

    // Tier 1: Pre-resolved Build-ID cache (< 0.05 ms, verified live against mapped memory + ABI).
    CacheRecord cached{};
    if (!request.cachedProfile.empty() && parseCacheRecord(request.cachedProfile, cached) &&
        applyCacheRecord(view, id, cached, profile)) {
        return 1;
    }

    // Tier 2: Known layout fast path matched by Build ID (< 0.05 ms).
    for (const auto& layout : kLayouts) {
        if (id == layout.id) {
            profile = matchLayout(*image, layout);
            verifyStructuralAbi(view, profile);
            profile.match = layout.name;
            return 1;
        }
    }

    // Tier 3: Universal HyperOS 4 resolver via .dynsym + .gnu_debugdata (MiniDebugInfo) + ABI verification.
    const char* filePath = name.starts_with('/') ? image->dlpi_name : nullptr;
#ifdef __ANDROID__
    if (!filePath) {
        filePath = "/system/lib64/libhwui.so";
    }
#endif
    if (filePath && resolveFromMiniDebugFile(view, id, filePath, profile)) {
        return 1;
    }

    // Tier 4: Stripped-ROM fallback (verified known layout, then relocation-aware instruction scan).
    for (const auto& layout : kLayouts) {
        auto candidate = matchLayout(*image, layout);
        verifyStructuralAbi(view, candidate);
        if (!candidate.bloomShader.empty() &&
            std::all_of(candidate.code.begin(), candidate.code.end(), [](auto address) { return address != 0; })) {
            profile = candidate;
            profile.match = "verified layout";
            return 1;
        }
    }

    FunctionMatches found;
    for (size_t i = 0; i < image->dlpi_phnum; ++i) {
        const auto& header = image->dlpi_phdr[i];
        if (header.p_type == PT_LOAD && (header.p_flags & (PF_R | PF_X)) == (PF_R | PF_X)) {
            found.scan(*image, mappedSegment(*image, header));
        }
    }
    profile.code = found.addresses;
    profile.sizes = found.sizes;
    profile.glassHasOffscreen = true;
    if (profile.get(HwuiFunction::BloomDraw)) {
        profile.bloomShader = findShaderInView(view);
    }
    verifyStructuralAbi(view, profile);
    if (hasAnyHookableFeature(profile)) {
        profile.match = "instruction signatures";
    }
    return 1;
}
#endif // HRC_OFFLINE_CACHE_ONLY

} // namespace

#ifndef HRC_OFFLINE_CACHE_ONLY
bool isReferenceBloomShader(std::string_view shader) {
    return shader.size() == kBloomShaderSize && fnv1a(shader.data(), shader.size()) == kBloomShaderHash;
}

HwuiProfile resolveHwuiProfile(std::string_view cachedProfile) {
    ResolveRequest request{cachedProfile, {}};
    dl_iterate_phdr(findHwui, &request);
    return request.profile;
}
#endif

bool hwuiCacheMatchesFile(const char* libraryPath, std::string_view cachedProfile) {
    CacheRecord record{};
    if (!parseCacheRecord(cachedProfile, record)) {
        return false;
    }
    const MappedFile file(libraryPath);
    if (!file) {
        return false;
    }
    ElfW(Ehdr) ehdr{};
    if (!validArm64Elf(file.data(), file.size(), ehdr)) {
        return false;
    }
    const auto fileId = readElfFileBuildId(file.data(), file.size(), ehdr);
    return hasBuildId(fileId) && fileId == record.buildId;
}

std::string buildHwuiProfileCache(const char* libraryPath) {
    const MappedFile file(libraryPath);
    if (!file) {
        return {};
    }
    ElfW(Ehdr) ehdr{};
    if (!validArm64Elf(file.data(), file.size(), ehdr)) {
        return {};
    }
    const auto fileId = readElfFileBuildId(file.data(), file.size(), ehdr);
    if (!hasBuildId(fileId)) {
        return {};
    }
    ImageView view;
    if (!makeFileImageView(file.data(), file.size(), ehdr, view)) {
        return {};
    }

    ResolvedSymbols syms;
    if (!resolveSymbolsFromElf(file.data(), file.size(), ehdr, syms)) {
        return {};
    }

    HwuiProfile profile;
    profile.glassHasOffscreen = syms.glassHasOffscreen;
    for (size_t i = 0; i < kHwuiFunctionCount; ++i) {
        if (!syms.vaddr[i]) {
            continue;
        }
        const uint8_t* ptr = nullptr;
        if (view.findVaddr(syms.vaddr[i], syms.sizes[i], PF_R | PF_X, 0, ptr)) {
            profile.code[i] = reinterpret_cast<uintptr_t>(ptr);
            profile.sizes[i] = syms.sizes[i];
        }
    }
    if (profile.get(HwuiFunction::BloomDraw)) {
        profile.bloomShader = findShaderInView(view);
    }
    verifyStructuralAbi(view, profile);
    return serializeCacheRecord(fileId, view, profile);
}

} // namespace hyperround
