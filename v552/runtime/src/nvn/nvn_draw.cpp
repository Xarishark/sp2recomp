#include "cpu_replay_profile.h"
// Draws (docs/NVN.md, N6): replays the bind, state and draw commands of nvn_state.cpp into Vulkan. Everything a draw
// reads from guest memory (vertices, indices, uniform and storage buffers, textures) is copied at replay time into
// the submit's upload buffer: the replay runs right when the game submits and is waited for, so the memory holds
// what the GPU would have read. Render targets become a dynamic-rendering pass, begun at the first draw and ended
// before any transfer. A depth attachment smaller than the colour target does not clip the pass (PATCH-KEEP-COLOUR-AREA,
// on by default; NX_KEEP_COLOUR_AREA=0 restores the old clipped fold for bisecting).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <atomic>
#include <cstring>
#include <set>

#include "nvn_draw_state.h"
#include "nvn_stats.h"
#include "platform.h"

namespace nx::nvn {

using namespace nx::vk;
void counter_occlusion_prepare(VkCommandBuffer cb);
void counter_occlusion_begin_pass(VkCommandBuffer cb);
void counter_occlusion_end_pass(VkCommandBuffer cb);
bool counter_occlusion_pass_active(VkCommandBuffer cb);

// The replay state shared with nvn_draw_trace.cpp (nvn_draw_state.h).
namespace replay {

State g_state;
Stats g_stats;

const uint8_t* guest_bytes(uint64_t gpu) {
    CpuReplayScope detail_scope(CpuReplayStage::GpuAddressLookup);
    uint64_t off = 0;
    MemoryPool* p = pool_at_gpu(gpu, &off);
    uint64_t host = p ? pool_host(*p, off) : 0;
    return host ? reinterpret_cast<const uint8_t*>(host) : nullptr;
}

}  // namespace replay

using namespace replay;

// NX_TRACE_DRAWS: while a call list is being replayed, the lines its draws trace into log() are kept so they can be
// written in one block for the frame (draw_trace_capture_end / draw_trace_summary in nvn_draw_trace.cpp).

namespace nx::nvn {

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    plat::log_line(buf);  // the runtime's usual log sink
    if (replay::g_trace_capture) replay::g_trace_lines.emplace_back(buf);
}

}  // namespace nx::nvn

namespace {

bool g_rendering = false;
bool g_render_pass = false;
bool g_vertex_pending = false;  // a narrow pass-end barrier since the last one that covers vertex stages (G4)
uint64_t g_pass_serial = 0, g_vertex_visible_at = 0;  // pass ends so far; the serial a full barrier covered
uint64_t g_vertex_barriers = 0;

// Off by default (NX_PASS_BARRIER_NARROW=1 turns it on): the first S23 run with it showed a black band over the course
// background in 2 of 28 frames (phone_n6def, 15000 and 16200), a timing-dependent hazard of the DEBUG-2 #71 class.
bool narrow_pass_barrier() {
    static const bool on = std::getenv("NX_PASS_BARRIER_NARROW") != nullptr;
    return on;
}

// A vertex shader sampling a rendered image after a narrow pass-end barrier: the pass ends (it cannot take a barrier
// inside) and the writes so far are made visible to the vertex stages.
void vertex_read_barrier(VkCommandBuffer cb, const ShaderInfo* vs);  // the open pass is a render pass object (nvn_renderpass.cpp), not dynamic rendering

// PATCH-SNAP-FRAME: NX_SNAP_FS_FRAME=<first frame> gates the NX_SNAP_FS / NX_SNAP_FS_BEFORE snapshots by presented
// frame. Their budget (8 each) is per process and was spent on the boot frames, so a target that dozens of later
// passes re-begin (Inkopolis Square's 6a00fff368) could never be caught mid-pass.
bool snap_frame_ok() {
    static const char* env = std::getenv("NX_SNAP_FS_FRAME");
    static const uint64_t from = env ? std::strtoull(env, nullptr, 10) : 0;
    return !env || g_frame.load() >= from;
}

Targets g_pass;           // what the open pass renders to
GpuImage* g_pass_images[9];  // their images (8: depth), resolved once per pass for gather_textures
uint32_t g_pass_written = 0;  // targets the open pass's draws wrote: bit c colour c, bit 8 depth
uint64_t g_pass_ends[8];  // passes ended, by draw_end_rendering reason
// NX_SNAP_PASSES: the open pass' colour/depth images and the draw counter when it began, so draw_end_submit (the
// end of the frame) can report where the frame's drawing went.
GpuImage* g_pass_col = nullptr;
GpuImage* g_pass_dep = nullptr;
uint64_t g_pass_col_tex = 0;  // the NVNtexture* of g_pass_col (NX_SNAP_PASSES_TARGET chooses by this)
uint64_t g_pass_draws_at_begin = 0;uint64_t g_frame_begin_draws = 0;
uint64_t g_pass_number = 0;  // NX_SNAP_PASSES: the last pass begin_rendering logged for the frame
uint64_t g_submit_ns = 0;  // when the submit being replayed started
VkExtent2D g_pass_extent{};

// What this submit's command buffer already has bound and set. Vulkan keeps the pipeline, vertex and index buffers
// and dynamic state of a command buffer across its dynamic-rendering passes, and most draws repeated what the draw
// before them set (the vertex streams and the viewport of a whole pass): only what differs is recorded. Forgotten
// at each submit, on another command buffer, and when something else binds a pipeline there (the masked clear's
// fullscreen draw, nvn_mask_clear.cpp). NX_DRAW_SLOW: forgotten before every draw.
struct Bound {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t vertex_set = 0;  // bit s: binding s holds vertex[s]
    Upload vertex[16];
    bool has_index = false, has_dynamic = false;
    Upload index;
    VkIndexType index_type = VK_INDEX_TYPE_UINT16;
    VkViewport viewport{};
    VkRect2D scissor{};
    float blend[4] = {};
    uint32_t raster[10] = {};  // raster_dynamic's inputs: stencil reference and masks per face, the depth bias
} g_bound;
uint64_t g_state_set = 0, g_state_kept = 0;  // state commands recorded and left out, for the log

template <typename T>
bool same_bytes(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }

void bind_vertex(VkCommandBuffer cb, uint32_t binding, const Upload& u) {
    Upload& now = g_bound.vertex[binding];
    if ((g_bound.vertex_set >> binding & 1) && now.buffer == u.buffer && now.offset == u.offset) {
        g_state_kept++;
        return;
    }
    VkDeviceSize off = u.offset;
    p_vkCmdBindVertexBuffers(cb, binding, 1, &u.buffer, &off);
    now = u, g_bound.vertex_set |= 1u << binding, g_state_set++;
}

uint32_t instance_chunk_size(const ShaderInfo& vs, uint32_t instances, uint32_t limit) {
    // Splitting changes Vulkan BaseInstance. A shader that subtracts it from InstanceIndex
    // would restart its instance IDs at zero in every chunk instead of continuing the guest draw.
    constexpr uint32_t base_instance = 4425;  // SPIR-V BuiltIn BaseInstance
    if (limit && instances > limit &&
        std::find(vs.refl.builtins_in.begin(), vs.refl.builtins_in.end(), base_instance) ==
            vs.refl.builtins_in.end()) return limit;
    return instances;
}

void align_unit_point_viewport(VkViewport& vp) {
    const float x = vp.x + vp.width * 0.5f, y = vp.y + vp.height * 0.5f;
    vp.x += std::floor(x) + 0.5f - x;
    vp.y += std::floor(y) + 0.5f - y;
}

// Viewport, scissor, blend constants and the rasterizer's dynamic state (every pipeline declares them dynamic).
void set_dynamic(VkCommandBuffer cb, const VkViewport& vp, const VkRect2D& sc) {
    Bound& b = g_bound;
    const State& s = g_state;
    uint32_t raster[10] = {s.stencil_ref[0],        s.stencil_ref[1],        s.stencil_compare_mask[0],
                          s.stencil_compare_mask[1], s.stencil_write_mask[0], s.stencil_write_mask[1]};
    std::memcpy(raster + 6, &s.bias_factor, 4), std::memcpy(raster + 7, &s.bias_units, 4);
    std::memcpy(raster + 8, &s.bias_clamp, 4);
    bool slack = s.depth.depth_test && equal_slack_pass(s.depth);
    raster[9] = slack;
    bool all = !b.has_dynamic;
    b.has_dynamic = true;
    auto differs = [&](bool d) { return (all || d) ? (g_state_set++, true) : (g_state_kept++, false); };
    if (differs(!same_bytes(b.viewport, vp))) p_vkCmdSetViewport(cb, 0, 1, &vp), b.viewport = vp;
    if (differs(!same_bytes(b.scissor, sc))) p_vkCmdSetScissor(cb, 0, 1, &sc), b.scissor = sc;
    if (differs(std::memcmp(b.blend, s.blend_color, sizeof b.blend) != 0))
        p_vkCmdSetBlendConstants(cb, s.blend_color), std::memcpy(b.blend, s.blend_color, sizeof b.blend);
    if (differs(std::memcmp(b.raster, raster, sizeof raster) != 0))  // stencil reference and masks, depth bias
        raster_dynamic(cb, slack), std::memcpy(b.raster, raster, sizeof raster);  // (nvn_raster.cpp)
}

uint32_t g_pass_color_formats[8];  // what the begun pass's views were created with
uint8_t g_pass_view_null[8];
uint8_t g_pass_dummy[8];      // PATCH-DUMMY-COUNT: slot got a stand-in image (colour is DISCARDED for it)
uint64_t g_dummy_passes = 0;  // substitutions so far
void begin_rendering(VkCommandBuffer cb, const Targets& t) {
    CpuReplayScope cpu_scope(CpuReplayStage::Passes);
    if (clears_pending_other(t)) clears_flush(cb);  // other targets' clears first, in order
    // An image never written (layout UNDEFINED) has nothing to load: loadOp CLEAR to zero, not a LOAD of whatever
    // the memory held (G3, docs/nvn/DEBUG.md #50); a pending clear still wins (clears_apply). Env: bisecting.
    static const bool load_undefined = std::getenv("NX_UNDEFINED_LOAD") != nullptr;
    uint32_t fresh = 0;  // bit c colour c, bit 8 depth: begun cleared to 0 (depth 0, stencil 0)
    VkRenderingAttachmentInfo colors[8]{};
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    VkExtent2D extent{UINT32_MAX, UINT32_MAX};
    VkFormat formats[8]{};  // the views' (render pass objects)
    for (uint32_t k = 0; k < t.color_count; k++) {
        colors[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        GpuImage* img = t.colors[k] ? image_of(t.colors[k]) : nullptr;
        static const bool own_format = std::getenv("NX_RT_IMAGE_FORMAT") != nullptr;
        const VkFormat color_format = !img ? VK_FORMAT_UNDEFINED
                                      : own_format ? img->format : attachment_format(*img, t.views.format[k]);
        if (img && compressed_format(color_format)) img = nullptr;  // only an uncompressed block view is renderable
        // PATCH-COLOUR-SLOT-ASPECT (validation VUID-VkRenderingInfo-colorAttachmentCount-06087): a COLOUR slot that
        // resolves to a DEPTH image is not a colour attachment. The depth branch below has always checked
        // (`dimg->aspect != VK_IMAGE_ASPECT_COLOR_BIT`, :204) but this loop never did, so a colour slot naming an
        // image created with DEPTH_STENCIL_ATTACHMENT usage was bound as pColorAttachments[k] anyway. Vulkan
        // requires that image to have COLOR_ATTACHMENT usage; the layer reported it 10x in one boot
        // (docs/VALIDATION_LAYER_GAP.md), and the image-bound side is the same class of bug as the pipeline side
        // VUID-VkGraphicsPipelineCreateInfo-renderPass-06582, which declares the depth format D32 as a COLOUR
        // format. Dropping it here makes the pass and the pipeline agree on "no colour slot" instead of binding
        // something the driver may reject or render into the wrong plane. nvn_clears.cpp:247 already refuses the
        // same mismatch for clears, so this is the same rule at the same boundary.
        if (img && img->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
            static uint64_t colour_as_depth = 0;
            if (colour_as_depth++ < 20)
                log("nvn: colour slot %u names a DEPTH image (%llx, aspect %#x) -- not bound as a colour attachment",
                    k, (unsigned long long)t.colors[k], unsigned(img->aspect));
            img = nullptr;
        }
        // NX_ATLAS_OBJ_TRACE: every pass whose colour target RESOLVES to the subject image shape, whatever guest
        // handle named it. The record-time trace filtered on a resolved Texture object, so an unrecognised descriptor
        // copy fell through it silently; this cannot, because it looks at the image that is actually rendered into.
        if (img && atlas_obj_on() && img->width == 512 && img->height == 256 && img->levels == 10 &&
            img->nvn_format == 0x25) {
            static std::atomic<uint64_t> n{0};
            if (n.fetch_add(1, std::memory_order_relaxed) < 200)
                log("atlas obj: pass renders into 512x256 f25 L10 slot %u: handle %llx image %llx%s, frame %llu", k,
                    (unsigned long long)t.colors[k], (unsigned long long)img->image,
                    get<Texture>(t.colors[k]) ? "" : " (SYNTHETIC target, no Texture object)",
                    (unsigned long long)g_frame.load());
        }
        g_pass_images[k] = img;
        g_pass_color_formats[k] = VK_FORMAT_UNDEFINED, g_pass_view_null[k] = 1, g_pass_dummy[k] = 0;
        if (!img) continue;
        if (img->layout == VK_IMAGE_LAYOUT_UNDEFINED && !load_undefined) fresh |= 1u << k;
        transition(cb, *img, VK_IMAGE_LAYOUT_GENERAL);  // rendered images stay GENERAL (sampled while rendered)
        img->rendered = true;
        uint32_t level = std::min<uint32_t>(t.views.level[k], img->levels - 1);
        formats[k] = color_format;
        g_pass_color_formats[k] = formats[k];
        colors[k].imageView = attachment_view(*img, level, t.views.layer[k], formats[k]);
        g_pass_view_null[k] = colors[k].imageView ? 0 : 1;
        // NX_TRACE_CUBES=<first frame>: writes into cube images from that frame on. With 400 from the start, the log
        // ran out at the first 3D scene (frame ~171) and never reached a course load.
        static const char* trace_cubes = std::getenv("NX_TRACE_CUBES");
        static const uint64_t cube_from = trace_cubes ? std::strtoull(trace_cubes, nullptr, 10) : 0;
        static int cube_logs = 0;
        if (trace_cubes && (img->view_type == VK_IMAGE_VIEW_TYPE_CUBE || img->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
            g_frame >= cube_from && cube_logs++ < 2000)
            log("cubes: render into %llx level %u layer %u (%ux%u, %u levels, %u layers) view %s",
                (unsigned long long)t.colors[k], level, t.views.layer[k], img->width, img->height, img->levels,
                img->layers, colors[k].imageView == img->view ? "WHOLE IMAGE (fallback)" : "ok");
        colors[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        colors[k].loadOp = fresh >> k & 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        colors[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        const VkExtent2D view_extent = attachment_extent(*img, level, formats[k]);
        extent = {std::min(extent.width, view_extent.width), std::min(extent.height, view_extent.height)};
    }
    GpuImage* dimg = t.depth ? image_of(t.depth) : nullptr;
    if (dimg && compressed_image(*dimg)) dimg = nullptr;
    g_pass_images[8] = dimg;
    if (dimg && dimg->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        if (dimg->layout == VK_IMAGE_LAYOUT_UNDEFINED && !load_undefined) fresh |= 1u << 8;
        // PATCH-FRESH-DEPTH: NX_FRESH_DEPTH=1 clears every depth attachment to far on every pass that has draws to
        // come, whatever the guest asked for. A depth buffer left holding a nearer frame's values passes nothing under
        // a LESS test, which looks exactly like a missing pre-pass (nvn_clears.cpp's NX_CLEARDBG note).
        static const bool fresh_depth = std::getenv("NX_FRESH_DEPTH") != nullptr;
        if (fresh_depth) fresh |= 1u << 8;
        transition(cb, *dimg, VK_IMAGE_LAYOUT_GENERAL);
        dimg->rendered = true;
        uint32_t level = std::min<uint32_t>(t.views.level[8], dimg->levels - 1);
        depth.imageView = attachment_view(*dimg, level, t.views.layer[8]);
        depth.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        depth.loadOp = fresh >> 8 & 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.clearValue.depthStencil = {1.0f, 0};  // far (a fresh depth buffer; the course passes test LESS)
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        // PATCH-KEEP-COLOUR-AREA: ON by default, this IS the shipped path. NX_KEEP_COLOUR_AREA=0 turns it off and
        // restores the clipped fold for bisecting: the inverse-switch convention this runtime uses elsewhere
        // (NX_CLEARS_SCISSOR=0, NX_IMAGE_REUSE=0), read once into a static below and never per draw.
        //
        // A depth attachment SMALLER than the colour target shrinks the whole render area to the depth's size
        // (the min below), which clips the colour target at 1:1. Measured 2026-11-13: on the frames where the
        // news composite 6a00ffea80 (1570x921) holds correct content in only a 512x512 origin-anchored square,
        // the depth handle 6a00fff968 had resolved to a 512x512 incarnation, so extent became 512x512 and every
        // draw was clipped. The guest's own viewport and scissor were both FULL size (0 0 1570 921), so the
        // clip came entirely from this fold.
        //
        // Vulkan requires renderArea to lie within every attachment, so a 1570x921 area with a 512x512 depth
        // view is invalid and both cannot be kept. The wrongly-sized depth attachment is therefore DROPPED for
        // that pass, so the colour image renders whole instead of a fifth of its area, and it is logged: a depth
        // attachment of the wrong size is a resolution defect to fix at its source rather than to paper over
        // here. Safe for the composite specifically, whose draw has the depth test disabled
        // (`depth func 4 write 0 ... test 0`), so no pixel test depends on the attachment.
        //
        // Proven with the child-process A/B (sp2win/route-news-clip-ab.ps1, one binary, own logs): 0 strict
        // 512x512 rectangles in 40 composites with the fix, 3 in 40 in the fix-off control.
        //
        // The gate is EXPLICIT: only the value "0" turns the fix off. It used to be `getenv(...) != nullptr`, so
        // an empty string enabled it (the trap that voided control run ca5); an empty or other value now leaves
        // the shipped default on.
        static const char* keep_area_env = std::getenv("NX_KEEP_COLOUR_AREA");  // read once (static), not per draw
        static const bool keep_area = !(keep_area_env && std::strcmp(keep_area_env, "0") == 0);
        const VkExtent2D de{dimg->width >> level, dimg->height >> level};
        // extent == UINT32_MAX means NO colour attachment was folded (a depth-only pass): there the depth IS the
        // render area and must never be dropped. Without this guard the first version of this patch logged
        // "colour0 is 4294967295x4294967295" and dropped a legitimate depth attachment on depth-only passes.
        const bool have_colour_area = extent.width != UINT32_MAX && extent.height != UINT32_MAX;
        if (keep_area && have_colour_area && (de.width < extent.width || de.height < extent.height)) {
            static uint64_t drop_n = 0;
            if (drop_n++ < 40)
                log("KEEPCOLOUR f=%llu depth %llx is %ux%u but colour0 is %ux%u: dropping the depth attachment so "
                    "the colour area is not clipped (%llu so far)",
                    (unsigned long long)g_frame.load(), (unsigned long long)t.depth, de.width, de.height,
                    extent.width, extent.height, (unsigned long long)drop_n);
            dimg = nullptr;
            depth = VkRenderingAttachmentInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            g_pass_images[8] = nullptr;
        } else {
            extent = {std::min(extent.width, std::max(1u, de.width)), std::min(extent.height, std::max(1u, de.height))};
        }
    } else {
        dimg = nullptr;
    }
    if (extent.width == UINT32_MAX) extent = {1, 1};
    // A colour slot the game declared but the port has no image for (an unresolved or never created target): hand
    // Vulkan a real attachment anyway (attachment_dummy explains what lavapipe does with a null one).
    for (uint32_t k = 0; k < t.color_count; k++) {
        if (colors[k].imageView) continue;
        GpuImage* d = attachment_dummy(cb, extent, unused_slot_format());
        if (!d) continue;  // out of memory: the old null attachment (and the JIT crash) stays possible
        colors[k].imageView = d->view;
        colors[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        colors[k].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colors[k].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        g_pass_color_formats[k] = d->format;
        g_pass_view_null[k] = 0;
        // PATCH-DUMMY-COUNT: a substituted stand-in DISCARDS colour (loadOp/storeOp DONT_CARE) while a real depth
        // attachment keeps working - exactly the signature measured on the flickering news frame (depth written,
        // colour black from the first pass). The null-view counter below cannot see it because the line above zeroes
        // g_pass_view_null[k], so count the substitution separately and remember it per slot.
        g_pass_dummy[k] = 1;
        g_dummy_passes++;
    }
    VkRenderingAttachmentInfo stencil = depth;  // same view, its own loadOp
    uint32_t cleared = clears_apply(t, colors, depth, stencil);  // pending clears of these targets: loadOp CLEAR
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, extent};
    // PATCH-CLEAR-AREA (NX_CLEAR_AREA=<hex handle>): log any pass whose colour0 is the watched target and whose
    // render area OR scissor is smaller than that image. Two distinct ways to clip a target at 1:1, and they are
    // pixel-identical in output, so one line must carry both.
    //
    // Measured 2026-11-13: the news composite 6a00ffea80 holds correct scene content in a perfect 512x512
    // origin-anchored square with pure black outside, on ~1 frame in 20 (ab_a/06499, keep8/06488, ca1/6479+6481).
    // Those pixels match a full bright frame's corner at 99.87% (chance 14.86%) while a SCALED reading matches at
    // only 27.05% - so it is a crop at 1:1, which excludes the viewport (a small viewport would scale) and leaves
    // exactly two candidates: a small renderArea, or a small scissor.
    //
    // FIRST VERSION OF THIS INSTRUMENT WAS WRONG and its 45,000-pass clean run proved it: it fired only on passes
    // that CLEAR, on the theory that a small clear area leaves the outside uninitialised. But the composite is a
    // pass PAIR - a full-size CLEAR pass, then a LOAD pass that does the drawing - so a small area on the CLEAR
    // pass would have been caught while the LOAD pass, the one that actually clips the draws, was skipped.
    //
    // So: fire for ANY pass on the watched target whose renderArea or scissor is smaller than the image, and
    // report the loadOp so the two passes are distinguishable. Silent on healthy frames, no frame window (the
    // composite renders at in-pass index ~690 of ~727 and trace_pass()'s 8000-line budget truncates first), and a
    // periodic count so a zero-fire run is provably alive.
    static const char* ca_env = std::getenv("NX_CLEAR_AREA");
    static const uint64_t ca_target = ca_env && *ca_env ? std::strtoull(ca_env, nullptr, 16) : 0;
    if (ca_env && *ca_env && t.color_count && t.colors[0] == ca_target && g_pass_images[0]) {
        static uint64_t ca_passes = 0, ca_fired = 0;
        const GpuImage& ci = *g_pass_images[0];
        const bool area_small = extent.width < ci.width || extent.height < ci.height;
        const bool sc_small = g_state.has_scissor &&
                              (uint32_t(std::max(0, g_state.scissor[2])) < extent.width ||
                               uint32_t(std::max(0, g_state.scissor[3])) < extent.height);
        if (area_small || sc_small) {
            if (ca_fired++ < 400) {
                const uint32_t clv = std::min<uint32_t>(t.views.level[0], ci.levels - 1);
                log("CLEARAREA f=%llu tgt=%llx img=%ux%u lvl=%u extent=%ux%u AREA=%d SCISSOR=%d fresh=%d cleared=%d "
                    "loadop=%d layout=%d sc=%d %d %d %d hs=%d vp=%d %d %d %d hv=%d depth=%llx d=%ux%u n=%u",
                    (unsigned long long)g_frame.load(), (unsigned long long)t.colors[0], ci.width, ci.height, clv,
                    extent.width, extent.height, int(area_small), int(sc_small), int(fresh >> 0 & 1),
                    int(cleared >> 0 & 1), int(colors[0].loadOp), int(ci.layout), int(g_state.scissor[0]),
                    int(g_state.scissor[1]), int(g_state.scissor[2]), int(g_state.scissor[3]),
                    int(g_state.has_scissor), int(g_state.viewport[0]), int(g_state.viewport[1]),
                    int(g_state.viewport[2]), int(g_state.viewport[3]), int(g_state.has_viewport),
                    (unsigned long long)t.depth, dimg ? dimg->width : 0u, dimg ? dimg->height : 0u, t.color_count);
            }
        }
        if (++ca_passes % 5000 == 0)
            log("CLEARAREA summary: %llu watched passes, %llu fired", (unsigned long long)ca_passes,
                (unsigned long long)ca_fired);
    }
    ri.layerCount = 1;
    ri.colorAttachmentCount = t.color_count;
    ri.pColorAttachments = colors;
    if (dimg) {
        if (dimg->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ri.pDepthAttachment = &depth;
        if (dimg->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &stencil;
    }
    {
        static uint64_t null_passes = 0, logged_null = 0;
        static const bool trace_null = std::getenv("NX_TRACE_NULLVIEW") != nullptr;
        // PATCH-NULLVIEW-FRAME (trap #13's family): the 120-line budget below was spent from process start, so a run
        // that spent it on boot showed nothing at the news frames - the only frames the flicker affects. NX_TRACE_
        // NULLVIEW_FROM_FRAME/_TO_FRAME bound it by presented frame, as NX_MASK_LOG_FROM/TO already does. The counters
        // still count every pass; only the logging is gated, and the frame test is evaluated per call (trap #20: a
        // static initialiser latches on the first boot call).
        static const char* nv_from_env = std::getenv("NX_TRACE_NULLVIEW_FROM_FRAME");
        static const char* nv_to_env = std::getenv("NX_TRACE_NULLVIEW_TO_FRAME");
        static const uint64_t nv_from = nv_from_env ? std::strtoull(nv_from_env, nullptr, 10) : 0ull;
        static const uint64_t nv_to = nv_to_env ? std::strtoull(nv_to_env, nullptr, 10) : ~0ull;
        const uint64_t nv_frame = g_frame.load();
        const bool null_ok = nv_frame >= nv_from && nv_frame <= nv_to;
        for (uint32_t k = 0; k < t.color_count; k++) {
            if (g_pass_dummy[k] && trace_null && null_ok && logged_null++ < 120)
                log("nvn: pass with DUMMY colour view: slot %u of %u, texture %llx, asked format %d "
                    "(dummy pass #%llu)", k, t.color_count, (unsigned long long)t.colors[k], int(formats[k]),
                    (unsigned long long)g_dummy_passes);
            if (!colors[k].imageView) {
                null_passes++;
                if (trace_null && null_ok && logged_null++ < 120)
                    log("nvn: pass with NULL colour view: slot %u of %u, texture %llx, format %d (null pass #%llu)",
                        k, t.color_count, (unsigned long long)t.colors[k], int(formats[k]),
                        (unsigned long long)null_passes);
            }
        }
        if (t.depth && !dimg) {
            null_passes++;
            if (trace_null && null_ok && logged_null++ < 120)
                log("nvn: pass with NULL depth view: texture %llx (null pass #%llu)", (unsigned long long)t.depth,
                    (unsigned long long)null_passes);
        }
        if (trace_null && null_ok && null_passes && null_passes % 2000 == 0)
            log("nvn: null-view passes so far: %llu", (unsigned long long)null_passes);
    }
    // PATCH-SNAP-PASS: the colour target as it is just before this pass (before its load/clear).
    {
        static const char* snap_frame_env = std::getenv("NX_SNAP_PASS_FRAME");
        static const uint64_t snap_frame = snap_frame_env ? std::strtoull(snap_frame_env, nullptr, 10) : ~0ull;
        if (g_frame.load() == snap_frame && t.color_count && t.colors[0])
            if (GpuImage* snap = image_of(t.colors[0])) debug_snapshot(cb, *snap, g_stats.done);
    }
    counter_occlusion_prepare(cb); // query reset is outside either kind of render pass
    g_render_pass = render_pass_objects();
    if (g_render_pass)
        begin_render_pass(cb, t.color_count, formats, colors, dimg ? dimg->format : VK_FORMAT_UNDEFINED, depth, stencil,
                          extent);
    else
        p_vkCmdBeginRendering(cb, &ri);
    g_rendering = true;
    counter_occlusion_begin_pass(cb);
    g_pass_written = cleared | fresh;  // as a clear inside the pass: sampling it needs it stored first
    trace_pass("begin: cleared, fresh", t, cleared, fresh);
    trace_depth_desc(t);

    // NX_SNAP_PASSES=<frames>:<n> (nvn_debug.cpp): probe every n-th pass of each listed frame, then report every
    // pass of it. <frames> is one frame number or a comma/range list; pass k restarts at 1 in each probed frame, so
    // the k of a frame does not depend on how many frames precede it in the list. The draws-since-last-pass field
    // stays cumulative, exactly as it was for a single frame.
    if (debug_snap_frame(g_frame.load())) {
        static uint64_t passes = 0, pass_start_draws = 0, pass_frame = ~0ull;
        const uint64_t frame_now = g_frame.load();
        if (frame_now != pass_frame) pass_frame = frame_now, passes = 0;  // pass k restarts in each probed frame
        const uint64_t k = ++passes;
        GpuImage* col = t.color_count && t.colors[0] ? image_of(t.colors[0]) : nullptr;
        const uint64_t colour_tex = t.color_count ? t.colors[0] : 0;
        const uint64_t in_pass = g_stats.done - pass_start_draws;  // passes are reported when they begin
        g_pass_number = k;
        const bool snap = debug_snap_pass_wanted(frame_now, k, colour_tex, false);
        log("nvn: pass %llu f=%llu draw %llu begins (%llu in the previous pass): colour %llx (texture %llx) depth %llx%s",
            (unsigned long long)k, (unsigned long long)frame_now, (unsigned long long)g_stats.done,
            (unsigned long long)in_pass, col ? (unsigned long long)col->image : 0ull, (unsigned long long)colour_tex,
            dimg ? (unsigned long long)dimg->image : 0ull, snap ? " snapshot" : "");
        pass_start_draws = g_stats.done;
        if (snap) debug_snapshot_pass(cb, col, dimg, g_stats.done, k, false);  // a blit: no draw state
    }
    g_pass = t;
    g_pass_extent = extent;
    {  // NX_SNAP_PASSES: remember this pass' targets for the end-of-submit report (draw_end_submit)
        g_pass_col = t.color_count && t.colors[0] ? image_of(t.colors[0]) : nullptr;
        g_pass_col_tex = t.color_count ? t.colors[0] : 0;
        g_pass_dep = dimg;
        g_pass_draws_at_begin = g_stats.done;
    }
}

uint64_t g_dump_draws = 0, g_dump_request = 0;

// DispatchCompute: the bound program's compute stage over (x, y, z) groups, outside render passes, then a barrier
// so what it wrote is visible to what follows.
void dispatch(VkCommandBuffer cb, const Cmd& c) {
    static const bool off = std::getenv("NX_NO_COMPUTE") != nullptr;  // debug: skip compute dispatches
    if (off) return;
    const auto shaders = program_shaders(g_state.program);
    const ShaderInfo* cs = nullptr;
    if (shaders)
        for (const ShaderInfo* s : *shaders)
            if (s->stage == ShaderStage::Compute) cs = s;
    if (!cs) return;
    uint32_t x = uint32_t(c.i[0]), y = uint32_t(c.i[1]), z = uint32_t(c.i[2]);
    const uint8_t* args = c.n == 1 ? guest_bytes(c.a[0]) : nullptr;  // indirect: {x, y, z}
    if (c.n == 1 && !args) return;
    // Written by an earlier dispatch of this submit: only the GPU knows them (vkCmdDispatchIndirect, below).
    bool gpu_args = args && !written_separate() && written_overlaps(args, 12);
    if (args && !gpu_args) std::memcpy(&x, args, 4), std::memcpy(&y, args + 4, 4), std::memcpy(&z, args + 8, 4);
    if (!gpu_args && (!x || !y || !z)) return;
    trace_compute_once(cs, x, y, z);  // 0, 0, 0 for GPU arguments
    trace_nan_dispatch(cs);
    std::vector<const ShaderInfo*> stages{cs};
    const ProgramLayout& layout = program_layout(stages);
    VkPipeline pipeline = compute_pipeline(cs, layout);
    if (!pipeline) return;
    draw_end_rendering(cb, 2);
    gather_textures(layout);
    build_sets(cb, stages, layout);
    p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    bind_sets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout);
    if (gpu_profile_on()) gpu_profile_mark(cb, "compute " + cs->hash);
    if (!gpu_args || !written_indirect(cb, args)) p_vkCmdDispatch(cb, x, y, z);
    if (gpu_profile_on()) gpu_profile_mark(cb, "outside passes (clears, uploads, copies)");
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           nullptr, 0, nullptr);
    g_stats.dispatches++;
}

void vertex_read_barrier(VkCommandBuffer cb, const ShaderInfo* vs) {
    if (!g_vertex_pending || !vs) return;
    bool reads = false;
    for (size_t k = 0; k < g_textures.bindings.size() && !reads; k++)
        if (g_textures.bindings[k].first == vs && k < g_textures.resolved.size() && g_textures.resolved[k].texture)
            if (GpuImage* img = image_of(g_textures.resolved[k].texture))
                reads = img->rendered && img->rendered_at > g_vertex_visible_at;
    if (!reads) return;
    draw_end_rendering(cb, 1);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &mb, 0,
                           nullptr, 0, nullptr);
    g_vertex_pending = false, g_vertex_barriers++, g_vertex_visible_at = g_pass_serial;
}

bool draw(VkCommandBuffer cb, const Targets& t, uint32_t mode, bool indexed, const Cmd& c) {
    CpuReplayScope cpu_scope(CpuReplayStage::DrawSetup);
    g_stats.total++;
    // PATCH-DRAW-DROP: this return increments no counter, so a draw dropped here is invisible in the summary.
    // Count both causes separately and name them under NX_TRACE_DROPS=1.
    if (g_state.rasterizer_discard || !g_state.render_enable) {
        if (g_state.rasterizer_discard) g_stats.no_discard++; else g_stats.no_render_enable++;
        static const bool trace_drops = std::getenv("NX_TRACE_DROPS") != nullptr;
        if (trace_drops) {
            static uint64_t logged = 0;
            if (logged++ < 200)
                log("nvn drop f=%llu draw %llu: rasterizer_discard %d render_enable %d targets %u:%llx/%ux%u",
                    (unsigned long long)g_frame.load(), (unsigned long long)g_stats.done,
                    int(g_state.rasterizer_discard), int(g_state.render_enable), t.color_count,
                    (unsigned long long)t.colors[0],
                    t.color_count && image_of(t.colors[0]) ? image_of(t.colors[0])->width : 0u,
                    t.color_count && image_of(t.colors[0]) ? image_of(t.colors[0])->height : 0u);
        }
        return false;  // nothing reaches the targets
    }
    const auto stage_snapshot = program_shaders(g_state.program);
    const auto* shaders = stage_snapshot.get();
    if (!shaders || shaders->empty()) {
        g_stats.no_program++;
        return false;
    }
    const ShaderInfo* vs = nullptr;
    const ShaderInfo* fs = nullptr;
    for (const ShaderInfo* s : *shaders) {
        if (s->stage == ShaderStage::Vertex) vs = s;
        if (s->stage == ShaderStage::Fragment) fs = s;
    }
    if (!vs) {
        g_stats.no_vertex++;
        return false;
    }
    std::vector<const ShaderInfo*> swapped;  // NX_SWAP_FS / NX_SKIP_FS (nvn_draw_trace.cpp)
    if (!debug_shader_overrides(shaders, fs, swapped)) return false;
    const ProgramLayout& layout = program_layout(*shaders);

    // NX_SNAP_FS_BEFORE=<hash>[@<first draw>]: snapshot colour target 0 before draws with that fragment shader
    // (what a feedback pass like a tonemap reads), 8 at most.
    // PATCH-SNAP-FRAME: NX_SNAP_FS_FRAME=<first frame> gates both NX_SNAP_FS and NX_SNAP_FS_BEFORE by presented frame.
    // Their budget is per process, so without it the 8 snapshots are spent on the boot frames and a target that is
    // re-begun by dozens of later passes (Inkopolis Square's 6a00fff368) can never be caught mid-frame.
    {
        static const std::string before = std::getenv("NX_SNAP_FS_BEFORE") ? std::getenv("NX_SNAP_FS_BEFORE") : "";
        static const uint64_t from = before.find('@') != std::string::npos
                                         ? std::strtoull(before.c_str() + before.find('@') + 1, nullptr, 10) : 0;
        static int taken = 0;
        bool match = (fs && before.compare(0, 16, fs->hash) == 0) || before.compare(0, 16, vs->hash) == 0;
        if (!before.empty() && match && g_stats.total >= from && taken < 8 && snap_frame_ok() &&
            t.color_count && t.colors[0])
            if (GpuImage* img = image_of(t.colors[0])) {
                taken++;
                draw_end_rendering(cb, 6);
                debug_snapshot(cb, *img, 0xB0000000ull + g_stats.total);
            }
    }
    // Textures first: an upload or a layout change cannot happen inside the render pass.
    uint32_t gathered = gather_textures(layout);
    // A pass that neither tests nor writes depth but keeps its depth image bound while sampling that same image (the
    // world map's depth-to-colour linearization, fs 0aa56d1b): on Metal the image is then attached and read in one
    // encoder, which is undefined, and the copy came out 0 everywhere; the composite then took the player for
    // occluded (a flat silhouette, issue #50; DEBUG-2.md #67). The depth is unused: the pass runs without it.
    // NX_KEEP_SAMPLED_DEPTH=1: as before.
    Targets detached;
    const Targets& tt = [&]() -> const Targets& {
        static const bool keep = std::getenv("NX_KEEP_SAMPLED_DEPTH") != nullptr;
        const DepthStencilInfo& d = g_state.depth;
        if (keep || !t.depth || d.depth_test || d.depth_write || d.stencil_test) return t;
        GpuImage* dimg = image_of(t.depth);
        if (!dimg) return t;
        for (const ResolvedTexture& r : g_textures.resolved)
            if (r.texture && image_of(r.texture) == dimg) {
                static uint64_t n = 0;
                if (n++ == 0) log("nvn: a pass samples its own unused depth image: drawn without it (#50)");
                detached = t, detached.depth = 0;
                return detached;
            }
        return t;
    }();
    vertex_read_barrier(cb, vs);  // G4
    bool need_break = gathered & kNeedBreak;
    if (gathered & kSampledPending) clears_flush(cb);  // cleared (and stored) before it is sampled
    static const bool bytes = std::getenv("NX_TARGETS_MEMCMP") != nullptr;  // bisecting
    bool targets_changed = !g_rendering || (bytes ? std::memcmp(&g_pass, &tt, sizeof tt) != 0 : !targets_same(g_pass, tt));
    if (g_rendering && (need_break || targets_changed)) {
        (targets_changed ? g_stats.breaks_targets : g_stats.breaks_textures)++;
        draw_end_rendering(cb, 1);
    }

    build_sets(cb, *shaders, layout);
    // NX_ATLAS_PROBE: record this draw's colour targets and sampled handles by GUEST handle, so the surfaces that are
    // sampled but never drawn into can be named (nvn_atlas_probe.cpp). g_textures.resolved is what gather_textures
    // just filled for this draw; t is the pass's targets. Read-only.
    if (atlas_probe_on())
        atlas_probe_draw(g_frame.load(), tt, g_textures.resolved, fs ? fs->hash.c_str() : nullptr);
    // Vertex and index data before the pass begins: a range a dispatch of this submit wrote may need a GPU copy
    // (nvn_written.cpp), which cannot be recorded inside a pass.
    DrawInputs in;
    if (!draw_inputs_shared(cb, vs, indexed, c, in)) {
        g_stats.no_indices++;
        return false;
    }
    check_vertex_ranges(vs, fs, indexed, c, in);  // NX_CHECK_VERTS (nvn_written.cpp)
    if (!g_rendering) {
        // PATCH-PASSBEGIN-FRAME: NX_TRACE_PASSBEGIN_FROM_FRAME=<n> scopes the per-line-flushed passbegin
        // logging to the frames of interest. Without it the log only reaches ~frame 761 in 620 s.
        static const char* pbf = std::getenv("NX_TRACE_PASSBEGIN_FROM_FRAME");
        static const uint64_t pb_from = pbf ? std::strtoull(pbf, nullptr, 10) : 0ull;
        // NB: the frame comparison must NOT be part of the static init - a `static const bool` is evaluated once, on
        // the first draw (boot), where g_frame < pb_from, so it would latch false forever.
        static const bool passbegin_on = std::getenv("NX_TRACE_PASSBEGIN") != nullptr;
        const bool trace_begin = passbegin_on && (!pb_from || g_frame.load() >= pb_from);
        if (trace_begin) {
            std::string l = "passbegin:";
            char b[160];
            std::snprintf(b, sizeof b, " colors %u", t.color_count), l += b;
            for (uint32_t k = 0; k < t.color_count; k++) {
                GpuImage* im = t.colors[k] ? image_of(t.colors[k]) : nullptr;
                std::snprintf(b, sizeof b, " k%u:%llx/%d(view %d)", k, (unsigned long long)t.colors[k],
                              im ? int(im->format) : -1, im ? int(view_format(*im, t.views.format[k])) : -1), l += b;
            }
            std::snprintf(b, sizeof b, " depth %llx fs %s", (unsigned long long)t.depth,
                          fs ? fs->hash.c_str() : "-"), l += b;
            log("nvn:%s", l.c_str());
        }
        if (gpu_profile_on()) {
            GpuImage* img = t.color_count && t.colors[0] ? image_of(t.colors[0]) : nullptr;
            char label[128];
            std::snprintf(label, sizeof label, "%ux%u L%u fs %s", img ? img->width : 0, img ? img->height : 0,
                          t.views.level[0], fs ? fs->hash.c_str() : "-");
            gpu_profile_mark(cb, label);
        }
        begin_rendering(cb, tt);
    }

    // Pipeline.
    PipelineKey key;
    std::memset(&key, 0, sizeof key);  // the key is compared byte for byte
    key.vs = vs, key.fs = fs;
    key.topology = mode;
    key.attrib_count = uint32_t(std::min<size_t>(g_state.attribs.size(), 16));
    std::copy_n(g_state.attribs.begin(), key.attrib_count, key.attribs);
    key.stream_count = uint32_t(std::min<size_t>(g_state.streams.size(), 16));
    std::copy_n(g_state.streams.begin(), key.stream_count, key.streams);
    std::copy_n(g_state.blend, 8, key.blend);
    key.color = g_state.color, key.mask = g_state.mask, key.depth = g_state.depth, key.polygon = g_state.polygon;
    key.color_count = t.color_count, key.depth_clamp = g_state.depth_clamp;

    // NX_MASK_LOG=1: log each change of the colour write mask actually used by a draw, with frame/pass/draw and
    // fragment shader. g_state.mask is carried across submits, so this exposes a pass that inherits a stale mask.
    // NX_MASK_LOG_FROM/TO bound the window: log() flushes every line, which drops the frame rate ~4x, so a run
    // that logs from boot never reaches the plaza.
    static const bool mask_log = std::getenv("NX_MASK_LOG") != nullptr;
    static const uint64_t mask_lo = std::getenv("NX_MASK_LOG_FROM")
                                        ? std::strtoull(std::getenv("NX_MASK_LOG_FROM"), nullptr, 10)
                                        : 0;
    static const uint64_t mask_hi = std::getenv("NX_MASK_LOG_TO")
                                        ? std::strtoull(std::getenv("NX_MASK_LOG_TO"), nullptr, 10)
                                        : ~0ull;
    const uint64_t mask_frame = g_frame.load();
    if (mask_log && mask_frame >= mask_lo && mask_frame <= mask_hi) {
        static uint8_t last[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        if (std::memcmp(last, key.mask.mask, sizeof last) != 0) {
            std::memcpy(last, key.mask.mask, sizeof last);
            GpuImage* mi = t.color_count && t.colors[0] ? image_of(t.colors[0]) : nullptr;
            log("nvn mask f=%llu pass=%llu draw=%llu m=%x/%x/%x/%x/%x/%x/%x/%x fs=%s cc=%u "
                "tgt=%llx %ux%u vkfmt=%d nvnf=%u",
                (unsigned long long)mask_frame, (unsigned long long)g_pass_number,
                (unsigned long long)g_stats.done, key.mask.mask[0], key.mask.mask[1], key.mask.mask[2],
                key.mask.mask[3], key.mask.mask[4], key.mask.mask[5], key.mask.mask[6], key.mask.mask[7],
                fs ? fs->hash.c_str() : "-", key.color_count, (unsigned long long)mi,
                mi ? mi->width : 0, mi ? mi->height : 0, mi ? int(mi->format) : -1,
                mi ? mi->nvn_format : 0);
        }
    }
    // PATCH-BLEND-DUMP: what the pipeline will actually do with colour, for this (pass, fragment shader). Blend with
    // ZERO factors paints black whatever the shader returns, and a VK_FORMAT_UNDEFINED colour attachment swallows the
    // colour write while depth still updates - both produce "depth written, colour black", which is the flicker's
    // measured signature. Frame-gated like the other traces (trap #13: a boot-spent budget shows nothing later).
    {
        static const bool blend_log = std::getenv("NX_BLEND_DUMP") != nullptr;
        static const char* bf_env = std::getenv("NX_BLEND_DUMP_FROM_FRAME");
        static const char* bt_env = std::getenv("NX_BLEND_DUMP_TO_FRAME");
        static const uint64_t bf_from = bf_env ? std::strtoull(bf_env, nullptr, 10) : 0ull;
        static const uint64_t bf_to = bt_env ? std::strtoull(bt_env, nullptr, 10) : ~0ull;
        const uint64_t bf_now = g_frame.load();
        if (blend_log && bf_now >= bf_from && bf_now <= bf_to) {
            static uint64_t last_sig = ~0ull;
            uint64_t sig = 1469598103934665603ull;
            auto mix = [&sig](uint64_t v) { sig = (sig ^ v) * 1099511628211ull; };
            mix(g_frame.load()), mix(g_pass_number), mix(g_pass.color_count);
            char body[512];
            size_t used = 0;
            for (uint32_t k = 0; k < g_pass.color_count; k++) {
                const BlendTarget& b = g_state.blend[k];
                const bool on = g_state.color.blend_enable[k] != 0;
                mix(on ? 1 : 0), mix(b.src_rgb), mix(b.dst_rgb), mix(b.eq_rgb), mix(b.src_a), mix(b.dst_a),
                    mix(b.eq_a), mix(g_state.mask.mask[k]);
                used += size_t(std::snprintf(body + used, sizeof body - used,
                                             " c%u on=%d src=%u dst=%u eq=%u srca=%u dsta=%u eqa=%u m=%x fmt=%d",
                                             k, int(on), b.src_rgb, b.dst_rgb, b.eq_rgb, b.src_a, b.dst_a, b.eq_a,
                                             g_state.mask.mask[k], int(g_pass_color_formats[k])));
                if (used >= sizeof body) break;
            }
            mix(uint64_t(g_pass_color_formats[0]));
            if (sig != last_sig) {  // one line per distinct (pass, blend state): keeps the log readable
                last_sig = sig;
                log("nvn blend f=%llu pass=%llu fs=%s cc=%u%s", (unsigned long long)bf_now,
                    (unsigned long long)g_pass_number, fs ? fs->hash.c_str() : "-", g_pass.color_count, body);
            }
        }
    }
    // The pipeline's attachment formats must be the pass's, not the key's zero: begin_rendering recorded them above.
    // (They were lost with a deleted line during an instrumentation cycle, and every pipeline was then built with
    // VK_FORMAT_UNDEFINED attachments: the game issued the same draws, the GPU rasterised into nothing, and every
    // readback came back black while the pass log still resolved the real image.)
    for (uint32_t k = 0; k < t.color_count; k++) key.color_formats[k] = VkFormat(g_pass_color_formats[k]);
    // PATCH-DEPTH-FORMAT-MATCHES-PASS (regression fix for the shipped default-on depth drop): the pipeline's
    // depthAttachmentFormat must be the PASS's, read from the pass's own verdict, not recomputed from tt.depth.
    //
    // THE DEFECT THIS FIXES. PATCH-KEEP-COLOUR-AREA (on by default since 5f76487) DROPS a depth attachment that is
    // smaller than the colour extent: begin_rendering sets its local `dimg = nullptr`, clears `depth` and
    // `g_pass_images[8]`, and the pass is then begun with NO depth attachment. But this line used to re-derive the
    // format from `tt.depth` -- exactly the handle the drop never touched -- so the pipeline kept declaring a
    // depth format with depthTestEnable set while the dynamic-rendering pass bound no depth attachment at all.
    // That is undefined behaviour on any real driver: the attachment a pipeline declares must belong to the pass it
    // is drawn in. Before this fix the two disagreed; now both say "no depth", so the depth test deterministically
    // does not run. Removing that UB is the reason this is worth shipping on its own.
    //
    // WHY g_pass_dep AND NOT g_pass_images[8]. g_pass_images[8] does NOT mean "the pass has depth": it is assigned
    // at the top of begin_rendering (nvn_draw.cpp:203) BEFORE the aspect test, so when a depth slot resolves to a
    // COLOUR image (PATCH-DEPTH-DESC-EMBEDDED, nvn_image.cpp:130-135) it holds that colour image, and using it here
    // would set depthAttachmentFormat to a colour VkFormat -- a worse error than the one being fixed. g_pass_dep is
    // assigned after the whole if/else (nvn_draw.cpp:423), so it is post-drop, post-aspect and post-compression: the
    // pass's answer, exactly as the pass will be built.
    //
    // BEHAVIOUR CHANGE THAT IS NOT ABOUT FORMATS (unmeasured). cull_decision() derives everything from
    // key.depth_format (nvn_pipeline.cpp:282 depth_attached, :284 cull_2d, :285 cull_mode, :287 front-face flip).
    // With UNDEFINED here, cull_2d becomes TRUE, cull_mode is forced to VK_CULL_MODE_NONE and the front-face flip
    // stops -- on every misfolded pass. Predicted from code, NOT measured: those draws should move from
    // `attached=1 used={0,1} cull2d={0,1} mode={0,1,2} front=1` to `attached=0 used=* cull2d=1 mode=0 front=0`,
    // which is the column already observed for genuinely depth-less draws. This lands on the open dark-frame
    // family (SP2-004/SP2-006); the before/after cull comparison is a separate, byte-identical re-run.
    //
    // A new pipeline-cache entry (UNDEFINED vs D32) is correct and bounded by NX_PIPE_CAP; expect more eviction
    // churn. The guard is still required: both g_pass_dep and g_pass are globals, stale across passes.
    key.depth_format = pass_open_on(t) && g_pass_dep ? g_pass_dep->format : VK_FORMAT_UNDEFINED;
    static const bool trace_views = std::getenv("NX_TRACE_VIEWS") != nullptr;
    if (trace_views) {
        static uint64_t last_pipe = ~0ull, last_pass = ~0ull;
        static unsigned long nulls = 0;
        static int logged = 0;
        uint64_t p = 0, q = 0;
        for (uint32_t k = 0; k < 8; k++)
            p = p * 1000003 + uint64_t(key.color_formats[k]), q = q * 1000003 + uint64_t(g_pass_color_formats[k]),
            nulls = nulls + (g_pass_view_null[k] & 1);
        if ((p != last_pipe || q != last_pass) && logged++ < 120) {
            last_pipe = p, last_pass = q;
            std::string l = "drawviews:";
            char b[200];
            std::snprintf(b, sizeof b, " cc %u fs %s", key.color_count, fs ? fs->hash.c_str() : "-"), l += b;
            for (uint32_t k = 0; k < key.color_count; k++)
                std::snprintf(b, sizeof b, " k%u pipe=%d pass=%d viewnull=%u img=%llx", k,
                              int(key.color_formats[k]), int(g_pass_color_formats[k]),
                              unsigned(g_pass_view_null[k]), (unsigned long long)t.colors[k]), l += b;
            log("nvn:%s", l.c_str());
        }
    }
    // PATCH-CULL-TRACE (NX_CULL_TRACE): record the cull / front-face decision this draw's pipeline is built with,
    // against the colour target and the frame, so a bright news frame and a dark one can be diffed on it. Called
    // here, at the one place key.depth_format is known, so the line reports the values the pipeline really gets.
    trace_cull_decision(g_frame.load(), g_pass_number, t.color_count ? t.colors[0] : 0,
                        vs ? vs->hash.c_str() : "-", fs ? fs->hash.c_str() : "-", key);
    // PATCH-STUDIO-SIG (NX_STUDIO_SIG): what this studio draw samples and which fragment uniforms it reads,
    // hashed per frame. The depth identity between bright and dark frames excludes geometry, so these are
    // the inputs left that can change colour without changing depth.
    studio_sig_note(g_frame.load(), t.color_count ? t.colors[0] : 0, vs ? vs->hash.c_str() : "-",
                    fs ? fs->hash.c_str() : "-");
    VkPipeline pipeline = graphics_pipeline(key, layout);
    if (!pipeline) {
        g_stats.no_pipeline++;
        return false;
    }

    CpuReplayScope cpu_driver_scope(CpuReplayStage::DriverCommands);
    if (g_bound.cb != cb || draw_slow(kSlowState)) g_bound = Bound{}, g_bound.cb = cb;
    if (g_bound.pipeline != pipeline) {
        p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        g_bound.pipeline = pipeline, g_state_set++;
    } else {
        g_state_kept++;
    }
    bind_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout);

    // The vertex buffers resolved above, plus the zero stream (binding 15).
    for (uint32_t s = 0; s < 15; s++)
        if (in.used >> s & 1) bind_vertex(cb, s, in.vertex[s]);
    bind_vertex(cb, 15, zero_stream());

    VkViewport vp{0, 0, float(g_pass_extent.width), float(g_pass_extent.height), 0, 1};
    if (g_state.has_viewport)
        vp = {float(g_state.viewport[0]), float(g_state.viewport[1]), float(g_state.viewport[2]),
              float(g_state.viewport[3]), g_state.depth_near, g_state.depth_far};
    // NVN's upper-left window origin (what Wonder sets) maps NDC +Y to the top of the render target, like D3D;
    // Vulkan maps it to the bottom. A negative-height viewport gives NVN's mapping, and with it NVN's front faces.
    // (Before this, the front face was inverted instead: triangles were culled right, but every render target was
    // upside down, which the post chain undid in some scenes and not in others: the first course showed a
    // mirrored sky.)
    vp.y += vp.height, vp.height = -vp.height;
    // NVN's unit reduction point at NDC (0,0) belongs to floor(window center). Put it at that
    // pixel's center so Vulkan's edge tie cannot select the preceding pixel. Only apply this
    // after proving constant Position and PointSize: moving arbitrary/fractional points is not safe.
    if (mode == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && constant_unit_point(vs)) align_unit_point_viewport(vp);
    VkRect2D sc{{0, 0}, g_pass_extent};
    if (g_state.has_scissor)
        sc = {{std::max(0, g_state.scissor[0]), std::max(0, g_state.scissor[1])},
              {uint32_t(std::max(0, g_state.scissor[2])), uint32_t(std::max(0, g_state.scissor[3]))}};
    set_dynamic(cb, vp, sc);

    // Missing fragment stages can omit discard tests while stencil/depth still
    // passes. Query counts then describe that incomplete pipeline, not game ink.
    // Keep the normal path to one cached flag check; never substitute coverage.
    static const bool missing_query_trace=[] {
        const char* e=std::getenv("NX_OCCLUSION_MISSING_FS_TRACE");
        return e && std::atoi(e)!=0;
    }();
    if (missing_query_trace && !fs && counter_occlusion_pass_active(cb)) {
        static unsigned reports=0;
        static std::set<uint64_t> seen;
        if (reports<128 && seen.insert(g_state.program).second)
            if (const std::string missing=program_missing_fragments(g_state.program); !missing.empty()) {
                log("OCCLUSION_MISSING_FS frame=%llu draw=%llu program=%llx vs=%s missing_fs=%s target=%llx colors=%u stencil=%d depth=%d",
                    (unsigned long long)g_frame.load(),(unsigned long long)g_stats.done,
                     (unsigned long long)g_state.program,vs->hash.c_str(),missing.c_str(),
                    (unsigned long long)(t.color_count?t.colors[0]:0),t.color_count,
                    int(g_state.depth.stencil_test),int(g_state.depth.depth_test));
                ++reports;
            }
    }
    trace_skin(indexed, c, vs, fs);
    // Limit large instance batches for software drivers only where splitting preserves shader semantics.
    // firstInstance advances InstanceIndex and instance-rate fetches, but also changes BaseInstance.
    // NX_INSTANCE_CHUNK=0 turns splitting off for every shader.
    static const uint32_t instance_chunk = [] {
        const char* e = std::getenv("NX_INSTANCE_CHUNK");
        return e ? uint32_t(std::strtoul(e, nullptr, 10)) : 4096u;
    }();
    uint32_t instances = uint32_t(std::max(1, c.i[3]));
    uint32_t chunk = instance_chunk_size(*vs, instances, instance_chunk);
    if (indexed) {
        uint32_t count = uint32_t(c.i[0]);
        if (g_bound.has_index && g_bound.index.buffer == in.index.buffer && g_bound.index.offset == in.index.offset &&
            g_bound.index_type == in.index_type) {
            g_state_kept++;
        } else {
            p_vkCmdBindIndexBuffer(cb, in.index.buffer, in.index.offset, in.index_type);
            g_bound.has_index = true, g_bound.index = in.index, g_bound.index_type = in.index_type, g_state_set++;
        }
        bool q = false;
        if (zero_draws_on() && !counter_occlusion_pass_active(cb)) {
            // Diagnostic labels are built only when a query is actually requested.
            // In normal play this avoids string concatenation/allocation per draw.
            static const bool zero_detail = std::getenv("NX_ZERO_DETAIL") != nullptr;
            std::string zero_label = vs->hash + " " + (fs ? fs->hash : std::string("-"));
            if (zero_detail)
                zero_label += " count=" + std::to_string(c.i[0]) + " first=" + std::to_string(c.i[1]) +
                              " inst=" + std::to_string(c.i[3]) + (indexed ? " idx" : " arr");
            q = zero_draws_begin(cb, zero_label);
        }
        for (uint32_t at = 0; at < instances; at += chunk)
            p_vkCmdDrawIndexed(cb, count, std::min(chunk, instances - at), 0, c.i[1], uint32_t(c.i[2]) + at);
        if (q) zero_draws_end(cb);
    } else {
        bool q = false;
        if (zero_draws_on() && !counter_occlusion_pass_active(cb)) {
            static const bool zero_detail = std::getenv("NX_ZERO_DETAIL") != nullptr;
            std::string zero_label = vs->hash + " " + (fs ? fs->hash : std::string("-"));
            if (zero_detail)
                zero_label += " count=" + std::to_string(c.i[0]) + " first=" + std::to_string(c.i[1]) +
                              " inst=" + std::to_string(c.i[3]) + (indexed ? " idx" : " arr");
            q = zero_draws_begin(cb, zero_label);
        }
        for (uint32_t at = 0; at < instances; at += chunk)
            p_vkCmdDraw(cb, uint32_t(c.i[1]), std::min(chunk, instances - at), uint32_t(c.i[0]), uint32_t(c.i[2]) + at);
        if (q) zero_draws_end(cb);
    }
    g_stats.done++;
    g_pass_written |= ((1u << t.color_count) - 1) | (g_state.depth.depth_write || g_state.depth.stencil_test ? 1u << 8 : 0);
    // NX_SNAP_FS=<hash>,<hash>[@<first draw>]: also snapshot after draws with those fragment shaders (8 at most, or
    // NX_SNAP_FS_MAX).
    static const std::string snap_fs = std::getenv("NX_SNAP_FS") ? std::getenv("NX_SNAP_FS") : "";
    static const uint64_t snap_from = snap_fs.find('@') != std::string::npos
                                          ? std::strtoull(snap_fs.c_str() + snap_fs.find('@') + 1, nullptr, 10) : 0;
    static int snap_count = 0;
    static const int snap_max = std::getenv("NX_SNAP_FS_MAX") ? std::atoi(std::getenv("NX_SNAP_FS_MAX")) : 8;
    bool snap_by_fs = !snap_fs.empty() && g_stats.done >= snap_from && snap_count < snap_max && snap_frame_ok() &&
                      ((fs && snap_fs.find(fs->hash) != std::string::npos) ||
                       snap_fs.find(vs->hash) != std::string::npos) &&
                      ++snap_count;  // the vertex shader's hash matches too
    // PATCH-SNAP-GATE: a snapshot has to end the draw's pass first (the blit reads the target as a
    // whole), but only a requested snapshot may end it: ending it for every open pass snapshotted every
    // draw (a 1080p blit, readback and 6.2 MB PPM write, ~0.7 s per draw) and stalled the frame loop.
    bool snap = snap_by_fs || snap_follow(t, vs, fs, g_textures.handles) || debug_snap_wanted(g_stats.done);
    if (snap) {
        if (pass_open_any()) draw_end_rendering(cb, 6);
        if (t.color_count && t.colors[0])
            if (GpuImage* img = image_of(t.colors[0])) debug_snapshot(cb, *img, g_stats.done);
    }
    // NX_DUMP_ON_TARGET=<hex NVNtexture*>: every NX_DUMP_FRAMES-th draw into it asks for NX_DUMP_TEXTURES to be read
    // back right after this submit (before later frames change them).
    static const char* dump_env = std::getenv("NX_DUMP_ON_TARGET");
    static const uint64_t dump_target = dump_env ? std::strtoull(dump_env, nullptr, 16) : 0;
    if (dump_target && t.colors[0] == dump_target) g_dump_request = ++g_dump_draws;
    // NX_DUMP_ON_FS=<fs hash>[,...]: a draw with one of these fragment shaders dumps its target 0 and what it samples.
    static const std::string dump_fs = [] { const char* e = std::getenv("NX_DUMP_ON_FS"); return std::string(e ? e : ""); }();
    static const uint64_t dump_from = [] { const char* e = std::getenv("NX_DUMP_FROM"); return e ? std::strtoull(e, nullptr, 10) : 0; }();
    if (!dump_fs.empty() && fs && g_frame >= dump_from && dump_fs.find(fs->hash) != std::string::npos && g_dump_draws < 400 &&
        t.colors[0] && image_of(t.colors[0]) && (std::getenv("NX_DUMP_ANY") || image_of(t.colors[0])->view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
                                                           image_of(t.colors[0])->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)) {
        debug_dump_add(t.colors[0]);
        for (const ResolvedTexture& r : g_textures.resolved) debug_dump_add(r.texture);
        g_dump_request = ++g_dump_draws;
    }
    trace_draw(t, mode, indexed, c, vs, fs, g_textures.bindings, g_textures.handles);
    return true;
}

}  // namespace

// NX_SNAP_PASSES=<frame>:<n>: the end of the probed frame's submit, with its last pass ended and its pending clears
// applied, so every pass of the frame is reported with the draws it took and snapshot k+1 (pass k as it ended, once
// the whole pass has been replayed). The pass k snapshot at begin_rendering is its target as it was before k: a blit
// is a transfer, so it cannot be optimised away.
void draw_end_frame(VkCommandBuffer cb) {
    // NX_SNAP_PASSES=<frames>:<n> (nvn_debug.cpp): the end of each probed frame's submit, with its last pass ended
    // and its pending clears applied, so every pass of the frame is reported with the draws it took and snapshot k+1
    // (pass k as it ended, once the whole pass has been replayed). The pass k snapshot at begin_rendering is its
    // target as it was before k: a blit is a transfer, so it cannot be optimised away.
    if (studio_sig_on()) studio_sig_log(g_frame.load());  // PATCH-STUDIO-SIG: independent of the
                                                          // NX_SNAP_PASSES frame gate
    if (debug_snap_frame(g_frame.load())) {
        const uint64_t last = g_pass_number;  // the pass being ended is the last one begin_rendering logged
        if (last && g_pass_col) {
            const uint64_t colour_tex = g_pass_col_tex;
            const bool snap = debug_snap_pass_wanted(g_frame.load(), last, colour_tex, true);
            log("nvn: pass %llu f=%llu draw %llu ends (%llu draws): colour %llx depth %llx%s", (unsigned long long)last,
                (unsigned long long)g_frame.load(), (unsigned long long)g_stats.done,
                (unsigned long long)(g_stats.done - g_pass_draws_at_begin), (unsigned long long)g_pass_col->image,
                g_pass_dep ? (unsigned long long)g_pass_dep->image : 0ull, snap ? " snapshot" : "");
            if (snap) debug_snapshot_pass(cb, g_pass_col, g_pass_dep, g_stats.done, last, true);
            g_pass_col = nullptr;  // the pass is over: the next draw_end_frame belongs to another frame or another pass
        }
        log("nvn: frame %llu submit end: %llu draws in this submit, beginning at draw %llu",
            (unsigned long long)g_frame.load(), (unsigned long long)(g_stats.done - g_frame_begin_draws),
            (unsigned long long)g_frame_begin_draws);
        g_frame_begin_draws = g_stats.done;
        trace_flush_mark();  // NX_TRACE_PASS_END: the frame's line is in the log; the replay now ends its last call list
        draw_trace_summary();  // NX_TRACE_DRAWS: flush the draws traced so far for this frame
    }
}
void draw_end_submit() {  // after the submit's fence: compute results to guest memory, debug snapshots
    const bool stats_on = host_stats_on();
    const uint64_t stats_t0 = stats_on ? plat::monotonic_ns() : 0;
    debug_snapshots_write();
    const uint64_t stats_t1 = stats_on ? plat::monotonic_ns() : 0;
    std::vector<WriteBack> wbs = draw_take_write_backs();
    uint64_t stats_bytes = 0;
    for (const WriteBack& w : wbs) stats_bytes += w.size;
    for (const WriteBack& w : wbs) {
        trace_nan_write_back(w.from, w.to, w.size);
        apply_write_back(w);
    }
    if (stats_on && (plat::monotonic_ns() - stats_t0) > 5'000'000ull)
        log("NWB f=%llu ranges=%zu bytes=%llu snapshots=%.1fms writebacks=%.1fms", (unsigned long long)g_frame.load(),
            wbs.size(), (unsigned long long)stats_bytes, double(stats_t1 - stats_t0) / 1e6,
            double(plat::monotonic_ns() - stats_t1) / 1e6);
}

std::vector<WriteBack> draw_take_write_backs() {  // an asynchronous submit copies them when it is retired
    std::vector<WriteBack> v = written_take();  // one per written range (disjoint), then NX_COMPUTE_SEPARATE's
    v.insert(v.end(), separate_write_backs().begin(), separate_write_backs().end());
    separate_write_backs().clear();
    return v;
}

void draw_begin_submit() {
    // (tried: resetting g_state.mask to NVN's 0xFFFFFFFF default here. It blacked out every frame, so the carried
    // state is what this title relies on; left out.)
    g_rendering = false;
    g_vertex_pending = false, g_vertex_visible_at = g_pass_serial;  // each command buffer begins with a full barrier
    g_bound = Bound{};  // a new command buffer
    submit_lists_reset();
    sets_begin_submit();
    clears_begin_submit();
    g_submit_ns = plat::monotonic_ns();
    dedup_reset();
    written_reset();
    pipeline_begin_submit();
}

uint64_t recorded_draws();

void draw_log_stats() {
    if (g_vertex_barriers) log("nvn passes: %llu vertex-read barriers (G4)", (unsigned long long)g_vertex_barriers);
    dedup_log();
    render_pass_log();
    written_log();
    sampled_ready_log();
    per_vertex_members_log();  // how many modules the clip/cull strip rewrote (VUID-...-00710)
    // PATCH-DUMMY-COUNT: how many passes began with a substituted stand-in colour view. Such a pass DISCARDS colour
    // (loadOp/storeOp DONT_CARE) while a real depth attachment keeps writing, so a non-zero, rising count on a screen
    // that renders black is the defect and not a rendering quirk.
    if (g_dummy_passes)
        log("nvn passes: %llu colour slots got a substituted stand-in view (colour discarded for them)",
            (unsigned long long)g_dummy_passes);
    sets_log();
    if (g_state_set + g_state_kept)
        log("nvn: draw state: %llu binds and sets recorded, %llu already in place", (unsigned long long)g_state_set,
            (unsigned long long)g_state_kept);
    g_state_set = g_state_kept = 0;
    clears_log();
    log("nvn passes ended: %llu submit end, %llu draw, %llu dispatch, %llu clear of other targets, %llu clear larger than "
        "the pass, %llu copy, %llu snapshot, %llu SetRenderTargets", (unsigned long long)g_pass_ends[0],
        (unsigned long long)g_pass_ends[1], (unsigned long long)g_pass_ends[2], (unsigned long long)g_pass_ends[3],
        (unsigned long long)g_pass_ends[4], (unsigned long long)g_pass_ends[5], (unsigned long long)g_pass_ends[6],
        (unsigned long long)g_pass_ends[7]);
    Stats& t = g_stats;
    log("nvn draws: %llu recorded, %llu replayed:", (unsigned long long)recorded_draws(), (unsigned long long)t.total);
    log("nvn draws: %llu total, %llu done, %llu no program, %llu no vertex shader, %llu no pipeline, %llu no indices",
        (unsigned long long)t.total, (unsigned long long)t.done, (unsigned long long)t.no_program,
        (unsigned long long)t.no_vertex, (unsigned long long)t.no_pipeline, (unsigned long long)t.no_indices);
    if (t.no_discard || t.no_render_enable)
        log("nvn draws dropped: %llu rasterizer_discard, %llu render_enable off",
            (unsigned long long)t.no_discard, (unsigned long long)t.no_render_enable);
    log("nvn passes: %llu ended by a draw's texture uploads or layout changes, %llu by new targets, %llu dispatches",
        (unsigned long long)t.breaks_textures, (unsigned long long)t.breaks_targets, (unsigned long long)t.dispatches);
}

void pass_end_only(VkCommandBuffer cb, int reason) {
    CpuReplayScope cpu_scope(CpuReplayStage::Passes);
    if (!g_rendering) return;
    g_pass_ends[reason & 7]++, trace_pass("end: reason", g_pass, uint32_t(reason), 0);
    counter_occlusion_end_pass(cb);
    if (g_render_pass)
        p_vkCmdEndRenderPass(cb);
    else
        p_vkCmdEndRendering(cb);
    g_rendering = false;
    // What the pass wrote is read by what follows (sampled, copied, loaded by the next pass), and what it sampled may
    // be rendered over next. The images stay GENERAL, so transition() records no barrier. Metal (MoltenVK) and the
    // Intel driver ordered passes anyway; NVIDIA overlaps them, and later passes read half-written tiles: the course
    // HUD in blocks (DEBUG-2 #71). NX_NO_PASS_BARRIER=1: none, as before (bisecting).
    // Narrow (PHASE4.md G4; NX_PASS_BARRIER_NARROW=1): the later stages only, so the next pass's vertex work and
    // binning may start while this one finishes. A draw whose vertex shader samples a rendered image gets a barrier
    // of its own first (vertex_read_barrier). By default ALL_COMMANDS, as before.
    static const bool no_barrier = std::getenv("NX_NO_PASS_BARRIER") != nullptr;
    if (!no_barrier) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                           VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        VkPipelineStageFlags dst = narrow_pass_barrier()
                                       ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                       : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
        g_vertex_pending |= narrow_pass_barrier();
    }
    g_pass_serial++;
    for (uint32_t k = 0; k < 9; k++)  // this pass's targets only (the other slots may name freed images)
        if ((k < g_pass.color_count || (k == 8 && g_pass.depth)) && g_pass_images[k])
            g_pass_images[k]->rendered_at = g_pass_serial;
    for (uint32_t k = 0; k < g_pass.color_count; k++)
        if ((g_pass_written & (1u << k)) && g_pass_images[k])
            if (const auto* t = get<Texture>(g_pass.colors[k]))
                readback_linear_texture(cb, *t, *g_pass_images[k], separate_write_backs());
    gpu_profile_mark(cb, "outside passes (clears, uploads, copies)");
}
void draw_end_rendering(VkCommandBuffer cb, int reason) {  // and the pending clears (nvn_clears.cpp)
    replay::draw_trace_capture_end();  // NX_TRACE_DRAWS: keep the lines of the draws this call list just traced
    pass_end_only(cb, reason);
    clears_flush(cb);
}
bool trace_capture_active() { return replay::g_trace_capture; }

// NX_TRACE_PASS_END (nvn_draw.cpp): one line per replayed call list, with the number of its draws.  The frame's
// report is written at its replay (draw_end_frame), so a reporter that prints file offsets with counters cannot be
// matched to it; these lines carry the file position (plat::log_pos) instead.
void trace_flush_mark() {
    static const bool on = std::getenv("NX_TRACE_PASS_END") != nullptr;
    if (!on) return;
    log("MARK pos %llu draw %llu capture %d lines %zu at end of a call list", (unsigned long long)plat::log_pos(),
        (unsigned long long)g_stats.done, int(replay::g_trace_capture), replay::g_trace_lines.size());
}
bool pass_open() { return g_rendering; }
bool pass_open_on(const Targets& t) { return g_rendering && targets_same(g_pass, t); }
bool pass_open_any() { return g_rendering; }
VkExtent2D pass_extent() { return g_pass_extent; }
void pass_begin(VkCommandBuffer cb, const Targets& t) { begin_rendering(cb, t); }
// After a clear inside the pass (nvn_clears.cpp). A masked one is a fullscreen draw with its own pipeline, viewport
// and scissor (nvn_mask_clear.cpp): the next draw sets everything again.
void pass_mark_written(uint32_t bits) { g_pass_written |= bits, g_bound = Bound{}; }

bool replay::pass_wrote(const GpuImage* img) {
    if (!g_rendering || !img) return false;
    uint32_t hit = g_pass.depth && g_pass_images[8] == img ? 1u << 8 : 0;
    for (uint32_t c = 0; c < g_pass.color_count; c++)
        if (g_pass.colors[c] && g_pass_images[c] == img) hit |= 1u << c;
    return (hit & g_pass_written) != 0;
}

uint64_t submit_start_ns() { return g_submit_ns; }

// Entry points of the draws and dispatches for draw_command (nvn_draw_state.cpp).
bool draw_call(VkCommandBuffer cb, const Targets& t, uint32_t mode, bool indexed, const Cmd& c) {
    return draw(cb, t, mode, indexed, c);
}
void dispatch_call(VkCommandBuffer cb, const Cmd& c) { dispatch(cb, c); }

uint64_t draw_take_dump_request() {
    uint64_t r = g_dump_request;
    g_dump_request = 0;
    return r;
}

}  // namespace nx::nvn
