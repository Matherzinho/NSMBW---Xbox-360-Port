// GuestFlat on the Xbox 360, in place of guest_flat_memory.cpp: no 4 GiB reservation (pointers are 32 bits) and no
// page protection to trap on. MEM1 and MEM2 are plain allocations; each 2 MiB of the Wii's addresses has an offset
// in g_flatOffset (guest_flat_memory.h) to where its region lives. The hardware registers at 0xCC000000-0xCDFFFFFF
// never reach this: memory_access.h sends them down the checked path first.
#include "guest_flat_memory.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

extern "C" {
#include <xsdk/kernel.h>
}

extern "C" void xsdk_log_write(const char* fmt, ...);
extern "C" int xsdk_launch(const char* path, const void* data, size_t size_bytes);

extern "C" {
uint32_t g_xnBias = 0;       // xenon_fx.h: the console's address less the Wii's, in MEM1, MEM2 and the locked cache
void XnBiasCheck(uint32_t address) {
    static uint32_t seen[64], n, calls;
    ++calls;
    const uint32_t lr = (uint32_t)(uintptr_t)__builtin_return_address(0);
    for (uint32_t i = 0; i < n; ++i) if (seen[i] == lr) return;
    if (n < 64) { seen[n++] = lr; xsdk_log_write("nsmbw360: access outside: %08X, code at %08X (%u so far)", (unsigned)address, (unsigned)lr, (unsigned)calls); }
}
}

namespace GuestFlat {
namespace {

struct Region {
    uint32_t base = 0;
    uint64_t size = 0;
    uint8_t* host = nullptr;
};

Region s_regions[16];
int s_regionCount = 0;
bool s_active = false;
uint8_t* s_mem1 = nullptr;
uint8_t* s_mem2 = nullptr;
FaultCounters s_counters;

constexpr uint64_t kMem1Bytes = 0x01800000u;   // 24 MiB
constexpr uint64_t kMem2Bytes = 0x04000000u;   // 64 MiB

// What's left of a 16 MB-page block past MEM1: the small guest regions go there (64 KB aligned).
uint8_t* s_spare = nullptr;
uint32_t s_spareBytes = 0;

// Physical memory in 16 MB pages (cached), as XPhysicalAlloc gives them; nullptr if refused.
uint8_t* AllocatePhysical16(uint64_t bytes, uint32_t& got, const char* what) {
    const uint32_t size = (uint32_t)((bytes + (16u << 20) - 1) & ~(uint64_t)((16u << 20) - 1));
    void* p = MmAllocatePhysicalMemoryEx(0, size, PAGE_READWRITE | 0x80000000u, 0, 0xFFFFFFFFu, 0);
    if (!p) { xsdk_log_write("nsmbw360: %s: 16 MB physical pages refused", what); return nullptr; }
    xsdk_log_write("nsmbw360: %s: %u MB in 16 MB physical pages at %p", what, size >> 20, p);
    std::memset(p, 0, size);
    got = size;
    return static_cast<uint8_t*>(p);
}

// Large pages straight from the kernel: 16 MB, else 64 KB; nullptr when neither is there.
uint8_t* AllocateLarge(uint64_t bytes, const char* what) {
    {
        const bool mem1 = std::strcmp(what, "MEM1") == 0, mem2 = std::strcmp(what, "MEM2") == 0;
        if (!mem1 && !mem2 && s_spare) {
            const uint32_t need = (uint32_t)((bytes + 0xFFFF) & ~(uint64_t)0xFFFF);
            if (need <= s_spareBytes) {
                uint8_t* p = s_spare;
                s_spare += need;
                s_spareBytes -= need;
                xsdk_log_write("nsmbw360: %s: %u KB in MEM1's 16 MB pages at %p", what, need >> 10, p);
                std::memset(p, 0, need);
                return p;
            }
        }
        if (mem1 || mem2) {
            uint32_t got = 0;
            if (uint8_t* p = AllocatePhysical16(bytes, got, what)) {
                if (mem1 && got > bytes) { s_spare = p + ((bytes + 0xFFFF) & ~(uint64_t)0xFFFF); s_spareBytes = got - (uint32_t)((bytes + 0xFFFF) & ~(uint64_t)0xFFFF); }
                return p;
            }
        }
    }
    static const uint32_t kTries[2][2] = {{0x20000000u | 0x80000000u, 16u << 20}, {0x20000000u, 64u << 10}};
    for (const auto& tr : kTries) {
        void* base = nullptr;
        uint32_t size = (uint32_t)((bytes + tr[1] - 1) & ~(uint64_t)(tr[1] - 1));
        const NTSTATUS st = NtAllocateVirtualMemory(&base, &size, MEM_RESERVE | MEM_COMMIT | tr[0], PAGE_READWRITE, 0);
        if (NT_SUCCESS(st) && base) {
            xsdk_log_write("nsmbw360: %s: %u MB in %u KB pages at %p", what, size >> 20, tr[1] >> 10, base);
            std::memset(base, 0, size);
            return static_cast<uint8_t*>(base);
        }
        xsdk_log_write("nsmbw360: %s: %u KB pages refused (0x%08X)", what, tr[1] >> 10, (unsigned)st);
    }
    return nullptr;
}

#if defined(XN_BIAS_ONE)
uint8_t* s_locked = nullptr;     // the locked cache, at g_xnBias from 0xE0000000
uint8_t* AllocatePhysicalAt(uint32_t physical, uint32_t bytes) {
    void* const p = MmAllocatePhysicalMemoryEx(0, bytes, PAGE_READWRITE | 0x80000000u, physical, physical + bytes - 1, 0);
    if (p == nullptr) return nullptr;
    if (((uint32_t)(uintptr_t)p & 0x1FFFFFFFu) != physical) { MmFreePhysicalMemory(0, p); return nullptr; }
    return static_cast<uint8_t*>(p);
}
// MEM1 and MEM2 256 MB apart, and room for the locked cache; false when no place has all three.
bool AllocateTogether(uint32_t mem1, uint32_t mem2, uint32_t locked) {
    constexpr uint32_t kPage = 16u << 20;
    mem1 = (mem1 + kPage - 1) & ~(kPage - 1);
    mem2 = (mem2 + kPage - 1) & ~(kPage - 1);
    for (uint32_t at = 0; at + 0x10000000u + mem2 <= 0x20000000u; at += kPage) {
        uint8_t* const a = AllocatePhysicalAt(at, mem1);
        if (a == nullptr) continue;
        uint8_t* const b = AllocatePhysicalAt(at + 0x10000000u, mem2);
        if (b != nullptr && b == a + 0x10000000u) {
            const uint32_t bias = (uint32_t)(uintptr_t)a - 0x80000000u;
            void* base = reinterpret_cast<void*>(0xE0000000u + bias);
            void* const want = base;
            uint32_t size = (locked + 0xFFFFu) & ~0xFFFFu;
            const NTSTATUS st = NtAllocateVirtualMemory(&base, &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0);
            if (NT_SUCCESS(st) && base == want) {
                std::memset(a, 0, mem1);
                std::memset(b, 0, mem2);
                std::memset(base, 0, size);
                s_mem1 = a;
                s_mem2 = b;
                s_locked = static_cast<uint8_t*>(base);
                g_xnBias = bias;
                // What is left of MEM1's pages, for small regions, past the 2 MB one that comes right after MEM1.
                s_spare = a + kMem1Bytes + 0x200000;
                s_spareBytes = mem1 - (uint32_t)kMem1Bytes - 0x200000;
                xsdk_log_write("nsmbw360: MEM1 at %p, MEM2 at %p, locked cache at %p: one offset, %08X", a, b, base, (unsigned)bias);
                return true;
            }
            xsdk_log_write("nsmbw360: the locked cache can't be at %p (0x%08X)", want, (unsigned)st);
        }
        if (b != nullptr) MmFreePhysicalMemory(0, b);
        MmFreePhysicalMemory(0, a);
    }
    return false;
}
#endif

uint8_t* Allocate(uint64_t bytes, const char* what) {
    {
        static const bool small = [] { FILE* f = std::fopen("game:\\zsmallpages.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (!small) if (uint8_t* p = AllocateLarge(bytes, what)) return p;
    }
    // 64 KiB alignment: the console's large pages, and every guest page boundary lines up with a host one.
    // xsdk has no posix_memalign: a little more, aligned by hand, never freed.
    void* raw = std::malloc(static_cast<size_t>(bytes) + 0x10000);
    if (!raw) {
        xsdk_log_write("nsmbw360: can't allocate %s (%u KB)", what, static_cast<unsigned>(bytes >> 10));
        throw std::runtime_error("guest memory allocation failed");
    }
    void* p = reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(raw) + 0xFFFF) & ~static_cast<uintptr_t>(0xFFFF));
    std::memset(p, 0, static_cast<size_t>(bytes));
    return static_cast<uint8_t*>(p);
}

} // namespace

bool IsActive() { return s_active; }

void Initialize(const std::vector<RegionRequest>& regions) {
    // As big as the largest region each backs: the runtime asks for 128 MiB of MEM2, more than the Wii's 64.
    uint64_t mem1Bytes = kMem1Bytes, mem2Bytes = kMem2Bytes;
    for (const RegionRequest& r : regions) {
        if (r.backing == Backing::Mem1 && r.size > mem1Bytes) mem1Bytes = r.size;
        if (r.backing == Backing::Mem2 && r.size > mem2Bytes) mem2Bytes = r.size;
    }
#if defined(XN_BIAS_ONE)
    if (!s_mem1) {
        uint32_t locked = 0;
        for (const RegionRequest& r : regions) if (r.base == 0xE0000000u) locked = (uint32_t)r.size;
        static const bool other = [] { FILE* f = std::fopen("game:/ztabela.txt", "rb"); if (f) std::fclose(f); return f != nullptr; }();
        if (other || mem1Bytes > 32u << 20 || !AllocateTogether((uint32_t)mem1Bytes, (uint32_t)mem2Bytes, locked)) {
            xsdk_log_write("nsmbw360: MEM1 and MEM2 not at one offset%s: starting NSMBW360-tabela.xex", other ? " (ztabela.txt)" : "");
            const int r = xsdk_launch("game:\\NSMBW360-tabela.xex", nullptr, 0);
            xsdk_log_write("nsmbw360: it didn't start (%d): NSMBW360-tabela.xex must be beside this one", r);
            throw std::runtime_error("no memory at one offset");
        }
    }
#endif
    if (!s_mem1) s_mem1 = Allocate(mem1Bytes, "MEM1");
    if (!s_mem2) s_mem2 = Allocate(mem2Bytes, "MEM2");
    for (const RegionRequest& r : regions) {
        if (s_regionCount == 16) break;
        uint8_t* host = nullptr;
        if (r.backing == Backing::Mem1) host = s_mem1;
        else if (r.backing == Backing::Mem2) host = s_mem2;
#if defined(XN_BIAS_ONE)
        else if (r.base == 0xE0000000u) host = s_locked;
        else if (r.base >= 0x81800000u && r.base + r.size <= 0x82000000u) host = s_mem1 + (r.base - 0x80000000u);
#endif
        else host = Allocate(r.size, "a guest region");
        // Every 2 MiB slot the region touches. A region must start on a slot, which every Wii region does, so no
        // two share one.
        if (r.base & 0x1FFFFFu) {
            xsdk_log_write("nsmbw360: guest region %08x doesn't start on 2 MiB", r.base);
            throw std::runtime_error("guest region not on a slot");
        }
        for (uint64_t s = r.base >> 21; s <= (r.base + r.size - 1) >> 21; ++s)
            g_flatOffset[s] = reinterpret_cast<uintptr_t>(host) - r.base;
        s_regions[s_regionCount++] = Region{r.base, r.size, host};
        xsdk_log_write("nsmbw360: guest %08x-%08x at host %p", r.base, static_cast<unsigned>(r.base + r.size - 1), host);
    }
    // A null pointer less a little, plus a displacement (xenon_fx.h looks up the register alone): wraps into low memory.
    g_flatOffset[2047] = g_flatOffset[0];
    s_active = true;
}

uint8_t* HostPointer(uint32_t guestAddress) {
    for (int i = 0; i < s_regionCount; ++i) {
        const Region& r = s_regions[i];
        if (guestAddress >= r.base && guestAddress - r.base < r.size) return r.host + (guestAddress - r.base);
    }
    return nullptr;
}

// No page protection here: EFB copies read back by the CPU and writes over code aren't trapped.
void ProtectDeferredRange(uint32_t, size_t) {}
void UnprotectDeferredRange(uint32_t, size_t) {}
void RegisterExecutableRange(uint32_t, uint32_t) {}

FaultCounters Counters() { return s_counters; }
void LogFaultSummary() noexcept {}
bool HandleAccessViolation(void*, bool) noexcept { return false; }

} // namespace GuestFlat
