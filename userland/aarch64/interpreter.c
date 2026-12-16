#include <stdint.h>

#include "arch/aarch64/elf_auxv.h"
#include <ascension/sched/elf.h>

struct dynamic_entry { uint64_t tag, value; };
struct rela { uint64_t offset, info; int64_t addend; };
struct symbol {
    uint32_t name;
    uint8_t info, other;
    uint16_t section;
    uint64_t value, size;
};

struct object {
    uintptr_t base;
    const Elf64_Phdr *phdr;
    uint64_t phnum;
};

struct dynamic_info {
    uint64_t rela, rela_size, rela_ent;
    uint64_t plt, plt_size, plt_type;
    uint64_t symtab, sym_ent, strtab, str_size, hash;
    uint64_t needed;
    bool has_needed;
};

enum {
    DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5,
    DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8, DT_RELAENT = 9, DT_STRSZ = 10,
    DT_SYMENT = 11, DT_REL = 17, DT_PLTREL = 20, DT_JMPREL = 23, DT_RELR = 36,
    R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026, R_AARCH64_RELATIVE = 1027,
};

asm(".global _start\n"
    "_start:\n"
    "mov x19, sp\n"
    "mov x0, sp\n"
    "bl interpreter_entry\n"
    "mov sp, x19\n"
    "br x0\n");

static _Noreturn void fail(void) {
    register long status asm("x0") = 126;
    register long number asm("x8") = 93;
    asm volatile("svc #0" : "+r"(status) : "r"(number) : "memory");
    for (;;) asm volatile("brk #0");
}

static void *object_range(const struct object *obj, uint64_t va, uint64_t size, unsigned flags) {
    if (va > UINTPTR_MAX - obj->base)
        fail();
    for (uint64_t i = 0; i < obj->phnum; ++i) {
        const Elf64_Phdr *p = &obj->phdr[i];
        if (p->p_type == PT_LOAD && (p->p_flags & flags) == flags &&
            va >= p->p_vaddr && size <= p->p_memsz && va - p->p_vaddr <= p->p_memsz - size)
            return (void *)(obj->base + va);
    }
    fail();
}

static void parse_dynamic(const struct object *obj, struct dynamic_info *info) {
    const Elf64_Phdr *dynamic = 0;
    for (uint64_t i = 0; i < obj->phnum; ++i)
        if (obj->phdr[i].p_type == PT_DYNAMIC)
            dynamic = &obj->phdr[i];
    if (!dynamic)
        fail();
    const struct dynamic_entry *tags =
        object_range(obj, dynamic->p_vaddr, dynamic->p_filesz, PF_R);
    for (uint64_t i = 0; i < dynamic->p_filesz / sizeof(*tags); ++i) {
        uint64_t value = tags[i].value;
        switch (tags[i].tag) {
        case DT_NULL: return;
        case DT_NEEDED:
            if (info->has_needed)
                fail();
            info->has_needed = true;
            info->needed = value;
            break;
        case DT_RELA: info->rela = value; break;
        case DT_RELASZ: info->rela_size = value; break;
        case DT_RELAENT: info->rela_ent = value; break;
        case DT_JMPREL: info->plt = value; break;
        case DT_PLTRELSZ: info->plt_size = value; break;
        case DT_PLTREL: info->plt_type = value; break;
        case DT_SYMTAB: info->symtab = value; break;
        case DT_SYMENT: info->sym_ent = value; break;
        case DT_STRTAB: info->strtab = value; break;
        case DT_STRSZ: info->str_size = value; break;
        case DT_HASH: info->hash = value; break;
        case DT_REL: case DT_RELR: fail();
        }
    }
    fail();
}

static const char *name_at(const struct object *obj, const struct dynamic_info *info, uint64_t at) {
    if (!info->strtab || at >= info->str_size)
        fail();
    const char *strings = object_range(obj, info->strtab, info->str_size, PF_R);
    for (uint64_t i = at; i < info->str_size; ++i)
        if (!strings[i])
            return strings + at;
    fail();
}

static bool same_name(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static const struct symbol *symbols(const struct object *obj, const struct dynamic_info *info,
                                     uint32_t *count) {
    if (!info->hash || !info->symtab || info->sym_ent != sizeof(struct symbol))
        fail();
    const uint32_t *hash = object_range(obj, info->hash, 2 * sizeof(*hash), PF_R);
    *count = hash[1];
    return object_range(obj, info->symtab, (uint64_t)*count * sizeof(struct symbol), PF_R);
}

static uintptr_t resolve(const struct object *main, const struct dynamic_info *program,
                         unsigned index, const struct object *library,
                         const struct dynamic_info *dependency) {
    uint32_t count;
    const struct symbol *imports = symbols(main, program, &count);
    if (!index || index >= count || imports[index].section || !program->has_needed)
        fail();
    const char *requested = name_at(main, program, imports[index].name);
    const struct symbol *exports = symbols(library, dependency, &count);
    for (uint32_t i = 1; i < count; ++i) {
        unsigned binding = exports[i].info >> 4;
        if (exports[i].section && (binding == 1 || binding == 2) &&
            same_name(requested, name_at(library, dependency, exports[i].name)))
            return (uintptr_t)object_range(library, exports[i].value, 1, PF_R);
    }
    fail();
}

static void relocate(const struct object *main, const struct dynamic_info *program,
                     const struct object *library, const struct dynamic_info *dependency,
                     uint64_t address, uint64_t size) {
    if (!size)
        return;
    if (!address || size % sizeof(struct rela))
        fail();
    const struct rela *records = object_range(main, address, size, PF_R);
    for (uint64_t i = 0; i < size / sizeof(*records); ++i) {
        if (records[i].offset % 8)
            fail();
        uint64_t *destination = object_range(main, records[i].offset, 8, PF_W);
        uint32_t type = records[i].info, symbol = records[i].info >> 32;
        if (type == R_AARCH64_RELATIVE && !symbol)
            *destination = main->base + records[i].addend;
        else if ((type == R_AARCH64_JUMP_SLOT || type == R_AARCH64_GLOB_DAT) && !records[i].addend)
            *destination = resolve(main, program, symbol, library, dependency);
        else
            fail();
    }
}

uintptr_t interpreter_entry(const uint64_t *stack) {
    const uint64_t *args = stack + *stack + 2;
    while (*args++)
        ;
    struct object main = {0}, library = {0};
    uint64_t entry = 0;
    for (; args[0] != AT_NULL; args += 2) {
        switch (args[0]) {
        case AT_PHDR: main.phdr = (const Elf64_Phdr *)args[1]; break;
        case AT_PHNUM: main.phnum = args[1]; break;
        case AT_ENTRY: entry = args[1]; break;
        case AT_AVORY_DSO_BASE: library.base = args[1]; break;
        case AT_AVORY_DSO_PHDR: library.phdr = (const Elf64_Phdr *)args[1]; break;
        case AT_AVORY_DSO_PHNUM: library.phnum = args[1]; break;
        }
    }
    if (!main.phdr || !main.phnum || !entry)
        fail();
    for (uint64_t i = 0; i < main.phnum; ++i)
        if (main.phdr[i].p_type == PT_PHDR)
            main.base = (uintptr_t)main.phdr - main.phdr[i].p_vaddr;
    if (!main.base)
        fail();

    struct dynamic_info program = {0}, dependency = {0};
    parse_dynamic(&main, &program);
    if (program.has_needed) {
        if (!library.base || !library.phdr || !library.phnum ||
            !same_name(name_at(&main, &program, program.needed), "libavory-probe.so"))
            fail();
        parse_dynamic(&library, &dependency);
        if (dependency.has_needed || dependency.rela_size || dependency.plt_size)
            fail();
    }
    if ((program.rela_size && program.rela_ent != sizeof(struct rela)) ||
        (program.plt_size && program.plt_type != DT_RELA))
        fail();
    relocate(&main, &program, &library, &dependency, program.rela, program.rela_size);
    relocate(&main, &program, &library, &dependency, program.plt, program.plt_size);
    return entry;
}
