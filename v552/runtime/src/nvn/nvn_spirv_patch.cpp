// Vertex inputs with integer formats (docs/nvn/DEBUG.md #20). The offline translator declares every vertex input as a
// float vec4 (TRANSLATOR.md, "What only the runtime knows"): on Maxwell an attribute of an integer format arrives in
// the shader as the integer's bits, and the code reinterprets them (skinning: `floatBitsToInt(blend_index) * 48`).
// With a float input, Vulkan/Metal convert the integer to a float value (3 -> 3.0 = 0x40400000), so every bone index
// was garbage and skinned models (every character) were drawn with matrices read from past the palette.
//
// patch_int_inputs() rewrites a module so the chosen locations are declared as ivec4/uvec4 and every load is bitcast
// back to the float the rest of the code expects: the Maxwell semantics exactly.
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "nvn_pipeline.h"

namespace nx::nvn {

namespace {

enum : uint32_t {
    OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypePointer = 32, OpFunction = 54, OpVariable = 59,
    OpLoad = 61, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpDecorate = 71, OpBitcast = 124,
    DecorationLocation = 30, StorageInput = 1,
};

struct Inst {
    size_t at;  // word index
    uint32_t op, len;
};

// True if the instruction at `w` passes pointer `id` to something other than a load or an access chain: OpStore,
// OpCopyMemory, OpFunctionCall, OpCopyObject, OpPtrAccessChain, OpExtInst (InterpolateAt*); with `load`, OpLoad too.
// Only operand positions that hold ids are compared (a literal, such as an OpExtInst number, can equal the id).
bool other_pointer_use(const uint32_t* w, uint32_t op, uint32_t len, uint32_t id, bool load) {
    auto any = [&](uint32_t from, uint32_t to) {
        for (uint32_t k = from; k < std::min(to, len); k++)
            if (w[k] == id) return true;
        return false;
    };
    switch (op) {
        case 61: return load && any(3, 4);                    // OpLoad: the pointer
        case 62: case 63: return any(1, 3);                   // OpStore, OpCopyMemory: the two operands
        case 57: case 12: return any(op == 57 ? 4 : 5, len);  // OpFunctionCall, OpExtInst: the arguments
        case 83: case 67: return any(3, len);                 // OpCopyObject, OpPtrAccessChain
        default: return false;
    }
}

}  // namespace

// 0 float (as is), 1 unsigned integer bits, 2 signed integer bits.
uint32_t integer_format_kind(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT:
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
            return 1;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_A2B10G10R10_SINT_PACK32:
            return 2;
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32B32A32_UINT:
            return 1;
        case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32A32_SINT:
            return 2;
        default: return 0;
    }
}

uint32_t vertex_int_kind(uint32_t nvn_format) {
    VkFormat format = vk_vertex_format(nvn_format);
    if (nvn_format >= 0x55 && nvn_format <= 0x68) {
        switch (format) {
            case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32_UINT:
            case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
            case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32A32_SINT:
                return 0;  // 32-bit "scaled" wants the value, not its integer bits.
            default: break;
        }
    }
    return integer_format_kind(format);
}

// Maxwell carries raw register bits across integer interfaces. Patch both directions at that boundary:
// integer vertex loads are bitcast to float; float fragment stores are bitcast to integer, never converted.
static bool patch_integer_io(const std::vector<uint32_t>& in, const uint8_t kinds[16],
                             std::vector<uint32_t>& out, uint32_t storage) {
    if (in.size() < 5 || in[0] != 0x07230203 || !in[3] || in[3] > (1u << 20)) return false;
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) return false;
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    uint32_t bound = in[3];
    std::map<uint32_t, uint32_t> location;               // id -> Location
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> ints;  // (width, signed) -> id
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> vecs;  // (component, count) -> id
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> ptrs;  // (storage, pointee) -> id
    std::map<uint32_t, size_t> defined_at;               // type id -> word index
    uint32_t f32 = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpDecorate && n.len >= 4 && w[2] == DecorationLocation) location[w[1]] = w[3];
        else if (n.op == OpTypeInt && n.len == 4) ints[{w[2], w[3]}] = w[1];
        else if (n.op == OpTypeFloat && n.len == 3 && w[2] == 32) f32 = w[1];
        else if (n.op == OpTypeVector && n.len == 4) vecs[{w[2], w[3]}] = w[1];
        else if (n.op == OpTypePointer && n.len == 4) ptrs[{w[2], w[3]}] = w[1];
        if (n.op >= OpTypeInt && n.op <= OpTypePointer) {
            if (n.len < 2) return false;
            defined_at[w[1]] = n.at;
        }
    }
    if (!f32) return false;
    uint32_t v4f = vecs.count({f32, 4}) ? vecs[{f32, 4}] : 0;
    uint32_t ptr_v4f = v4f && ptrs.count({storage, v4f}) ? ptrs[{storage, v4f}] : 0;
    if (!ptr_v4f) return false;

    // The interface variables to change, and the types they need.
    std::map<uint32_t, uint32_t> patched;  // variable or access chain id -> signedness (0 unsigned, 1 signed)
    std::set<uint32_t> scalar_pointers;
    size_t insert_at = in.size();          // the new types go right before the first patched variable
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op != OpVariable || n.len < 4 || w[3] != storage || w[1] != ptr_v4f) continue;
        auto l = location.find(w[2]);
        if (l == location.end() || l->second >= 16 || !kinds[l->second]) continue;
        patched[w[2]] = kinds[l->second] == 2 ? 1 : 0;
        insert_at = std::min(insert_at, n.at);
    }
    if (patched.empty()) return false;
    std::vector<uint32_t> types;
    struct Types { uint32_t scalar, vec4, ptr_scalar, ptr_vec4; } t[2] = {};
    bool ok = true;  // false if an existing type we reuse is declared after the insertion point
    for (uint32_t s = 0; s < 2; s++) {
        bool used = false;
        for (auto& p : patched) used |= p.second == s;
        if (!used) continue;
        auto get = [&](auto& table, std::pair<uint32_t, uint32_t> key, uint32_t op, uint32_t a, uint32_t b) {
            auto it = table.find(key);
            if (it != table.end()) {
                if (defined_at.count(it->second) && defined_at[it->second] > insert_at) ok = false;
                return it->second;
            }
            uint32_t id = bound++;
            types.insert(types.end(), {(4u << 16) | op, id, a, b});
            table[key] = id;
            return id;
        };
        t[s].scalar = get(ints, {32, s}, OpTypeInt, 32, s);
        t[s].vec4 = get(vecs, {t[s].scalar, 4}, OpTypeVector, t[s].scalar, 4);
        t[s].ptr_scalar = get(ptrs, {storage, t[s].scalar}, OpTypePointer, storage, t[s].scalar);
        t[s].ptr_vec4 = get(ptrs, {storage, t[s].vec4}, OpTypePointer, storage, t[s].vec4);
    }

    if (!ok) return false;
    out.assign(in.begin(), in.begin() + 5);
    std::vector<uint32_t> instruction; // PATCH-SPIRV-FIRST-USE: retain scratch capacity across instructions
    for (const Inst& n : insts) {
        if (n.at == insert_at) out.insert(out.end(), types.begin(), types.end());
        instruction.assign(in.begin() + n.at, in.begin() + n.at + n.len);
        auto& w = instruction;
        if (n.op == OpVariable && patched.count(w[2])) {
            w[1] = t[patched[w[2]]].ptr_vec4;
        } else if ((n.op == OpAccessChain || n.op == OpInBoundsAccessChain) && n.len >= 4 && patched.count(w[3])) {
            uint32_t s = patched[w[3]];
            if (n.len != 5 || scalar_pointers.count(w[3])) return false;  // exactly one vec4 component
            w[1] = t[s].ptr_scalar;  // one index into a vec4: a scalar
            patched[w[2]] = s;
            scalar_pointers.insert(w[2]);
        } else if (n.op == OpLoad && n.len >= 4 && patched.count(w[3])) {
            uint32_t s = patched[w[3]], type = w[1], result = w[2], loaded = bound++;
            w[1] = type == v4f ? t[s].vec4 : t[s].scalar;
            w[2] = loaded;
            out.insert(out.end(), w.begin(), w.end());
            out.insert(out.end(), {(4u << 16) | OpBitcast, type, result, loaded});
            continue;
        } else if (storage == 3 && n.op == 62 && n.len >= 3 && patched.count(w[1])) {
            uint32_t s = patched[w[1]], cast = bound++;
            uint32_t type = scalar_pointers.count(w[1]) ? t[s].scalar : t[s].vec4;
            out.insert(out.end(), {(4u << 16) | OpBitcast, type, cast, w[2]});
            w[2] = cast;
        } else if (n.op == 62 || n.op == 63 || n.op == 57 || n.op == 83 || n.op == 67) {
            // OpStore, OpCopyMemory, OpFunctionCall, OpCopyObject, OpPtrAccessChain on a patched pointer would keep
            // the float type (the translator emits none of them for inputs): leave this module as it is.
            for (uint32_t k = 1; k < n.len; k++)
                if (patched.count(w[k])) return false;
        }
        out.insert(out.end(), w.begin(), w.end());
    }
    out[3] = bound;
    return true;
}

bool patch_int_inputs(const std::vector<uint32_t>& in, const uint8_t kinds[16], std::vector<uint32_t>& out) {
    return patch_integer_io(in, kinds, out, StorageInput);
}

bool patch_int_outputs(const std::vector<uint32_t>& in, const uint8_t kinds[16], std::vector<uint32_t>& out) {
    return patch_integer_io(in, kinds, out, 3);  // StorageClass Output
}

// ---- constant buffer reads past the bound size ------------------------------------------------------------------
// On Maxwell a constant buffer read past the bound size returns 0. The translator declares every bank as vec4[4096] and
// Metal checks nothing, so a computed index past the data reads whatever follows in the upload buffer. Wonder's lit
// materials (uber/agl fragment shaders) loop over a screen tile's light list in c[8]: the tile comes from gl_FragCoord
// scaled for a 384x216 grid (c[6][62].zw = 1/384, 1/216), so a 1920x1080 pass computes tiles up to ~800 while the bound
// list (0xb000 bytes) holds 144. The game relies on those reads returning 0 (no lights); here they returned garbage
// light counts, the loop ran for billions of iterations and Metal killed the command buffer (GPU hang ->
// VK_ERROR_DEVICE_LOST): the picture froze at the first talking-flower balloon of the prologue course while the game
// (and its sound) ran on (docs/nvn/DEBUG.md #21). Fix: the array index of such reads is clamped to 4095 (UMin: negative
// indices clamp too) and those bindings are bound zero-padded to 64 KB, so every read past the data returns 0.
bool clamp_uniform_indices(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, uint64_t* bindings) {
    enum : uint32_t {
        OpExtInstImport = 11, OpExtInst = 12, OpConstant = 43, OpStore = 62, OpDecorate = 71, OpLabel = 248,
        DecorationBinding = 33, DecorationDescriptorSet = 34, StorageUniform = 2, GlslUMin = 38,
    };
    if (bindings) *bindings = 0;
    if (in.size() < 5) return false;
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) return false;
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    uint32_t glsl = 0, bound = in[3];
    // PATCH-SPIRV-FIRST-USE: only access-chain indices need a result-type lookup.
    std::set<uint32_t> index_ids;
    for (const Inst& n : insts)
        if ((n.op == OpAccessChain || n.op == OpInBoundsAccessChain) && n.len >= 6)
            index_ids.insert(in[n.at + 5]);
    std::map<uint32_t, uint32_t> binding, set, type_of;  // id -> Binding, DescriptorSet, value type
    std::map<uint32_t, uint32_t> ints;                    // int type id -> its 4095 constant (0: none yet)
    std::map<uint32_t, bool> uniform_var, constant;
    size_t first_function = in.size();
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpExtInstImport && n.len >= 3 &&
            std::strcmp(reinterpret_cast<const char*>(w + 2), "GLSL.std.450") == 0)
            glsl = w[1];
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecorationBinding) binding[w[1]] = w[3];
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecorationDescriptorSet) set[w[1]] = w[3];
        else if (n.op == OpTypeInt && n.len == 4 && w[2] == 32) ints.emplace(w[1], 0);
        else if (n.op == OpVariable && n.len >= 4 && w[3] == StorageUniform) uniform_var[w[2]] = true;
        else if (n.op == OpConstant && n.len >= 4) {
            constant[w[2]] = true;
            if (ints.count(w[1]) && w[3] == 4095) ints[w[1]] = w[2];
        } else if (n.op == OpFunction) first_function = std::min(first_function, n.at);
        // Values inside functions: <op> <type> <id> (the few instructions without a result are skipped).
        if (n.at > first_function && n.len >= 3 && n.op != OpStore && n.op != OpDecorate && n.op != OpLabel &&
            n.op != OpFunction && (n.op < 246 || n.op > 256))
            if (index_ids.count(w[2])) type_of.emplace(w[2], w[1]); // PATCH-SPIRV-FIRST-USE
    }
    if (!glsl) return false;
    // The chains to clamp: base a set 0 uniform variable, then member 0, then a computed array index.
    std::map<size_t, uint32_t> clamp;  // word index of the chain -> index type
    uint64_t mask = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if ((n.op != OpAccessChain && n.op != OpInBoundsAccessChain) || n.len < 6 || !uniform_var.count(w[3])) continue;
        if (constant.count(w[5]) || set[w[3]] != 0 || !binding.count(w[3]) || binding[w[3]] >= 64) continue;
        auto t = type_of.find(w[5]);
        if (t == type_of.end() || !ints.count(t->second)) continue;
        clamp[n.at] = t->second;
        mask |= 1ull << binding[w[3]];
    }
    if (bindings) *bindings = mask;
    if (clamp.empty()) return false;
    std::vector<uint32_t> constants;
    for (auto& [type, id] : ints)
        if (!id) {
            id = bound++;
            constants.insert(constants.end(), {(4u << 16) | OpConstant, type, id, 4095});
        }
    out.assign(in.begin(), in.begin() + 5);
    std::vector<uint32_t> instruction; // PATCH-SPIRV-FIRST-USE: retain scratch capacity across instructions
    for (const Inst& n : insts) {
        if (n.at == first_function) out.insert(out.end(), constants.begin(), constants.end());
        instruction.assign(in.begin() + n.at, in.begin() + n.at + n.len);
        auto& w = instruction;
        if (auto c = clamp.find(n.at); c != clamp.end()) {
            uint32_t clamped = bound++;
            out.insert(out.end(), {(7u << 16) | OpExtInst, c->second, clamped, glsl, GlslUMin, w[5], ints[c->second]});
            w[5] = clamped;
        }
        out.insert(out.end(), w.begin(), w.end());
    }
    out[3] = bound;
    return true;
}

// ---- shared memory sized by the translator's default -------------------------------------------------------------
// The translator sizes a compute shader's shared memory with IGpuAccessor.QueryComputeSharedMemorySize(), which the
// harness does not answer: Ryujinx's default is 0xc000, so all 21 of Wonder's compute shaders that use shared memory
// declare uint[12288] (48 KB), past the M1's 32 KB of threadgroup memory, and Metal refuses the pipeline. The size
// the NVN compiler gave the program is in the control section (+0x754: 384..2312 bytes in Wonder; 0 exactly for the
// shaders without shared memory), the size Maxwell allocates per work group (docs/nvn/DEBUG.md #23).
// resize_shared_memory() redeclares the Workgroup array with ceil(bytes / 4) elements. Only shrinks.
bool resize_shared_memory(const std::vector<uint32_t>& in, uint32_t bytes, std::vector<uint32_t>& out) {
    enum : uint32_t { OpTypeArray = 28, OpConstant = 43, StorageWorkgroup = 4 };
    if (in.size() < 5 || !bytes) return false;
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) return false;
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> constant, array, ptr;  // id -> (type, value) / (elem, length id)
    std::map<uint32_t, uint32_t> int_width;                                  //   / (storage, pointee)
    uint32_t var = 0, count = 0;
    size_t var_at = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpTypeInt && n.len == 4) int_width[w[1]] = w[2];
        else if (n.op == OpConstant && n.len == 4) constant[w[2]] = {w[1], w[3]};
        else if (n.op == OpTypeArray && n.len == 4) array[w[1]] = {w[2], w[3]};
        else if (n.op == OpTypePointer && n.len == 4) ptr[w[1]] = {w[2], w[3]};
        else if (n.op == OpVariable && n.len >= 4 && w[3] == StorageWorkgroup) var = w[2], var_at = n.at, count++;
    }
    if (count != 1) return false;  // none, or several (the translator declares one): leave the module as it is
    auto p = ptr.find(in[var_at + 1]);
    if (p == ptr.end()) return false;
    auto a = array.find(p->second.second);
    if (a == array.end() || int_width[a->second.first] != 32) return false;  // uint[N]
    auto c = constant.find(a->second.second);
    uint32_t elems = (bytes + 3) / 4;
    if (c == constant.end() || elems >= c->second.second) return false;
    // Uses other than access chains (a load or copy of the whole array) would need the old type.
    // (OpLoad, OpStore, OpCopyMemory, OpFunctionCall, OpCopyObject, OpPtrAccessChain; the translator emits none.)
    for (const Inst& n : insts)
        if (other_pointer_use(&in[n.at], n.op, n.len, var, true)) return false;
    uint32_t bound = in[3], length = bound++, type = bound++, pointer = bound++;
    out.assign(in.begin(), in.begin() + var_at);
    out.insert(out.end(), {(4u << 16) | OpConstant, c->second.first, length, elems,         //
                           (4u << 16) | OpTypeArray, type, a->second.first, length,          //
                           (4u << 16) | OpTypePointer, pointer, StorageWorkgroup, type});
    out.insert(out.end(), in.begin() + var_at, in.end());
    out[var_at + 12 + 1] = pointer;  // the variable's result type
    out[3] = bound;
    return true;
}

// ---- fragment inputs the vertex stage does not write -----------------------------------------------------------
// Metal links the stages by name: a fragment input with no vertex output of the same location fails the pipeline
// ("Fragment input(s) `user(locn6)` mismatching vertex shader output type(s) or not written by vertex shader"). On
// Maxwell such an attribute reads as (0, 0, 0, 1): Ryujinx initializes every output the next stage reads to that
// (Translator.cs, InitializeOutputComponent). default_unwritten_inputs() turns the chosen input locations of a
// fragment module into Private variables with that initializer (docs/nvn/DEBUG.md #24).
bool default_unwritten_inputs(const std::vector<uint32_t>& in, uint32_t locations, std::vector<uint32_t>& out) {
    enum : uint32_t { OpEntryPoint = 15, OpConstant = 43, OpConstantComposite = 44, StoragePrivate = 6, ModelFragment = 4 };
    if (in.size() < 5 || !locations) return false;
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) return false;
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    std::map<uint32_t, uint32_t> location, scalar_width;         // id -> Location / int or float width
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> vec, ptr;  // id -> (component, count) / (storage, pointee)
    bool fragment = false;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpEntryPoint && n.len >= 3) fragment |= w[1] == ModelFragment;
        else if (n.op == OpDecorate && n.len >= 4 && w[2] == DecorationLocation) location[w[1]] = w[3];
        else if (n.op == OpTypeInt && n.len == 4) scalar_width[w[1]] = w[2];
        else if (n.op == OpTypeFloat && n.len == 3) scalar_width[w[1]] = w[2];
        else if (n.op == OpTypeVector && n.len == 4) vec[w[1]] = {w[2], w[3]};
        else if (n.op == OpTypePointer && n.len == 4) ptr[w[1]] = {w[2], w[3]};
    }
    if (!fragment) return false;

    // The variables: 32-bit scalars or vectors (the translator declares user attributes as vec4).
    uint32_t bound = in[3];
    std::map<uint32_t, uint32_t> patched;  // variable or access chain id -> Private pointer type of its result
    std::map<uint32_t, uint32_t> private_ptr;  // pointee -> new Private pointer type
    std::map<uint32_t, uint32_t> init;         // variable -> initializer
    std::vector<uint32_t> globals;
    size_t insert_at = in.size();
    auto pointer_to = [&](uint32_t pointee) {
        auto& id = private_ptr[pointee];
        if (!id) {
            id = bound++;
            globals.insert(globals.end(), {(4u << 16) | OpTypePointer, id, StoragePrivate, pointee});
        }
        return id;
    };
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op != OpVariable || n.len != 4 || w[3] != StorageInput) continue;
        auto l = location.find(w[2]);
        if (l == location.end() || l->second >= 32 || !(locations >> l->second & 1)) continue;
        auto p = ptr.find(w[1]);
        if (p == ptr.end()) return false;
        uint32_t pointee = p->second.second, comp = pointee, count = 1;
        if (auto v = vec.find(pointee); v != vec.end()) comp = v->second.first, count = v->second.second;
        if (scalar_width[comp] != 32) return false;  // arrays, blocks, 16/64-bit: not produced for attributes
        insert_at = std::min(insert_at, n.at);
        uint32_t zero = bound++, one = bound++, value = bound++;
        globals.insert(globals.end(), {(4u << 16) | OpConstant, comp, zero, 0u,  //
                                       (4u << 16) | OpConstant, comp, one, 0x3f800000u});  // 1.0f (bits for ints)
        if (count == 1) {
            value = zero;
        } else {
            globals.insert(globals.end(), {((3u + count) << 16) | OpConstantComposite, pointee, value});
            for (uint32_t k = 0; k < count; k++) globals.push_back(k == 3 ? one : zero);
        }
        pointer_to(comp);  // for the access chains
        patched[w[2]] = pointer_to(pointee);
        init[w[2]] = value;
    }
    if (patched.empty()) return false;

    const bool interface_private = in[1] >= 0x10400;  // SPIR-V 1.4+: every global is in the interface list
    out.assign(in.begin(), in.begin() + 5);
    std::vector<uint32_t> instruction; // PATCH-SPIRV-FIRST-USE: retain scratch capacity across instructions
    for (const Inst& n : insts) {
        if (n.at == insert_at) out.insert(out.end(), globals.begin(), globals.end());
        instruction.assign(in.begin() + n.at, in.begin() + n.at + n.len);
        auto& w = instruction;
        if (n.op == OpEntryPoint && !interface_private) {
            size_t k = 3;
            while (k < w.size() && (w[k] >> 24) != 0) k++;  // the name: a nul-terminated string
            std::vector<uint32_t> e(w.begin(), w.begin() + std::min(k + 1, w.size()));
            for (size_t j = k + 1; j < w.size(); j++)
                if (!patched.count(w[j])) e.push_back(w[j]);
            e[0] = uint32_t(e.size()) << 16 | OpEntryPoint;
            w = std::move(e);
        } else if (n.op == OpDecorate && n.len >= 3 && patched.count(w[1])) {
            continue;  // Location, interpolation: Input/Output only
        } else if (n.op == OpVariable && patched.count(w[2]) && init.count(w[2])) {
            w = {(5u << 16) | OpVariable, patched[w[2]], w[2], StoragePrivate, init[w[2]]};
        } else if ((n.op == OpAccessChain || n.op == OpInBoundsAccessChain) && n.len >= 4 && patched.count(w[3])) {
            auto p = ptr.find(w[1]);
            if (p == ptr.end() || !private_ptr.count(p->second.second)) return false;
            w[1] = patched[w[2]] = private_ptr[p->second.second];
        } else {
            for (auto& [id, type] : patched)
                if (other_pointer_use(w.data(), n.op, n.len, id, false)) return false;
        }
        out.insert(out.end(), w.begin(), w.end());
    }
    out[3] = bound;
    return true;
}

uint32_t unwritten_inputs(const ShaderInfo* vs, const ShaderInfo* fs) {
    uint32_t mask = 0;
    if (!vs || !fs) return 0;
    for (const ShaderIo& in : fs->refl.inputs)
        for (uint32_t l = in.location; l < in.location + in.array && l < 32; l++) mask |= 1u << l;
    for (const ShaderIo& out : vs->refl.outputs)
        for (uint32_t l = out.location; l < out.location + out.array && l < 32; l++) mask &= ~(1u << l);
    return mask;
}

// ---- the dead gl_PerVertex members: VUID-RuntimeSpirv-maxCombinedClipAndCullDistances-00710 ---------------------
// The offline translator builds gl_PerVertex unconditionally as {vec4 Position, float PointSize,
// float[8] ClipDistance, float[1] CullDistance} and decorates both arrays BuiltIn unconditionally
// (Ryujinx.Graphics.Shader/CodeGen/Spirv/Declarations.cs:450-478 CreatePerVertexStructType; the lengths are
// hardcoded in IoMap.cs:54-64). Nothing checks whether the guest uses them, and NVN's guest never writes a clip or
// cull distance. Vulkan requires the two array sizes to sum to at most
// VkPhysicalDeviceLimits::maxCombinedClipAndCullDistances, which is 8 on this GPU, so 8 + 1 = 9 fails for every
// vertex pipeline. The layer's duplicate_message_limit caps its report at 10; the real exposure is every live
// pipeline.
//
// strip_dead_per_vertex_members() deletes members 2 and 3: the OpTypeStruct loses those two member types, and the
// OpMemberDecorate / OpMemberName instructions that name those two members go with them.
//
// WHY DELETING MEMBERS CANNOT BREAK AN ACCESS CHAIN -- measured over the shipped 6985-module corpus, not assumed:
//   - no OpTypePointer in any module points at either array type (0 of 6985), and
//   - no OpAccessChain in any module has a result type that is a pointer to either of them (0 of 6985).
// With no pointer type to a dead member's array, nothing can name one, so removing them renumbers nothing and
// orphans nothing. Members 0 and 1 keep their indices, so the chains that DO exist (Position and PointSize, both
// addressed constantly) are untouched. The pass re-checks that condition on every module it rewrites rather than
// trusting the corpus measurement.
//
// *** WHAT THIS PASS MUST NEVER DO: shrink the length constant. *** The literals 8 and 1 come from
// context.Constant(TypeU32(), ...) and those same constant ids are shared with unrelated array types in every
// module (an int[8] storage-buffer array among them). Editing a constant's VALUE would corrupt unrelated types
// across the module. Deleting the members sidesteps the constants entirely: the OpConstant and OpTypeArray
// instructions stay exactly as they were, merely no longer referenced by the struct, and unreferenced types are
// legal SPIR-V.
//
// SAFETY: returns false, leaving the module byte-identical, unless it matches the expected shape exactly. This runs
// on every shader load over a 6302-module corpus, where a mis-parse would be far worse than the warning.
namespace {
uint64_t g_pervertex_rewritten = 0, g_pervertex_none = 0, g_pervertex_refused = 0;
bool g_pervertex_said[3] = {};
void pervertex_outcome(int which, const char* what) {
    if (g_pervertex_said[which]) return;
    g_pervertex_said[which] = true;
    log("nvn/vk: clip/cull members: %s", what);
}
}  // namespace

bool strip_dead_per_vertex_members(const std::vector<uint32_t>& in, std::vector<uint32_t>& out) {
    enum : uint32_t {
        OpMemberNameOp = 6, OpEntryPointOp = 15, OpTypeArrayOp = 28, OpTypeStructOp = 30, OpTypePointerOp = 32,
        OpMemberDecorateOp = 72, DecorationBuiltIn = 11, BuiltInPosition = 0, BuiltInPointSize = 1,
        BuiltInClipDistance = 3, BuiltInCullDistance = 4, ModelVertex = 0, ModelGeometry = 3,
    };
    if (in.size() < 5) return false;
    std::vector<Inst> insts;
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16;
        if (!len || i + len > in.size()) return false;  // malformed: leave it alone
        insts.push_back({i, in[i] & 0xffff, len});
        i += len;
    }
    // Only a vertex or geometry module carries these per-vertex BuiltIns. Anything else is not our business.
    bool per_vertex_stage = false;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpEntryPointOp && n.len >= 2 && (w[1] == ModelVertex || w[1] == ModelGeometry)) per_vertex_stage = true;
    }
    if (!per_vertex_stage) return false;

    // Collect, per struct: its member types, and the BuiltIn decoration of each member.
    std::map<uint32_t, std::vector<uint32_t>> members_of;        // struct id -> member type ids
    std::map<uint32_t, std::map<uint32_t, uint32_t>> builtin_of; // struct id -> member index -> BuiltIn value
    std::set<uint32_t> array_types;                              // every OpTypeArray result id
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpTypeStructOp && n.len >= 2) members_of[w[1]].assign(w + 2, w + n.len);
        else if (n.op == OpTypeArrayOp && n.len >= 3) array_types.insert(w[1]);
        else if (n.op == OpMemberDecorateOp && n.len >= 5 && w[3] == DecorationBuiltIn)
            builtin_of[w[1]][w[2]] = w[4];
    }
    // The struct(s) that declare ClipDistance or CullDistance at all. None means there is nothing to strip: either
    // an already-patched module, or one that never had them.
    std::vector<uint32_t> targets;
    for (const auto& [sid, per_member] : builtin_of) {
        for (const auto& [member, value] : per_member)
            if (value == BuiltInClipDistance || value == BuiltInCullDistance) { targets.push_back(sid); break; }
    }
    if (targets.empty()) {
        g_pervertex_none++;
        pervertex_outcome(1, "no ClipDistance/CullDistance declaration found (already stripped, or never present)");
        return false;
    }
    // Every candidate must match EXACTLY: four members carrying BuiltIns Position, PointSize, ClipDistance and
    // CullDistance in that order, members 2 and 3 being arrays, and no OpTypePointer reaching either array.
    std::set<uint32_t> dead_types;
    for (uint32_t sid : targets) {
        auto mt = members_of.find(sid);
        auto bi = builtin_of.find(sid);
        bool ok = mt != members_of.end() && bi != builtin_of.end() && mt->second.size() == 4 && bi->second.size() == 4;
        for (uint32_t m = 0; ok && m < 4; m++) {
            auto it = bi->second.find(m);
            if (it == bi->second.end()) ok = false;
            else if (it->second != (m == 0 ? BuiltInPosition : m == 1 ? BuiltInPointSize
                                       : m == 2 ? BuiltInClipDistance : BuiltInCullDistance)) ok = false;
        }
        for (uint32_t m = 2; ok && m < 4; m++)
            if (!array_types.count(mt->second[m])) ok = false;
        if (!ok) {
            g_pervertex_refused++;
            pervertex_outcome(2, "left a module untouched: its clip/cull declarations did not match the expected shape");
            return false;
        }
        dead_types.insert(mt->second[2]);
        dead_types.insert(mt->second[3]);
    }
    // The safety condition, re-checked per module instead of trusted: nothing may point at a dead array type.
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpTypePointerOp && n.len >= 4 && dead_types.count(w[3])) {
            g_pervertex_refused++;
            pervertex_outcome(2, "left a module untouched: an OpTypePointer reaches a clip/cull array type");
            return false;
        }
    }
    // Rewrite: drop the two members from the struct, and the decorations/names that referred to them.
    const std::set<uint32_t> target_set(targets.begin(), targets.end());
    out.assign(in.begin(), in.begin() + 5);
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.at];
        if (n.op == OpMemberDecorateOp && n.len >= 5 && target_set.count(w[1]) && (w[2] == 2 || w[2] == 3))
            continue;  // a decoration on a member that no longer exists
        if (n.op == OpMemberNameOp && n.len >= 4 && target_set.count(w[1]) && (w[2] == 2 || w[2] == 3))
            continue;  // its OpMemberName
        if (n.op == OpTypeStructOp && n.len >= 2 && target_set.count(w[1])) {
            out.push_back((4u << 16) | OpTypeStructOp);  // { vec4 Position, float PointSize }
            out.push_back(w[1]);
            out.push_back(w[2]);
            out.push_back(w[3]);
            continue;
        }
        out.insert(out.end(), w, w + n.len);
    }
    g_pervertex_rewritten++;
    pervertex_outcome(0, "gl_PerVertex rewritten from {vec4, float, float[8], float[1]} to {vec4, float}");
    return true;
}


// Preserve sine's small nonzero value near +/-pi. Native approximate sine can
// round these arguments to zero; area-light shaders then take its reciprocal.
// Reduce around a split pi before evaluating sine, without changing other inputs.
static bool stable_sine_near_pi(const std::vector<uint32_t>& in, std::vector<uint32_t>& out) {
    if (in.size() < 5 || in[0] != 0x07230203 || !in[3] || in[3] > 10000000) return false;
    uint32_t glsl = 0, boolean = 0, scalar = 0, functions = 0;
    bool in_function = false;
    std::set<uint32_t> floats;
    for (size_t i = 5; i < in.size();) {
        uint32_t n = in[i] >> 16, op = in[i] & 0xffff;
        if (!n || n > in.size() - i) return false;
        const uint32_t* w = &in[i];
        if (op == 11 && n >= 6 && std::memcmp(w + 2, "GLSL.std.450\0", 13) == 0) glsl = w[1];
        if (op == 54) { if (in_function) return false; in_function = true; functions++; }
        if (op == 56) { if (!in_function) return false; in_function = false; }
        if (op == 20 && n == 2) boolean = w[1];
        if (op == 22 && n == 3 && w[2] == 32) floats.insert(w[1]);
        i += n;
    }
    if (!glsl || in_function || !functions) return false;
    uint32_t count = 0;
    for (size_t i = 5; i < in.size(); i += in[i] >> 16) {
        const uint32_t* w = &in[i];
        if ((w[0] & 0xffff) == 12 && (w[0] >> 16) == 6 && w[3] == glsl && w[4] == 13 && floats.count(w[1])) {
            if (scalar && scalar != w[1]) return false;
            scalar = w[1]; count++;
        }
    }
    if (!count || uint64_t(in[3]) + 10ull * count + 5 > UINT32_MAX) return false;
    uint32_t next = in[3];
    auto id = [&]() { return next++; };
    std::vector<uint32_t> declarations, decorations, body;
    if (!boolean) { boolean = id(); declarations.insert(declarations.end(), {2u << 16 | 20, boolean}); }
    uint32_t constants[4];
    // pi_hi + pi_lo approximates mathematical pi much more closely than one float.
    const float values[4] = {3.1415927410125732f, -8.742277657347586e-8f, 0.001f, 0.0f};
    for (unsigned k = 0; k < 4; k++) {
        uint32_t bits; std::memcpy(&bits, &values[k], sizeof bits);
        constants[k] = id();
        declarations.insert(declarations.end(), {4u << 16 | 43, scalar, constants[k], bits});
    }
    for (size_t i = 5; i < in.size(); i += in[i] >> 16) {
        const uint32_t* w = &in[i]; uint32_t n = w[0] >> 16;
        if ((w[0] & 0xffff) != 12 || n != 6 || w[3] != glsl || w[4] != 13 || w[1] != scalar) {
            body.insert(body.end(), w, w + n); continue;
        }
        uint32_t a = id(), d = id(), ad = id(), close_pi = id(), r = id(), s = id(), neg = id(), negative = id(), signed_s = id(), original = id();
        body.insert(body.end(), {
            6u << 16 | 12, scalar, a, glsl, 4, w[5], // abs(x)
            5u << 16 | 131, scalar, d, a, constants[0],
            6u << 16 | 12, scalar, ad, glsl, 4, d,
            5u << 16 | 184, boolean, close_pi, ad, constants[2],
            5u << 16 | 131, scalar, r, d, constants[1],
            6u << 16 | 12, scalar, s, glsl, 13, r,
            4u << 16 | 127, scalar, neg, s,
            5u << 16 | 184, boolean, negative, w[5], constants[3],
            6u << 16 | 169, scalar, signed_s, negative, s, neg,
            6u << 16 | 12, scalar, original, glsl, 13, w[5],
            6u << 16 | 169, scalar, w[2], close_pi, signed_s, original});
        decorations.insert(decorations.end(), {3u << 16 | 71, d, 42, 3u << 16 | 71, r, 42}); // NoContraction
    }
    std::vector<uint32_t> result(in.begin(), in.begin() + 5);
    bool annotated = false, declared = false;
    for (size_t i = 0; i < body.size(); i += body[i] >> 16) {
        uint32_t n = body[i] >> 16, op = body[i] & 0xffff;
        if (!annotated && op >= 19 && op <= 39) {
            result.insert(result.end(), decorations.begin(), decorations.end()); annotated = true;
        }
        if (!declared && op == 54) {
            result.insert(result.end(), declarations.begin(), declarations.end()); declared = true;
        }
        result.insert(result.end(), body.begin() + i, body.begin() + i + n);
    }
    if (!annotated || !declared) return false;
    result[3] = next; out = std::move(result); return true;
}

std::vector<uint32_t> patched_spirv(const ShaderInfo* s, const uint8_t* kinds, uint32_t unwritten, bool* int_inputs) {
    std::vector<uint32_t> code = s->spirv, next;  // each pass reads `code` and leaves its result in `next`
    bool is_int = kinds && patch_int_inputs(code, kinds, next);
    if (is_int) code.swap(next);
    if (int_inputs) *int_inputs = is_int;
    if (s->stage == ShaderStage::Compute && s->control.shared_size &&
        resize_shared_memory(code, s->control.shared_size, next)) {
        code.swap(next);
        log("nvn/vk: shader %s: shared memory declared as %u bytes", s->hash.c_str(), s->control.shared_size);
    }
    if (unwritten) {
        bool ok = default_unwritten_inputs(code, unwritten, next);
        if (ok) code.swap(next);
        log("nvn/vk: shader %s: inputs %#x not written by the vertex stage%s", s->hash.c_str(), unwritten,
            ok ? " read (0, 0, 0, 1)" : ", left as they are");
    }
    if (stable_sine_near_pi(code, next)) code.swap(next);
    if (clamp_uniform_indices(code, next, nullptr)) code.swap(next);
    if (strip_dead_per_vertex_members(code, next)) code.swap(next);
    return code;
}

void per_vertex_members_log() {
    log("nvn/vk: clip/cull members: %llu module(s) rewritten, %llu had none to strip, %llu refused as an "
        "unexpected shape", (unsigned long long)g_pervertex_rewritten, (unsigned long long)g_pervertex_none,
        (unsigned long long)g_pervertex_refused);
}

uint64_t dynamic_uniform_bindings(const ShaderInfo* s) {
    if (s->masks_known) return s->dynamic_uniforms;
    static std::mutex lock;
    static std::map<const ShaderInfo*, uint64_t> cache;
    std::lock_guard lk(lock);
    auto it = cache.find(s);
    if (it != cache.end()) return it->second;
    std::vector<uint32_t> unused;
    uint64_t mask = 0;
    clamp_uniform_indices(s->spirv, unused, &mask);
    return cache[s] = mask;
}

// Bindings (set 0..1, binding < 64) of storage buffers the shader writes: OpStore or an atomic through a pointer into
// them. Compute results are copied back to guest memory after the submit only for these, and a submit with
// write-backs is waited for before the next replay (NX_ASYNC_GPU): read-only storage counted too (DEBUG.md #32).
uint64_t written_storage_bindings(const ShaderInfo* s) {
    if (s->masks_known) return s->written_storage;
    static std::mutex lock;
    static std::map<const ShaderInfo*, uint64_t> cache;
    std::lock_guard lk(lock);
    if (auto it = cache.find(s); it != cache.end()) return it->second;
    const std::vector<uint32_t>& in = s->spirv;
    std::map<uint32_t, uint32_t> binding, base;  // variable -> binding; pointer -> the variable it points into
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16, op = in[i] & 0xffff;
        if (!len || i + len > in.size()) break;
        const uint32_t* w = &in[i];
        if (op == 71 && len >= 4 && w[2] == 33) binding[w[1]] = w[3];  // OpDecorate Binding
        if (op == 59 && len >= 4) base[w[2]] = w[2];                    // OpVariable
        if ((op == 65 || op == 66 || op == 67) && len >= 4 && base.count(w[3])) base[w[2]] = base[w[3]];
        i += len;
    }
    uint64_t mask = 0;
    auto mark = [&](uint32_t ptr) {
        auto b = base.find(ptr);
        if (b == base.end()) mask = ~0ull;  // a pointer not traced to a variable: assume every binding is written
        else if (binding.count(b->second) && binding[b->second] < 64) mask |= 1ull << binding[b->second];
    };
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16, op = in[i] & 0xffff;
        if (!len || i + len > in.size()) break;
        const uint32_t* w = &in[i];
        if ((op == 62 || op == 63 || op == 228) && len >= 3) mark(w[1]);  // OpStore, OpCopyMemory, OpAtomicStore
        else if (((op >= 229 && op <= 242) || op == 5614 || op == 5615 || op == 6035) && len >= 4)
            mark(w[3]);  // read-modify-write atomics (float ones too)
        i += len;
    }
    return cache[s] = mask;
}

// A conservative proof for constant, single-pixel reduction points. Do not infer this from a shader hash:
// all Position/PointSize stores must be constant, with no control flow, calls or pointer aliases.
bool constant_unit_point_module(const std::vector<uint32_t>& in) {
    if (in.size() < 5 || in[0] != 0x07230203 || !in[3] || in[3] > (1u << 20)) return false;
    enum Kind { Other, Block, Position, PointSize, Component };
    struct Id {
        uint32_t bits = 0, pointee = 0, structure = 0, component = 0;
        int builtin = -1;
        Kind pointer = Other;
        bool float32 = false, vec4 = false, scalar = false, float_constant = false, center = false;
    };
    std::vector<Id> ids(in[3]);
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> members;
    unsigned functions = 0, returns = 0, positions = 0, sizes = 0;
    auto valid = [&](uint32_t id) { return id < ids.size(); };
    for (size_t i = 5; i < in.size();) {
        uint32_t len = in[i] >> 16, op = in[i] & 0xffff;
        if (!len || len > in.size() - i) return false;
        const uint32_t* w = &in[i];
        switch (op) {
        case 71:  // OpDecorate BuiltIn
            if (len >= 4 && w[2] == 11) {
                if (!valid(w[1])) return false;
                ids[w[1]].builtin = int(w[3]);
            }
            break;
        case 72:  // OpMemberDecorate BuiltIn
            if (len >= 5 && w[3] == 11) members[{w[1], w[2]}] = w[4];
            break;
        case 22:  // OpTypeFloat
            if (len != 3 || !valid(w[1])) return false;
            ids[w[1]].float32 = w[2] == 32;
            break;
        case 23:  // OpTypeVector
            if (len != 4 || !valid(w[1]) || !valid(w[2])) return false;
            ids[w[1]].vec4 = ids[w[2]].float32 && w[3] == 4;
            break;
        case 32:  // OpTypePointer: only Output pointers matter
            if (len != 4 || !valid(w[1]) || !valid(w[3])) return false;
            if (w[2] == 3) ids[w[1]].pointee = w[3];
            break;
        case 43:  // OpConstant
            if (len == 4) {
                if (!valid(w[1]) || !valid(w[2])) return false;
                ids[w[2]].scalar = true;
                ids[w[2]].float_constant = ids[w[1]].float32;
                ids[w[2]].bits = w[3];
            }
            break;
        case 44:  // OpConstantComposite: exact (0, 0, 0, 1)
            if (len == 7) {
                for (unsigned k = 1; k < 7; k++) if (!valid(w[k])) return false;
                bool center = ids[w[1]].vec4;
                for (unsigned k = 3; k < 7; k++)
                    center &= ids[w[k]].float_constant && ids[w[k]].bits == (k == 6 ? 0x3f800000u : 0);
                ids[w[2]].center = center;
            }
            break;
        case 59:  // OpVariable
            if (len < 4 || !valid(w[1]) || !valid(w[2])) return false;
            if (w[3] == 3) {
                if (len != 4) return false;  // an Output initializer would be another write
                auto& id = ids[w[2]];
                if (id.builtin == 0) id.pointer = Position;
                else if (id.builtin == 1) id.pointer = PointSize;
                else {
                    id.structure = ids[w[1]].pointee;
                    for (const auto& m : members)
                        if (m.first.first == id.structure && m.second <= 1) id.pointer = Block;
                }
            }
            break;
        case 65: case 66:  // OpAccessChain / OpInBoundsAccessChain
            if (len < 5 || !valid(w[2]) || !valid(w[3])) return false;
            if (ids[w[3]].pointer == PointSize || ids[w[3]].pointer == Component) return false;
            if (ids[w[3]].pointer == Position) {
                if (len != 5 || !valid(w[4]) || !ids[w[4]].scalar || ids[w[4]].float_constant || ids[w[4]].bits > 3)
                    return false;
                ids[w[2]].pointer = Component;
                ids[w[2]].component = ids[w[4]].bits;
            }
            if (ids[w[3]].pointer == Block) {
                if (len > 6 || !valid(w[4]) || !ids[w[4]].scalar || ids[w[4]].float_constant) return false;
                auto m = members.find({ids[w[3]].structure, ids[w[4]].bits});
                if (m != members.end() && m->second <= 1) {
                    ids[w[2]].pointer = m->second == 0 ? Position : PointSize;
                    if (len == 6) {
                        if (m->second != 0 || !valid(w[5]) || !ids[w[5]].scalar || ids[w[5]].float_constant || ids[w[5]].bits > 3)
                            return false;
                        ids[w[2]].pointer = Component;
                        ids[w[2]].component = ids[w[5]].bits;
                    }
                }
            }
            break;
        case 62:  // OpStore
            if (len < 3 || !valid(w[1]) || !valid(w[2])) return false;
            switch (ids[w[1]].pointer) {
            case Position: if (!ids[w[2]].center) return false; positions = 15; break;
            case Component:
                if (!ids[w[2]].float_constant || ids[w[2]].bits != (ids[w[1]].component == 3 ? 0x3f800000u : 0))
                    return false;
                positions |= 1u << ids[w[1]].component;
                break;
            case PointSize:
                if (!ids[w[2]].float_constant || ids[w[2]].bits != 0x3f800000) return false;
                sizes++;
                break;
            case Block: return false;
            default: break;
            }
            break;
        case 54: functions++; break;  // OpFunction
        case 253: returns++; break;  // OpReturn
        case 12: case 55: case 57: case 63: case 64: case 67: case 70: case 83: case 169:
        case 245: case 246: case 247: case 249: case 250: case 251: case 254: case 255:
            return false;  // calls, aliases or control flow: no proof
        default: break;
        }
        i += len;
    }
    return functions == 1 && returns == 1 && positions == 15 && sizes;
}

bool constant_unit_point(const ShaderInfo* shader) {
    static std::mutex lock;
    static std::map<const ShaderInfo*, bool> cache;
    std::lock_guard lk(lock);
    if (auto it = cache.find(shader); it != cache.end()) return it->second;
    return cache[shader] = constant_unit_point_module(shader->spirv);
}

}  // namespace nx::nvn
