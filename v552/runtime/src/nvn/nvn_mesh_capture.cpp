#include "nvn_mesh_capture.h"
#include "nvn_shaders.h"
#include "nvn_vk.h"

namespace nx::nvn {
namespace {
struct Scan {
    uint64_t program;
    bool mask_target = false;
    size_t remaining = 1'000'000;

    bool program_matches() const {
        const auto stages = program_shaders(program);
        if (!stages) return false;
        bool vs = false, fs = false;
        for (const ShaderInfo* shader : *stages) {
            if (!shader || !shader->usable) continue;
            vs |= shader->stage == ShaderStage::Vertex && shader->hash == "e3b517eaa83bc15d";
            fs |= shader->stage == ShaderStage::Fragment && shader->hash == "206cabb71894e754";
        }
        return vs && fs;
    }

    bool list(const CmdList& source, unsigned depth) {
        for (const Cmd& c : source.cmds) {
            if (!remaining) return false;
            --remaining;
            if (c.op == Cmd::SetRenderTargets) {
                mask_target = false;
                if (c.n != 1) continue;
                const Texture* t = get<Texture>(c.a[0]);
                if (!t || t->width != 128 || t->height != 128 || t->depth != 1 ||
                    t->format != 1 || !(t->flags & 0x40) || t->stride != 128) continue;
                TargetViews view{};
                if (c.blob < source.blobs.size() && source.blobs[c.blob].size() == sizeof view)
                    std::memcpy(&view, source.blobs[c.blob].data(), sizeof view);
                mask_target = view.level[0] == 0 && view.layer[0] == 0 &&
                              (view.format[0] == 0 || view.format[0] == 1);
            } else if (c.op == Cmd::BindProgram) {
                program = c.a[0];
            } else if (c.op == Cmd::CallList && depth < 8) {
                if (auto called = submit_command_list(c.a[0]); called && list(*called, depth + 1)) return true;
            } else if ((c.op == Cmd::DrawArrays || c.op == Cmd::DrawElements) &&
                       mask_target && program_matches()) {
                return true;
            }
        }
        return false;
    }
};
}

bool submit_contains_mesh_mask(const std::vector<std::shared_ptr<CmdList>>& lists, uint64_t initial_program) {
    Scan scan{initial_program};
    for (const auto& list : lists) if (list && scan.list(*list, 0)) return true;
    return false;
}
}
