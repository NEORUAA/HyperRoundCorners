#pragma once

#ifndef __APPLE__
#include_next <link.h>
#else
#include <cstddef>
#include <cstdint>

// ELF64 records for the host verifier. Android uses its own system header.
struct Elf64_Ehdr {
    unsigned char e_ident[16];
    std::uint16_t e_type, e_machine;
    std::uint32_t e_version;
    std::uint64_t e_entry, e_phoff, e_shoff;
    std::uint32_t e_flags;
    std::uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};
struct Elf64_Phdr {
    std::uint32_t p_type, p_flags;
    std::uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};
struct Elf64_Shdr {
    std::uint32_t sh_name, sh_type;
    std::uint64_t sh_flags, sh_addr, sh_offset, sh_size;
    std::uint32_t sh_link, sh_info;
    std::uint64_t sh_addralign, sh_entsize;
};
struct Elf64_Sym {
    std::uint32_t st_name;
    unsigned char st_info, st_other;
    std::uint16_t st_shndx;
    std::uint64_t st_value, st_size;
};
struct Elf64_Nhdr {
    std::uint32_t n_namesz, n_descsz, n_type;
};
static_assert(sizeof(Elf64_Ehdr) == 64 && sizeof(Elf64_Phdr) == 56 &&
              sizeof(Elf64_Shdr) == 64 && sizeof(Elf64_Sym) == 24 &&
              sizeof(Elf64_Nhdr) == 12);

#define ElfW(type) Elf64_ ## type
inline constexpr auto PT_LOAD = 1;
inline constexpr auto PT_DYNAMIC = 2;
inline constexpr auto PT_NOTE = 4;
inline constexpr auto PF_X = 1;
inline constexpr auto PF_W = 2;
inline constexpr auto PF_R = 4;
inline constexpr auto SHT_SYMTAB = 2;
inline constexpr auto SHT_STRTAB = 3;
inline constexpr auto SHT_DYNSYM = 11;
inline constexpr auto SHN_UNDEF = 0;
inline constexpr auto NT_GNU_BUILD_ID = 3;
inline constexpr auto EM_AARCH64 = 183;

struct dl_phdr_info {
    std::uintptr_t dlpi_addr;
    const char* dlpi_name;
    const Elf64_Phdr* dlpi_phdr;
    std::uint16_t dlpi_phnum;
};
extern "C" int dl_iterate_phdr(int (*callback)(dl_phdr_info*, std::size_t, void*), void* data);
#endif
