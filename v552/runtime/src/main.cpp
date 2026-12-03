// v5.5.2 boot: let its SDK run nninitStartup, then initialize its two modules
// immediately before nnMain. No v1.0.0 addresses or six-module fallback apply.
#include <cstdlib>
#include <cstring>

#include <nx/game.h>
#include <nx/runtime.h>
#include <nx/tutorial_skip.h>

#include "kernel.h"
#include "platform.h"

extern const nx::ModuleInfo nx_module_main;
extern const nx::ModuleInfo nx_module_sdk;

namespace nx {

uint64_t mrs(CPU& c, uint32_t sysreg) {
    switch (sysreg) {
        case 0xDF02: case 0xDF01: return system_tick();
        case 0xDF00: return 19200000;
        case 0xD807: return 4;
        case 0xC000: return 0x411FD071;
        case 0xD801: return 0x8444C004;
        default:
            log("mrs %#x at lr %s", sysreg, describe(c.x[30]).c_str());
            return 0;
    }
}

void msr(CPU& c, uint32_t sysreg, uint64_t value) {
    log("msr %#x = %llx at lr %s", sysreg, (unsigned long long)value, describe(c.x[30]).c_str());
}

static uint64_t function(const ModuleInfo& m, const char* name) {
    for (size_t k = 0; k < m.symbol_count; ++k) {
        const Symbol& s = m.symbols[k];
        if (!s.imported && s.type == 2 && std::strcmp(s.name, name) == 0)
            return m.base + s.value;
    }
    fatal("%s: required function %s not found", m.name, name);
}

static void init_module(CPU& c, const ModuleInfo& m) {
    uint64_t saved[13];
    for (int r = 19; r <= 31; ++r) saved[r - 19] = c.x[r];
    uint64_t init = function(m, "_init");
    log("%s: initializing at %s (%zu constructors)", m.name, describe(init).c_str(), m.init_count);
    // This build's _init already walks init_array. Calling it separately would
    // register statics twice and can create cyclic intrusive lists.
    call(c, init);
    for (int r = 19; r <= 31; ++r) c.x[r] = saved[r - 19];
    log("%s: initialization returned", m.name);
}

static void rtld_init(CPU&) {}
static void rtld_fini(CPU&) {}

static void nn_main(CPU& c) {
    // nn::init::Start has already called the SDK initialization and the game's
    // real nninitStartup (including its allocator). Do not run either twice.
    init_module(c, nx_module_sdk);
    init_module(c, nx_module_main);
    game::after_init();
    log("entering v5.5.2 nnMain");
    call(c, function(nx_module_main, "nnMain"));
}

static void long_jmp(CPU& c) { throw LongJmp{c.x[0], uint32_t(c.x[1])}; }
static void process_return(CPU&) {
    log("nn::init::Start returned");
    plat::exit_process(0);
}

NX_HLE("nnMain", nn_main);
NX_HLE("longjmp", long_jmp);
NX_HLE("_longjmp", long_jmp);
NX_HLE("__rtld_init", rtld_init);
NX_HLE("__rtld_fini", rtld_fini);
NX_HLE("__process_return", process_return);

void boot() {
    if (const char* t = std::getenv("NX_TRACE")) g_trace = *t == '1';
    if (plat::setting("trace") == "1") g_trace = true;
    log("Splatoon 2 v5.5.2 development build (592c7051a4e620563d0296096d8f0ac5)");
    tutorial_skip_prepare(plat::data_root());
    memory_init();
    kernel_init();
    const ModuleInfo* mods[] = {&nx_module_main, &nx_module_sdk};
    load_modules(mods, 2, plat::data_root() + "/analysis");
    uint32_t main_thread = create_main_thread(16ull << 20);
    CPU& c = current_cpu();
    c.x[0] = main_thread;
    c.x[1] = nx_module_main.base;
    c.x[2] = hle_address("__rtld_init");
    c.x[3] = hle_address("__rtld_fini");
    c.x[30] = hle_address("__process_return");
    uint64_t start = function(nx_module_sdk, "_ZN2nn4init5StartEmmPFvvES2_");
    log("entering nn::init::Start at %s", describe(start).c_str());
    call(c, start);
    log("returned from nn::init::Start");
}

}  // namespace nx
