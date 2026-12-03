// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The rtld of the boot test: started by the runtime as Horizon starts a process (x0 = 0, x1 = the
// main thread's handle), it finds the modules as Horizon's rtld does, by walking the address space
// with svcQueryMemory from address 0 until the address wraps, taking every block of code memory
// R-X with a MOD0 header as a module. It relocates each (relative relocations, and imports bound
// to the first module exporting the symbol), calls the next module's entry, and ends the process
// with svcExitProcess when that returns 0; otherwise it returns the failure for the exit code.

#include <stdint.h>

typedef struct MemoryInfo {
    uint64_t base;
    uint64_t size;
    uint32_t state;
    uint32_t attribute;
    uint32_t permission;
    uint32_t ipc_count;
    uint32_t device_count;
    uint32_t padding;
} MemoryInfo;

typedef struct Module {
    uint64_t base;
    const uint64_t* dynamic;
} Module;

enum { kMaxModules = 8 };
enum { kStateCode = 3, kPermissionReadExecute = 5 };
enum { kTagNull = 0, kTagHash = 4, kTagStrtab = 5, kTagSymtab = 6, kTagRela = 7, kTagRelasz = 8 };
enum { kTagJmprel = 23, kTagPltrelsz = 2 };
enum { kRelocAbs64 = 257, kRelocGlobDat = 1025, kRelocJumpSlot = 1026, kRelocRelative = 1027 };

static uint32_t QueryMemory(MemoryInfo* info, uint64_t address) {
    register uint64_t x0 __asm__("x0") = (uint64_t)info;
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2") = address;
    __asm__ volatile("svc #0x6" : "+r"(x0), "=r"(x1) : "r"(x2) : "memory");
    return (uint32_t)x0;
}

__attribute__((noreturn)) static void ExitProcess(void) {
    __asm__ volatile("svc #0x7" ::: "memory");
    __builtin_unreachable();
}

static uint64_t Tag(const Module* module, uint64_t tag) {
    for (const uint64_t* entry = module->dynamic; entry[0] != kTagNull; entry += 2) {
        if (entry[0] == tag) {
            return entry[1];
        }
    }
    return 0;
}

static int SameName(const char* a, const char* b) {
    while (*a != 0 && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

// The address of `name` in the first module that defines it, or 0.
static uint64_t Lookup(const Module* modules, int count, const char* name) {
    for (int i = 0; i < count; ++i) {
        const uint64_t base = modules[i].base;
        const uint32_t* hash = (const uint32_t*)(base + Tag(&modules[i], kTagHash));
        const uint8_t* symbols = (const uint8_t*)(base + Tag(&modules[i], kTagSymtab));
        const char* strings = (const char*)(base + Tag(&modules[i], kTagStrtab));
        for (uint32_t s = 1; s < hash[1]; ++s) {  // nchain: the number of symbols
            const uint8_t* symbol = symbols + ((uint64_t)s * 24);
            const uint16_t section = *(const uint16_t*)(symbol + 6);
            if (section != 0 && (symbol[4] >> 4) != 0 && SameName(strings + *(const uint32_t*)symbol, name)) {
                return base + *(const uint64_t*)(symbol + 8);
            }
        }
    }
    return 0;
}

static int Relocate(const Module* modules, int count, const Module* module, uint64_t table, uint64_t size) {
    const uint64_t base = module->base;
    const uint8_t* symbols = (const uint8_t*)(base + Tag(module, kTagSymtab));
    const char* strings = (const char*)(base + Tag(module, kTagStrtab));
    for (uint64_t at = 0; at < size; at += 24) {
        const uint64_t* rela = (const uint64_t*)(base + table + at);
        uint64_t* place = (uint64_t*)(base + rela[0]);
        const uint32_t type = (uint32_t)rela[1];
        const uint32_t index = (uint32_t)(rela[1] >> 32);
        if (type == kRelocRelative) {
            *place = base + rela[2];
        } else if (type == kRelocGlobDat || type == kRelocJumpSlot || type == kRelocAbs64) {
            const uint64_t value =
                Lookup(modules, count, strings + *(const uint32_t*)(symbols + ((uint64_t)index * 24)));
            if (value == 0) {
                return 20;
            }
            *place = value + rela[2];
        } else {
            return 21;
        }
    }
    return 0;
}

// What the main module imports from here.
int rtld_add(int a, int b) { return a + b; }

int main(uint64_t zero, uint64_t thread) {
    uint64_t local = 0;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(local));
    if (zero != 0 || thread == 0 || *(const volatile uint32_t*)(local + 0x110) != (uint32_t)thread) {
        return 10;
    }

    Module modules[kMaxModules];
    int count = 0;
    MemoryInfo info;
    uint64_t address = 0;
    int blocks = 0;
    do {
        if (QueryMemory(&info, address) != 0) {
            return 11;
        }
        if (info.state == kStateCode && info.permission == kPermissionReadExecute) {
            const uint64_t base = info.base;
            const uint64_t mod0 = base + *(const uint32_t*)(base + 4);
            if (*(const uint32_t*)mod0 == 0x30444F4D && count < kMaxModules) {  // "MOD0"
                modules[count].base = base;
                modules[count].dynamic = (const uint64_t*)(mod0 + *(const int32_t*)(mod0 + 4));
                ++count;
            }
        }
        address = info.base + info.size;
        ++blocks;
    } while (address != 0 && blocks < 1000);
    if (address != 0 || count != 2) {
        return 12;
    }

    for (int i = 0; i < count; ++i) {
        const int relocated =
            Relocate(modules, count, &modules[i], Tag(&modules[i], kTagRela), Tag(&modules[i], kTagRelasz));
        if (relocated != 0) {
            return relocated;
        }
        const int bound =
            Relocate(modules, count, &modules[i], Tag(&modules[i], kTagJmprel), Tag(&modules[i], kTagPltrelsz));
        if (bound != 0) {
            return bound;
        }
    }

    const int result = ((int (*)(void))modules[1].base)();
    if (result != 0) {
        return result;
    }
    ExitProcess();
}
