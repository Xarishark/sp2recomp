#pragma once
#include "nvn.h"

namespace nx::nvn {
// Diagnostic only, under the GPU lock and a ReplayScope. Inspect immutable recorded
// commands; never execute them or read guest pointers. Nested lists use the replay's
// own handle cache, so inspection and replay see the same called-list snapshot.
bool submit_contains_mesh_mask(const std::vector<std::shared_ptr<CmdList>>& lists, uint64_t initial_program);
}
