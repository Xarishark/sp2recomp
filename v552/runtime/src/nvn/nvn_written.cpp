// Compute results within a submit (docs/nvn/GLITCH-PLAN.md G5). A storage buffer a compute shader writes is a copy in
// the upload buffer, written back to guest memory once the submit completed. Each binding used to get a copy of its
// own: later draws and dispatches of the submit read the guest bytes from before the dispatch, two dispatches writing
// one buffer overwrote each other at write-back, and indirect dispatch arguments were read before the GPU wrote them.
// Here the submit keeps one copy per written guest range (the ranges are disjoint, keyed by host address). Writers and
// readers of a range bind that copy; ranges that meet are merged into a new copy on the GPU (vkCmdCopyBuffer, so in
// command order); each range is written back once. NX_COMPUTE_SEPARATE=1: the previous behaviour.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "nvn_draw_state.h"
#include "nvn_stats.h"
#include "platform.h"

namespace nx::nvn::replay {

using namespace nx::vk;

namespace {

constexpr uint64_t kAlign = 256;          // the largest buffer offset alignment Vulkan allows (all descriptor kinds)
constexpr uint64_t kTail = 0x10000 + 16;  // zeros after a range: storage bindings are padded to 64 KB (nvn_draw.cpp)

struct Region {
    uint64_t size = 0;  // guest bytes from the key
    uint64_t cap = 0;   // bytes of the copy from up.offset (size, then zeros)
    Upload up;          // the copy of the key's first byte
    std::shared_ptr<std::vector<uint8_t>> before;  // the guest bytes copied in (what the GPU did not change)
};
using Regions = std::map<const uint8_t*, Region>;
using It = Regions::iterator;
Regions g_regions;
bool g_read = false;  // a copy was bound for reading since the last write_after_read
uint64_t g_binds = 0;  // written_bind calls, ever (nvn_frames.cpp: did a dispatch write storage after the split)
uint64_t g_shared = 0, g_merged = 0, g_composed = 0, g_indirect = 0;  // for written_log

// The regions overlapping [p, p + size), in address order.
std::vector<It> overlapping(const uint8_t* p, uint64_t size) {
    std::vector<It> v;
    It it = g_regions.upper_bound(p);
    if (it != g_regions.begin() && std::prev(it)->first + std::prev(it)->second.size > p) v.push_back(std::prev(it));
    for (; it != g_regions.end() && it->first < p + size; ++it) v.push_back(it);
    return v;
}

// `bytes` of upload memory whose byte `anchor` is kAlign aligned (so it can start a binding).
Upload alloc_anchored(uint64_t bytes, uint64_t anchor) {
    Upload u = upload_alloc(bytes + kAlign, kAlign);
    uint64_t shift = (kAlign - anchor % kAlign) % kAlign;
    u.offset += shift, u.ptr += shift;
    return u;
}

// The parts of `regions` inside [p, p + size) copied on the GPU into `to` (whose first byte is p's), then made
// visible to everything after. What the dispatches recorded so far wrote is there when the copy runs: dispatch()
// ends each one with a barrier to all later commands. Outside render passes.
void copy_regions(VkCommandBuffer cb, const std::vector<It>& regions, const uint8_t* p, uint64_t size, const Upload& to) {
    for (It it : regions) {
        const uint8_t* lo = std::max(it->first, p);
        const uint8_t* hi = std::min(it->first + it->second.size, p + size);
        if (lo >= hi) continue;
        VkBufferCopy c{it->second.up.offset + uint64_t(lo - it->first), to.offset + uint64_t(lo - p), uint64_t(hi - lo)};
        p_vkCmdCopyBuffer(cb, it->second.up.buffer, to.buffer, 1, &c);
    }
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr,
                           0, nullptr);
}

// A dispatch about to write a copy that earlier commands of the submit read (draws binding it as vertices, uniforms,
// storage): they finish first. Earlier writes are already ordered by dispatch()'s barrier.
void write_after_read(VkCommandBuffer cb) {
    if (!g_read) return;
    g_read = false;
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                           nullptr, 0, nullptr);
}

// The device's buffer descriptor offset alignment (kAlign at most, by the Vulkan spec).
uint64_t bind_align() {
    static const uint64_t a = [] {
        VkPhysicalDeviceProperties props{};
        p_vkGetPhysicalDeviceProperties(vk_physical(), &props);
        return std::max<uint64_t>({props.limits.minStorageBufferOffsetAlignment,
                                   props.limits.minUniformBufferOffsetAlignment, 16});
    }();
    return a;
}

Upload at(const It& it, uint64_t off) { return {it->second.up.buffer, it->second.up.offset + off, it->second.up.ptr + off}; }

// [p, p + size) as a sub-range of one region, bindable at `align` (at most the device's descriptor alignment; the
// callers ask 256 for descriptors) with `padded` bytes behind it: else end(). A copy is anchored at its first writer,
// so two pointers aligned in guest memory are aligned in the copy.
It containing(const uint8_t* p, uint64_t size, uint64_t padded, uint64_t align, const std::vector<It>& regions) {
    if (regions.size() != 1) return g_regions.end();
    It it = regions[0];
    uint64_t off = uint64_t(p - it->first);
    if (p < it->first || off + size > it->second.size || off + padded > it->second.cap) return g_regions.end();
    if ((it->second.up.offset + off) % std::clamp<uint64_t>(align, 1, bind_align())) return g_regions.end();
    return it;
}

}  // namespace

bool written_separate() {
    static const bool on = std::getenv("NX_COMPUTE_SEPARATE") != nullptr;
    return on;
}

uint64_t written_bind_count() { return g_binds; }
void written_count_bind() { g_binds++; }

Upload written_bind(VkCommandBuffer cb, const uint8_t* p, uint64_t size, uint64_t padded) {
    g_binds++;
    std::vector<It> old = overlapping(p, size);
    if (It it = containing(p, size, padded, bind_align(), old); it != g_regions.end()) {
        write_after_read(cb);
        g_shared++;
        return at(it, uint64_t(p - it->first));
    }
    // A new range, or one meeting others (or misaligned in its copy): one copy covering all of them, anchored at p.
    const uint8_t* lo = p;
    const uint8_t* hi = p + size;
    for (It it : old) lo = std::min(lo, it->first), hi = std::max(hi, it->first + it->second.size);
    uint64_t n = uint64_t(hi - lo), off = uint64_t(p - lo);
    Region r;
    r.size = n;
    r.cap = std::max(n + kTail, off + padded);
    r.up = alloc_anchored(r.cap, off);
    std::memcpy(r.up.ptr, lo, n);
    std::memset(r.up.ptr + n, 0, r.cap - n);
    r.before = std::make_shared<std::vector<uint8_t>>(r.up.ptr, r.up.ptr + n);
    for (It it : old)  // their parts: as they were before their own GPU writes
        if (it->second.before)
            std::memcpy(r.before->data() + (it->first - lo), it->second.before->data(), it->second.before->size());
    if (!old.empty()) {
        copy_regions(cb, old, lo, n, r.up);  // dispatch(): no render pass is open
        for (It it : old) g_regions.erase(it);
        g_merged++;
    }
    dedup_invalidate(lo, n);  // copies of these bytes made earlier in the submit are not what later work reads
    It it = g_regions.emplace(lo, r).first;
    return at(it, off);
}

bool written_read(VkCommandBuffer cb, const uint8_t* p, uint64_t size, uint64_t padded, uint64_t align, Upload& out) {
    if (!p || !size || g_regions.empty() || written_separate()) return false;
    std::vector<It> regions = overlapping(p, size);
    if (regions.empty()) return false;
    if (It it = containing(p, size, padded, align, regions); it != g_regions.end()) {
        g_shared++, g_read = true;
        out = at(it, uint64_t(p - it->first));
        return true;
    }
    // Partly written, or not bindable in place: a copy of its own, the written parts copied in on the GPU. This is
    // what the range holds at this point of the submit (later dispatches do not change it).
    draw_end_rendering(cb, 2);
    out = upload_alloc(std::max(padded, size), std::max<uint64_t>(align, 16));
    std::memcpy(out.ptr, p, size);
    if (padded > size) std::memset(out.ptr + size, 0, padded - size);
    copy_regions(cb, regions, p, size, out);
    g_composed++;
    return true;
}

Upload read_upload(VkCommandBuffer cb, const uint8_t* p, uint64_t size, uint64_t padded, uint64_t align) {
    Upload u;
    if (written_read(cb, p, size, padded, align, u)) return u;
    return dedup_upload(p, size, padded, align);
}

bool written_overlaps(const uint8_t* p, uint64_t size) {
    return p && size && !g_regions.empty() && !overlapping(p, size).empty();
}

bool written_indirect(VkCommandBuffer cb, const uint8_t* p) {
    Upload u;
    if (!written_read(cb, p, 12, 16, 4, u)) return false;
    p_vkCmdDispatchIndirect(cb, u.buffer, u.offset);  // {x, y, z} as the earlier dispatches left them
    g_indirect++;
    return true;
}

bool draw_inputs(VkCommandBuffer cb, const ShaderInfo* vs, bool indexed, const Cmd& c, DrawInputs& in) {
    // Vertex buffers: the bound ranges of the streams the vertex shader reads (the pipeline declares no others).
    for (const ShaderIo& io : vs->refl.inputs)
        if (io.location < g_state.attribs.size() && g_state.attribs[io.location].stream < 15)
            in.used |= 1u << g_state.attribs[io.location].stream;
    for (uint32_t s = 0; s < 15; s++) {
        if (!(in.used >> s & 1)) continue;
        const Range& r = g_state.vertex_buffers[s];
        const uint8_t* p = r.address ? guest_bytes(r.address) : nullptr;
        uint64_t size = p ? std::min<uint64_t>(r.size, 64ull << 20) : 0;
        in.vertex[s] = read_upload(cb, p, size, std::max<uint64_t>((size + 15) & ~15ull, 16), 16);
    }
    if (!indexed) return true;
    uint32_t count = uint32_t(c.i[0]);
    const uint8_t* p = guest_bytes(c.a[0]);
    if (!p) return false;
    in.index_type = vk_index_type(c.mask);
    if (in.index_type == VK_INDEX_TYPE_UINT8_EXT) {
        // 8-bit indices: Metal has none, and MoltenVK converts them on the GPU at every draw (that was most of the
        // frame's GPU time), so they are widened here, from guest memory (a dispatch writing them is only logged).
        static int logs = 0;
        if (written_overlaps(p, count) && logs++ < 16) log("nvn: 8-bit indices written by a dispatch: stale");
        in.index = upload_alloc(uint64_t(count) * 2, 16);
        auto* d = reinterpret_cast<uint16_t*>(in.index.ptr);
        for (uint32_t k = 0; k < count; k++) d[k] = p[k];
        in.index_type = VK_INDEX_TYPE_UINT16;
        return true;
    }
    uint64_t bytes = uint64_t(count) * index_size(c.mask);
    if (!written_read(cb, p, bytes, bytes, index_size(c.mask), in.index)) in.index = upload(p, bytes, 16);
    return true;
}

void check_vertex_ranges(const ShaderInfo* vs, const ShaderInfo* fs, bool indexed, const Cmd& c, const DrawInputs& in) {
    static const bool on = std::getenv("NX_CHECK_VERTS") != nullptr;
    static uint64_t found = 0;
    // PATCH-ONSCREEN: NX_ONSCREEN=1 projects the draw's indexed vertices on the CPU (temporary diagnostic).
    // The window and the budget are the env vars NX_ONSCREEN_FROM / _TO / _MAX: the default window ends before the
    // plaza's world draws start failing (frame 7750), and 600 draws is under one frame's worth of them.
    static const bool onscreen = std::getenv("NX_ONSCREEN") != nullptr;
    auto onscreen_num = [](const char* name, uint64_t fallback) {
        const char* v = std::getenv(name);
        return v ? std::strtoull(v, nullptr, 10) : fallback;
    };
    static const uint64_t onscreen_from = onscreen_num("NX_ONSCREEN_FROM", 7500);
    static const uint64_t onscreen_to = onscreen_num("NX_ONSCREEN_TO", 11000);
    static const uint64_t onscreen_max = onscreen_num("NX_ONSCREEN_MAX", 600);
    static uint64_t onscreen_draws = 0;
    if (onscreen && vs && indexed && g_frame >= onscreen_from && g_frame < onscreen_to &&
        onscreen_draws < onscreen_max &&
        (vs->hash.compare(0, 8, "3d1e7b4d") == 0 || vs->hash.compare(0, 8, "98c7b414") == 0)) {
        onscreen_draws++;
        const uint32_t count = uint32_t(c.i[0]);
        const uint32_t isz = index_size(c.mask);
        const uint8_t* ip = count ? guest_bytes(c.a[0]) : nullptr;
        // Block 0 is vp_c3 (projection rows 7..10), block 1 is vp_c4 (the view transform, rows 0..2).
        const float* u = g_state.uniforms[0][0].address
                             ? reinterpret_cast<const float*>(guest_bytes(g_state.uniforms[0][0].address))
                             : nullptr;
        const float* u4 = g_state.uniforms[0][1].address
                              ? reinterpret_cast<const float*>(guest_bytes(g_state.uniforms[0][1].address))
                              : nullptr;
        const uint32_t st = g_state.attribs.empty() ? 0 : g_state.attribs[0].stream;
        const uint32_t voff = g_state.attribs.empty() ? 0 : g_state.attribs[0].offset;
        const uint32_t stride = st < g_state.streams.size() ? g_state.streams[st].stride : 0;
        const uint8_t* vb = st < 16 ? guest_bytes(g_state.vertex_buffers[st].address) : nullptr;
        if (u && u4 && ip && vb && stride >= 12) {
            float wlo[3] = {1e30f, 1e30f, 1e30f}, whi[3] = {-1e30f, -1e30f, -1e30f};
            float nlo[3] = {1e30f, 1e30f, 1e30f}, nhi[3] = {-1e30f, -1e30f, -1e30f};
            uint32_t inside = 0, inside_noview = 0, behind = 0, seen = 0;
            for (uint32_t k = 0; k < count; k++) {
                const uint32_t vi = isz == 1 ? ip[k]
                                  : isz == 2 ? reinterpret_cast<const uint16_t*>(ip)[k]
                                             : reinterpret_cast<const uint32_t*>(ip)[k];
                float p[3];
                std::memcpy(p, vb + uint64_t(vi + uint32_t(c.i[1])) * stride + voff, sizeof p);
                for (int a = 0; a < 3; a++) {
                    wlo[a] = std::min(wlo[a], p[a]), whi[a] = std::max(whi[a], p[a]);
                }
                // Stage 1: model. %107/%111/%101 = position dot vp_c4 rows 0/1/2, plus that row's w.
                const float m[3] = {p[0] * u4[0] + p[1] * u4[1] + p[2] * u4[2] + u4[3],
                                    p[0] * u4[4] + p[1] * u4[5] + p[2] * u4[6] + u4[7],
                                    p[0] * u4[8] + p[1] * u4[9] + p[2] * u4[10] + u4[11]};
                // Stage 2: view. %117/%119/%121 = model dot vp_c3 rows 0/1/2, plus that row's w.
                const float v[3] = {m[0] * u[0] + m[1] * u[1] + m[2] * u[2] + u[3],
                                    m[0] * u[4] + m[1] * u[5] + m[2] * u[6] + u[7],
                                    m[0] * u[8] + m[1] * u[9] + m[2] * u[10] + u[11]};
                // Stage 3: projection, vp_c3 rows 7..10 -- gl_Position itself.
                const float cl[4] = {v[0] * u[28] + v[1] * u[29] + v[2] * u[30] + u[31],
                                     v[0] * u[32] + v[1] * u[33] + v[2] * u[34] + u[35],
                                     v[0] * u[36] + v[1] * u[37] + v[2] * u[38] + u[39],
                                     v[0] * u[40] + v[1] * u[41] + v[2] * u[42] + u[43]};
                // The same vertex projected with stage 2 skipped: tells a broken view matrix from geometry that is
                // simply outside the frustum.
                const float nv[4] = {m[0] * u[28] + m[1] * u[29] + m[2] * u[30] + u[31],
                                     m[0] * u[32] + m[1] * u[33] + m[2] * u[34] + u[35],
                                     m[0] * u[36] + m[1] * u[37] + m[2] * u[38] + u[39],
                                     m[0] * u[40] + m[1] * u[41] + m[2] * u[42] + u[43]};
                if (nv[3] > 0) {
                    bool in2 = true;
                    for (int a = 0; a < 3; a++) {
                        const float n = nv[a] / nv[3];
                        if (n < -1 || n > 1) in2 = false;
                    }
                    inside_noview += in2 ? 1 : 0;
                }
                if (cl[3] <= 0) { behind++; continue; }
                bool in = true;
                for (int a = 0; a < 3; a++) {
                    const float n = cl[a] / cl[3];
                    nlo[a] = std::min(nlo[a], n), nhi[a] = std::max(nhi[a], n);
                    if (n < -1 || n > 1) in = false;
                }
                seen++, inside += in ? 1 : 0;
            }
            log("nvn: onscreen #%llu frame %llu vs %s fs %s count %u idx %u/%u inside %u noview %u behind %u"
                " | world %.1f..%.1f %.1f..%.1f %.1f..%.1f | ndc x %.2f..%.2f y %.2f..%.2f z %.2f..%.2f"
                " | blk c3 @%llx/%llu c4 @%llx/%llu | vtx @%llx+%u stride %u",
                (unsigned long long)g_stats.done, (unsigned long long)g_frame.load(), vs->hash.c_str(),
                fs ? fs->hash.c_str() : "-", count, seen, count, inside, inside_noview, behind, wlo[0], whi[0],
                wlo[1], whi[1], wlo[2], whi[2], nlo[0], nhi[0], nlo[1], nhi[1], nlo[2], nhi[2],
                (unsigned long long)g_state.uniforms[0][0].address, (unsigned long long)g_state.uniforms[0][0].size,
                (unsigned long long)g_state.uniforms[0][1].address, (unsigned long long)g_state.uniforms[0][1].size,
                (unsigned long long)(st < 16 ? g_state.vertex_buffers[st].address : 0), voff, stride);
        } else {
            log("nvn: onscreen #%llu frame %llu vs %s fs %s count %u: no uniform/vertex data (u %d vb %d stride %u)",
                (unsigned long long)g_stats.done, (unsigned long long)g_frame.load(), vs->hash.c_str(),
                fs ? fs->hash.c_str() : "-", count, u != nullptr, vb != nullptr, stride);
        }
    }
    // PATCH-TRACE-INPUTS: NX_TRACE_INPUTS=1 logs the inputs of the world passes (temporary diagnostic).
    static const bool trace = std::getenv("NX_TRACE_INPUTS") != nullptr;
    static uint64_t traced = 0;
    static const char* const world_fs[] = {"c3a1acb2", "c408c6c8", "6d498b60", "580b00e9",
                                           "8d4f74f8", "51f3d877", "6dbacc65"};
    bool world = false;
    if (fs)
        for (const char* h : world_fs)
            if (fs->hash.compare(0, 8, h) == 0) world = true;
    if (trace && vs && g_frame >= 8000 && traced < 250 &&
        vs->hash.compare(0, 8, "3d1e7b4d") == 0 && world) {
        traced++;
        const uint32_t count = uint32_t(c.i[0]);
        const uint32_t isz = indexed ? index_size(c.mask) : 0;
        const uint8_t* ip = indexed ? guest_bytes(c.a[0]) : nullptr;
        log("nvn: inputs #%llu frame %llu vs %s fs %s op %u indexed %d count %u i=%d,%d,%d,%d mask %#x",
            (unsigned long long)g_stats.done, (unsigned long long)g_frame.load(), vs->hash.c_str(),
            fs ? fs->hash.c_str() : "-", unsigned(c.op), indexed ? 1 : 0, count, c.i[0], c.i[1], c.i[2], c.i[3],
            c.mask);
        log("nvn:   index guest %llx size %u type %d upload @%llx+%llu", (unsigned long long)c.a[0], isz,
            int(in.index_type), (unsigned long long)in.index.buffer, (unsigned long long)in.index.offset);
        if (ip && count) {
            uint32_t mn = UINT32_MAX, mx = 0, zeros = 0, restarts = 0;
            const uint32_t restart = isz == 1 ? 0xFFu : isz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
            std::string first;
            for (uint32_t k = 0; k < count; k++) {
                const uint32_t v = isz == 1 ? ip[k]
                                  : isz == 2 ? reinterpret_cast<const uint16_t*>(ip)[k]
                                             : reinterpret_cast<const uint32_t*>(ip)[k];
                if (k < 12) first += " " + std::to_string(v);
                if (v == restart) { restarts++; continue; }
                if (v == 0) zeros++;
                mn = std::min(mn, v), mx = std::max(mx, v);
            }
            log("nvn:   indices:%s", first.c_str());
            log("nvn:   index min %u max %u zero %u restart %u", mn == UINT32_MAX ? 0 : mn, mx, zeros, restarts);
        }
        for (uint32_t s = 0; s < 15; s++) {
            if (!(in.used >> s & 1)) continue;
            const Range& r = g_state.vertex_buffers[s];
            const VertexStream& st = s < g_state.streams.size() ? g_state.streams[s] : VertexStream{};
            const Upload& u = in.vertex[s];
            log("nvn:   stream %u guest %llx+%llu stride %u div %u upload @%llx+%llu", s,
                (unsigned long long)r.address, (unsigned long long)r.size, st.stride, st.divisor,
                (unsigned long long)u.buffer, (unsigned long long)u.offset);
            if (u.ptr) {
                std::string v;
                for (uint32_t k = 0; k < 8; k++) {
                    uint32_t w = 0;
                    std::memcpy(&w, u.ptr + 4 * k, 4);
                    v += " " + std::to_string(w);
                }
                log("nvn:   vertex[%u]:%s", s, v.c_str());
            }
        }
        for (const ShaderIo& io : vs->refl.inputs) {
            if (io.location >= g_state.attribs.size()) continue;
            const VertexAttrib& va = g_state.attribs[io.location];
            log("nvn:   attrib loc %u comp %u fmt %#x off %u stream %u", io.location, io.component, va.format,
                va.offset, va.stream);
        }
        log("nvn:   polygon cull %u front %u mode %u; depth test %u write %u func %u; viewport %d %d %d %d; "
            "scissor %d %d %d %d",
            g_state.polygon.cull, g_state.polygon.front, g_state.polygon.mode, g_state.depth.depth_test,
            g_state.depth.depth_write, g_state.depth.depth_func, g_state.viewport[0], g_state.viewport[1],
            g_state.viewport[2], g_state.viewport[3], g_state.scissor[0], g_state.scissor[1], g_state.scissor[2],
            g_state.scissor[3]);
        log("nvn:   stencil test %u func %u/%u fail %u/%u dfail %u/%u pass %u/%u ref %u/%u cmask %#x/%#x wmask %#x/%#x",
            g_state.depth.stencil_test, g_state.depth.stencil_func[0], g_state.depth.stencil_func[1],
            g_state.depth.stencil_fail[0], g_state.depth.stencil_fail[1], g_state.depth.depth_fail[0],
            g_state.depth.depth_fail[1], g_state.depth.depth_pass[0], g_state.depth.depth_pass[1],
            g_state.stencil_ref[0], g_state.stencil_ref[1], g_state.stencil_compare_mask[0],
            g_state.stencil_compare_mask[1], g_state.stencil_write_mask[0], g_state.stencil_write_mask[1]);
        log("nvn:   depth bounds %u %.3f..%.3f clamp %u a2c %u discard %u render %u offen %#x near %.3f far %.3f",
            g_state.depth_bounds, g_state.depth_bounds_range[0], g_state.depth_bounds_range[1], g_state.depth_clamp,
            g_state.alpha_to_coverage, g_state.rasterizer_discard, g_state.render_enable,
            g_state.polygon.offset_enables, g_state.depth_near, g_state.depth_far);
        log("nvn:   blend en %u src %u/%u dst %u/%u eq %u/%u mask %#x alpha %u logic %u",
            g_state.color.blend_enable[0], g_state.blend[0].src_rgb, g_state.blend[0].dst_rgb,
            g_state.blend[0].src_a, g_state.blend[0].dst_a, g_state.blend[0].eq_rgb, g_state.blend[0].eq_a,
            g_state.mask.mask[0], g_state.color.alpha_test, g_state.color.logic_op);
    }
    if (!on || !vs) return;
    // The vertices and instances the draw fetches.
    uint64_t lo = 0, hi = 0;  // vertex indices [lo, hi]
    uint32_t count = uint32_t(indexed ? c.i[0] : c.i[1]);
    if (!count) return;
    if (indexed) {
        const uint8_t* p = guest_bytes(c.a[0]);
        if (!p) return;
        uint32_t isz = index_size(c.mask), restart = isz == 1 ? 0xFF : isz == 2 ? 0xFFFF : 0xFFFFFFFFu;
        uint32_t mn = UINT32_MAX, mx = 0;
        for (uint32_t k = 0; k < count; k++) {
            uint32_t v = isz == 1 ? p[k] : isz == 2 ? reinterpret_cast<const uint16_t*>(p)[k] : reinterpret_cast<const uint32_t*>(p)[k];
            if (v == restart) continue;
            mn = std::min(mn, v), mx = std::max(mx, v);
        }
        if (mn == UINT32_MAX) return;
        lo = uint64_t(int64_t(mn) + c.i[1]), hi = uint64_t(int64_t(mx) + c.i[1]);
    } else {
        lo = uint32_t(c.i[0]), hi = uint64_t(uint32_t(c.i[0])) + count - 1;
    }
    uint64_t inst_hi = uint64_t(uint32_t(c.i[2])) + uint32_t(std::max(1, c.i[3])) - 1;
    for (const ShaderIo& io : vs->refl.inputs) {
        if (io.location >= g_state.attribs.size()) continue;
        const VertexAttrib& va = g_state.attribs[io.location];
        if (va.stream >= 15 || va.stream >= g_state.streams.size() || !(in.used >> va.stream & 1)) continue;
        const VertexStream& st = g_state.streams[va.stream];
        const Range& r = g_state.vertex_buffers[va.stream];
        uint64_t last = st.divisor ? inst_hi / st.divisor : hi;
        uint64_t end = last * st.stride + va.offset + vk_block_bytes(vk_vertex_format(va.format));
        uint64_t copied = r.address && guest_bytes(r.address) ? std::min<uint64_t>(r.size, 64ull << 20) : 0;
        if (end <= copied) continue;
        found++;
        static std::map<std::string, uint64_t> seen;
        std::string key = vs->hash + (fs ? fs->hash : std::string("-")) + char('a' + va.stream);
        uint64_t n = ++seen[key];
        if (n <= 3 || (n & (n - 1)) == 0)
            log("nvn: vertex fetch past the bound range (%llu so far; #%llu of vs %s fs %s): stream %u loc %u fmt %#x off %u "
                "stride %u div %u, vertices %llu..%llu instances ..%llu, needs %llu bytes, bound %llu at %llx (copied %llu)",
                (unsigned long long)found, (unsigned long long)n, vs->hash.c_str(), fs ? fs->hash.c_str() : "-", va.stream,
                io.location, va.format, va.offset, st.stride, st.divisor, (unsigned long long)lo, (unsigned long long)hi,
                (unsigned long long)inst_hi, (unsigned long long)end, (unsigned long long)r.size,
                (unsigned long long)r.address, (unsigned long long)copied);
        break;
    }
}

void written_cpu_write(const uint8_t* p, uint64_t size) {
    // UpdateUniformBuffer / ReportCounter into a range a dispatch of this submit writes: the copy misses the bytes
    // (they reach guest memory at replay time) and the write-back replaces them. Not handled: logged.
    static int logs = 0;
    if (written_overlaps(p, size) && logs++ < 16)
        log("nvn: guest write into a compute-written range (%llu bytes): lost at write-back", (unsigned long long)size);
}

std::vector<WriteBack> written_take() {
    std::vector<WriteBack> v;
    v.reserve(g_regions.size());
    for (auto& [p, r] : g_regions) v.push_back({r.up.ptr, const_cast<uint8_t*>(p), r.size, r.before});
    g_regions.clear();
    return v;
}

void written_reset() { g_regions.clear(), g_read = false; }

void written_log() {
    if (g_shared + g_merged + g_composed + g_indirect)
        log("nvn: compute ranges: %llu bindings of written copies, %llu merged, %llu reads composed on the GPU, %llu indirect",
            (unsigned long long)g_shared, (unsigned long long)g_merged, (unsigned long long)g_composed,
            (unsigned long long)g_indirect);
    g_shared = g_merged = g_composed = g_indirect = 0;
}

}  // namespace nx::nvn::replay

namespace nx::nvn {

// A bound storage range is often larger than what the shader writes, and the game's recording thread writes the
// rest of those buffers while the submit is replayed. Copying the whole range back put stale bytes over them: meshes
// exploded into beams and a band of stretched triangles at the horizon, for the rest of the run (DEBUG.md #56). Only
// the words the GPU changed go back. NX_WRITE_BACK_WHOLE=1: the old whole-range copy.
void apply_write_back(const WriteBack& w) {
    static const bool whole = std::getenv("NX_WRITE_BACK_WHOLE") != nullptr;
    // NX_SHADER_STATS: the write-back scan is per submit and its range is whatever the game bound as storage, which
    // can be far larger than what the shader wrote. A range in the gigabytes makes this the frame's whole cost.
    const bool stats_on = host_stats_on();
    const uint64_t stats_t0 = stats_on ? plat::monotonic_ns() : 0;
    if (whole || !w.before || w.before->size() < w.size) {
        std::memcpy(w.to, w.from, w.size);
        return;
    }
    const uint8_t* was = w.before->data();
    uint64_t k = 0;
    for (; k + 8 <= w.size; k += 8) {
        if (std::memcmp(w.from + k, was + k, 8) == 0) continue;
        for (uint64_t b = k; b < k + 8; b += 4)
            if (std::memcmp(w.from + b, was + b, 4) != 0) std::memcpy(w.to + b, w.from + b, 4);
    }
    for (; k < w.size; k++)
        if (w.from[k] != was[k]) w.to[k] = w.from[k];
    if (stats_on) {
        const uint64_t ns = plat::monotonic_ns() - stats_t0;
        if (ns > 5'000'000ull)
            log("NWB %.1fms %llu KB at %p (before %zu KB)", double(ns) / 1e6, (unsigned long long)(w.size >> 10),
                (const void*)w.to, w.before ? w.before->size() >> 10 : 0);
    }
}

}  // namespace nx::nvn
