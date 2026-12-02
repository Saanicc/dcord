/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "../vendor/shellui-loader/elf_bounds.h"
#include <assert.h>

struct fixture {
    Elf64_Ehdr h;
    Elf64_Phdr p[2];
    Elf64_Shdr s[4];
    Elf64_Rela r;
    Elf64_Sym sym;
    char strings[8];
};
static struct fixture image(void) {
    struct fixture f = {0};
    memcpy(f.h.e_ident, ELFMAG, SELFMAG);
    f.h.e_ident[EI_CLASS] = ELFCLASS64;
    f.h.e_ident[EI_DATA] = ELFDATA2LSB;
    f.h.e_ident[EI_VERSION] = EV_CURRENT;
    f.h.e_version = EV_CURRENT; f.h.e_ehsize = sizeof f.h;
    f.h.e_type = ET_DYN; f.h.e_machine = EM_X86_64;
    f.h.e_phoff = offsetof(struct fixture, p); f.h.e_phnum = 2;
    f.h.e_phentsize = sizeof(Elf64_Phdr);
    f.h.e_shoff = offsetof(struct fixture, s); f.h.e_shnum = 4;
    f.h.e_shentsize = sizeof(Elf64_Shdr);
    f.p[0].p_type = PT_LOAD; f.p[0].p_flags = PF_R | PF_X;
    f.p[0].p_filesz = sizeof f; f.p[0].p_memsz = 0x5000;
    f.s[1].sh_type = SHT_RELA; f.s[1].sh_offset = offsetof(struct fixture, r);
    f.s[1].sh_size = sizeof f.r; f.s[1].sh_entsize = sizeof f.r; f.s[1].sh_link = 2;
    f.s[2].sh_type = SHT_DYNSYM; f.s[2].sh_offset = offsetof(struct fixture, sym);
    f.s[2].sh_size = sizeof f.sym; f.s[2].sh_entsize = sizeof f.sym; f.s[2].sh_link = 3;
    f.s[3].sh_type = SHT_STRTAB; f.s[3].sh_offset = offsetof(struct fixture, strings);
    f.s[3].sh_size = sizeof f.strings;
    f.r.r_offset = 0x4000; f.r.r_info = ELF64_R_INFO(0, R_X86_64_64);
    return f;
}
#define VALID(f) elf_image_valid((const uint8_t *)&(f), sizeof(f), 0x4000)
#define REJECT(change) do { struct fixture f = image(); change; assert(!VALID(f)); } while (0)
int main(void) {
    struct fixture f = image();
    assert(VALID(f));
    for (size_t n = 0; n < sizeof f; ++n)
        assert(!elf_image_valid((const uint8_t *)&f, n, 0x4000));
    REJECT(f.h.e_phoff = UINT64_MAX - 7);
    REJECT(f.h.e_shoff = sizeof f);
    REJECT(f.h.e_shentsize = 1);
    REJECT(f.p[0].p_offset = UINT64_MAX);
    REJECT(f.p[0].p_filesz = f.p[0].p_memsz + 1);
    REJECT(f.p[0].p_vaddr = UINT64_MAX - 1);
    REJECT(f.p[0].p_memsz = PTRDIFF_MAX);
    REJECT(f.p[1].p_type = PT_DYNAMIC; f.p[1].p_offset = sizeof f; f.p[1].p_filesz = 16);
    REJECT(f.s[1].sh_offset = sizeof f);
    REJECT(f.s[1].sh_entsize = 1);
    REJECT(f.s[1].sh_size--);
    REJECT(f.r.r_offset = 0x5000 - 7);
    REJECT(f.r.r_offset = UINT64_MAX);
    REJECT(f.r.r_info = ELF64_R_INFO(1, R_X86_64_64));
    REJECT(f.s[1].sh_link = 4);
    REJECT(f.s[2].sh_link = 4);
    REJECT(f.s[2].sh_offset = sizeof f);
    REJECT(f.sym.st_name = sizeof f.strings);
    REJECT(memset(f.strings, 'x', sizeof f.strings));
    REJECT(f.sym.st_shndx = SHN_XINDEX);
    REJECT(f.sym.st_shndx = 1; f.sym.st_value = 0x5000);
    /* NONE performs no write and need not name mapped storage. */
    f.r.r_info = ELF64_R_INFO(0, R_X86_64_NONE); f.r.r_offset = UINT64_MAX;
    assert(VALID(f));
    f = image(); f.r.r_info = ELF64_R_INFO(0, R_X86_64_RELATIVE); assert(VALID(f));
    /* A nonzero first virtual address remains valid; mirror is sized from zero. */
    f.p[0].p_vaddr = f.h.e_entry = 0x4000; f.r.r_offset = 0x8000; assert(VALID(f));
    assert(elf_protection_size(0x3fff, 2, 0x4000) == 0x8000);
    assert(elf_protection_size(0x4000, 0x4000, 0x4000) == 0x4000);
    assert(elf_protection_size(0x4001, 0x4000, 0x4000) == 0x8000);
    return 0;
}
