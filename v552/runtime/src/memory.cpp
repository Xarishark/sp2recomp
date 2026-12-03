// Guest address space on the host: fixed reserved ranges, commit on demand, and a Horizon-style memory map
// for svcQueryMemory.
#include <map>
#include <mutex>

#include <nx/runtime.h>

#include "platform.h"

namespace nx {

// PATCH-ALIAS-FALLBACK: the base the alias range was actually reserved at (kAliasBase unless the host already
// held that address space). svcGetInfo reports this, so the guest sees a consistent map.
uint64_t g_alias_base = kAliasBase;
uint64_t g_stack_base = kStackBase;

namespace {

std::mutex g_vm_lock;
std::map<uint64_t, VmInfo> g_vm;  // start -> block (non-overlapping; gaps are free)
uint64_t g_kernel_next = kKernelBase;

void reserve(uint64_t addr, uint64_t size, const char* what) {
    if (!plat::reserve(addr, size))
        fatal("cannot reserve %s at %llx (+%llx): the range is in use", what, (unsigned long long)addr,
              (unsigned long long)size);
}

// PATCH-ALIAS-FALLBACK: the alias range is 64 GiB of pure ADDRESS SPACE, and on a desktop the host can already
// hold a mapping inside 0x58_0000_0000..0x68_0000_0000 even when plenty of RAM is free (a browser's V8 cage is
// the usual culprit - it reserves tens of GiB of pointer-compression space). When that happens the single
// hard-coded base made boot unconditionally fatal, which is what hit this machine twice in a row:
//   "win: reserve 5800000000..6800000000 (65536 MB) failed: error 487"
// with no sp2.exe running at all. The port already treats a taken THUNK range as non-fatal (see memory_init);
// the alias range is the one guest-visible region that can move, because the guest only learns its address from
// svcGetInfo (svc_process.cpp case 2 returns kAliasBase), so a different base is transparent to the game.
// Try the canonical base first, then a list of alternatives below the stack range, and only fail if none work.

// Try the canonical base, then alternatives, for a fixed range the guest can be told about. Returns the base used,
// or 0. Offsets are 8 GiB apart: large enough to clear a typical host mapping, small enough to stay in the 39-bit
// user space this port keeps below kModuleBase.
uint64_t reserve_shifted(uint64_t want, uint64_t size, const char* what) {
    const uint64_t candidates[] = {
        want,
        0x5800000000ull, 0x4800000000ull, 0x3800000000ull, 0x2800000000ull,
        0x1800000000ull, 0x1000000000ull, 0x0800000000ull, 0x0400000000ull,
    };
    for (uint64_t base : candidates) {
        if (base + size > kModuleBase) continue;  // must stay clear of the modules
        if (plat::reserve(base, size)) {
            if (base != want)
                log("memory: %s range moved to %llx (+%llx): %llx was in use on this host", what,
                    (unsigned long long)base, (unsigned long long)size, (unsigned long long)want);
            return base;
        }
    }
    return 0;
}

bool reserve_alias() {
    uint64_t base = reserve_shifted(kAliasBase, kAliasSize, "alias");
    if (!base) return false;
    g_alias_base = base;
    return true;
}

}  // namespace

void memory_init() {
    reserve(kModuleBase, 0x20000000, "modules");
    reserve(kHeapBase, kHeapMax, "heap");
    if (!reserve_alias())
        fatal("cannot reserve the alias range at any candidate base (%llx first, %llx bytes)",
              (unsigned long long)kAliasBase, (unsigned long long)kAliasSize);
    g_stack_base = reserve_shifted(kStackBase, kStackSize, "stack");
    if (!g_stack_base) fatal("cannot reserve the stack range at any candidate base");
    reserve(kKernelBase, kKernelSize, "kernel");
    // The thunk range only names HLE functions: calls to it are dispatched by address (loader.cpp) and nothing is ever
    // mapped, read or run there, so a host mapping already in it is harmless. On a POCO F6 (Android 15, Adreno 735,
    // Xiaomi 24069PC21G) something sat at 0x6F00000000 and this was fatal: the app closed as soon as the game started.
    if (!plat::reserve(kThunkBase, kThunkSize))
        log("memory: thunk range %llx (+%llx) already in use on this device: not reserved (only an address range for "
            "HLE calls, never mapped)", (unsigned long long)kThunkBase, (unsigned long long)kThunkSize);
    // Only the alias and stack regions are free for the guest to pick addresses in (nn::os maps shared memory,
    // transfer memory and thread stacks at random free addresses); everything else is reported inaccessible.
    uint64_t end = kAddressSpaceBase + kAddressSpaceSize;
    vm_set(kAddressSpaceBase, g_alias_base - kAddressSpaceBase, kMemInaccessible, 0);
    if (g_alias_base + kAliasSize < g_stack_base)  // Android/fallback: the alias sits below the modules
        vm_set(g_alias_base + kAliasSize, g_stack_base - (g_alias_base + kAliasSize), kMemInaccessible, 0);
    vm_set(g_stack_base + kStackSize, end - (g_stack_base + kStackSize), kMemInaccessible, 0);
}

bool commit(uint64_t addr, uint64_t size) {
    return plat::commit(addr, size);
}

void decommit(uint64_t addr, uint64_t size) {
    plat::decommit(addr, size);
}

uint64_t kernel_alloc(uint64_t size, uint64_t align) {
    std::lock_guard lk(g_vm_lock);
    uint64_t a = (g_kernel_next + align - 1) & ~(align - 1);
    size = (size + 0xFFF) & ~0xFFFull;
    if (a + size > kKernelBase + kKernelSize) fatal("kernel region exhausted");
    g_kernel_next = a + size;
    if (!commit(a, size)) fatal("kernel_alloc commit failed");
    return a;
}

void vm_set(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    std::lock_guard lk(g_vm_lock);
    uint64_t end = addr + size;
    // Cut overlapping blocks.
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (p->second.addr + p->second.size > addr) it = p;
    }
    while (it != g_vm.end() && it->second.addr < end) {
        VmInfo b = it->second;
        it = g_vm.erase(it);
        if (b.addr < addr) g_vm[b.addr] = {b.addr, addr - b.addr, b.state, b.perm};
        if (b.addr + b.size > end) g_vm[end] = {end, b.addr + b.size - end, b.state, b.perm};
    }
    if (state != kMemFree) g_vm[addr] = {addr, size, state, perm};
}

VmInfo vm_query(uint64_t addr) {
    std::lock_guard lk(g_vm_lock);
    auto it = g_vm.upper_bound(addr);
    uint64_t gap_end = it == g_vm.end() ? kAddressSpaceBase + kAddressSpaceSize : it->first;
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (addr < p->second.addr + p->second.size) return p->second;
        uint64_t gap_start = p->second.addr + p->second.size;
        return {gap_start, gap_end - gap_start, kMemFree, 0};
    }
    uint64_t gap_start = addr < kAddressSpaceBase ? 0 : kAddressSpaceBase;
    if (addr < kAddressSpaceBase) gap_end = kAddressSpaceBase;
    return {gap_start, gap_end - gap_start, kMemFree, 0};
}

}  // namespace nx
