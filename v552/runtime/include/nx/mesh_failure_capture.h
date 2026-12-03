#pragma once
#include <nx/cpu.h>

namespace nx {
// Opt-in, best-effort diagnostics for the pinned v5.5.2 pool-null crash only.
// Never changes guest memory/registers or suppresses the original exception.
bool capture_mesh_failure(const CPU& cpu, uint64_t fault_address) noexcept;
}
