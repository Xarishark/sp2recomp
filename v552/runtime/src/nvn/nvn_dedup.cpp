#include "cpu_replay_profile.h"
// Per-submit upload reuse (docs/nvn/DEBUG.md #30). A draw's buffers are copied from guest memory into the upload
// ring when it is replayed; the same camera block, scene constants and vertex buffers were copied again for every
// draw that bound them (~130 KB per draw, 50-70 MB per frame). Within one submit guest memory only changes through
// inline uniform updates (UpdateUniformBuffer, which invalidates what it overlaps) and compute results (ranges a
// dispatch writes are read from their written copy, nvn_written.cpp, and invalidated here): a copy made once can
// serve every later draw of the submit that binds the same bytes.
#include <algorithm> // PATCH-UPLOAD-INVALIDATION-RANGE
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>

#include "nvn_draw_state.h"
#include "upload_range_filter.h"

namespace nx::nvn::replay {

namespace {

struct Entry {
    uint64_t size = 0, padded = 0;
    Upload upload;
};
// By host address; several sizes of one address are rare, so the latest one is kept.
std::map<const uint8_t*, Entry> g_copies;
uint64_t g_saved = 0, g_copied = 0;
uint64_t g_largest_copy = 0; // PATCH-UPLOAD-INVALIDATION-RANGE: conservative until submit reset
uint64_t g_invalidate_calls = 0, g_invalidate_visits = 0;
UploadRangeFilter g_range_filter;
uint64_t g_invalidate_rejected=0,g_subrange_hits=0;
uint64_t g_alternate_hits=0,g_canonical_preserved=0;
// Read-only empty bindings may share an immutable zero upload during a submit.
// This borrows ring storage, just like ordinary copied data; every ring reset
// invalidates it through dedup_reset. Writable bindings still allocate privately.
Upload g_zero_upload{};
uint64_t g_zero_capacity=0;
uint64_t g_zero_requests=0,g_zero_reuses=0,g_zero_fill_bytes=0,g_zero_saved_bytes=0;


// In front of the map (a tree walk per bound buffer of every draw, and most are hits): a slot per address hash with a
// canonical snapshot plus the last incompatible padded variant at that address. The map retains the largest
// source payload: alternating smaller zero-padded bindings must not displace a reusable larger copy. Every
// variant reads a subset of the canonical source interval, so its exact invalidation clears both front entries.
struct Front {
    const uint8_t* p = nullptr;
    uint64_t generation = 0;
    Entry entry;
    Entry alternate;
};
Front g_front[1024];
uint64_t g_generation = 1;
Front& front_of(const uint8_t* p) { return g_front[(uintptr_t(p) >> 4 ^ uintptr_t(p) >> 14) & 1023]; }

}  // namespace

Upload dedup_upload(const uint8_t* p, uint64_t size, uint64_t padded, uint64_t align) {
    CpuReplayScope detail_scope(CpuReplayStage::UploadReuse);
    static const bool off = std::getenv("NX_NO_DEDUP") != nullptr;  // bisecting: a fresh copy every time
    if (!p || !size) {
        ++g_zero_requests;
        if (!off && padded && padded <= g_zero_capacity && align && g_zero_upload.offset % align == 0) {
            ++g_zero_reuses;g_zero_saved_bytes+=padded;
            return g_zero_upload;
        }
        Upload u = upload_alloc(padded, align);
        std::memset(u.ptr, 0, padded);
        g_zero_fill_bytes+=padded;
        // upload_alloc may have called dedup_reset while rotating the ring.
        // Publish only after allocation and initialization have completed.
        if (!off && padded) {g_zero_upload=u;g_zero_capacity=padded;}
        return u;
    }
    Front& f = front_of(p);
    const Entry* e = nullptr;
    auto compatible = [&](const Entry& candidate) {
        return candidate.size >= size && candidate.padded >= padded &&
            (padded == size || candidate.size == size) && candidate.upload.offset % align == 0;
    };
    auto lower=g_copies.end();bool searched=false;
    if (!off && f.generation == g_generation && f.p == p) {
        if (compatible(f.entry)) {g_saved+=padded;return f.entry.upload;}
        if (compatible(f.alternate)) {g_saved+=padded;++g_alternate_hits;return f.alternate.upload;}
        e = &f.entry;  // canonical source span; both cached variants were incompatible
    } else if(!off){
        lower=g_copies.lower_bound(p);searched=true;
        if(lower!=g_copies.end()&&lower->first==p){
            f = {p, g_generation, lower->second};
            e = &f.entry;
        }
    }
    // PATCH-UPLOAD-PREFIX-REUSE: a smaller draw can read an existing copied prefix.
    // Preserve zero padding: a larger source payload cannot stand in for bytes
    // that this request requires to be zero. No new assumptions about guest writes.
    if (e && compatible(*e)) {
        g_saved += padded;
        return e->upload;
    }
    if(!off){
        // Exact-address requests are handled above. The immediately preceding
        // snapshot may also contain this entire request. Never substitute
        // source data for required zeros or return an unaligned buffer offset.
        auto before=searched?lower:g_copies.lower_bound(p);
        if(before!=g_copies.begin()){
            --before;
            const uintptr_t base=reinterpret_cast<uintptr_t>(before->first),address=reinterpret_cast<uintptr_t>(p);
            const auto& containing=before->second;
            const uint64_t offset=address-base;
            if(offset && offset<=containing.size && size<=containing.size-offset &&
               offset<=containing.padded && padded<=containing.padded-offset &&
               (padded==size || size==containing.size-offset) &&
               offset<=UINT64_MAX-containing.upload.offset && (containing.upload.offset+offset)%align==0){
                ++g_subrange_hits;g_saved+=padded;
                // Do not add alias cache entries: retaining the original source
                // interval makes its existing exact invalidation sufficient.
                return {containing.upload.buffer,containing.upload.offset+offset,containing.upload.ptr+offset};
            }
        }
    }
    Upload u = upload_alloc(padded, align);
    std::memcpy(u.ptr, p, size);
    if (padded > size) std::memset(u.ptr + size, 0, padded - size);
    const Entry fresh{size,padded,u};
    // Allocation can reset the ring/cache, so look up the canonical entry only
    // after upload_alloc returns. Never retain a map iterator across that call.
    auto [at,inserted]=g_copies.try_emplace(p,fresh);
    Entry alternate{};
    if (!inserted) {
        const auto& previous=at->second;
        if (previous.size > size || (previous.size == size && previous.padded > padded)) {
            alternate=fresh;++g_canonical_preserved;
        } else at->second=fresh;
    }
    g_range_filter.add(reinterpret_cast<uintptr_t>(p),size);
    g_largest_copy = std::max(g_largest_copy, size); // PATCH-UPLOAD-INVALIDATION-RANGE
    f = {p, g_generation, at->second, alternate};
    g_copied += padded;
    return u;
}

void dedup_reset() { g_copies.clear(), g_generation++; g_largest_copy=0;g_range_filter.reset();g_zero_upload={};g_zero_capacity=0; } // PATCH-UPLOAD-INVALIDATION-RANGE

void dedup_invalidate(const uint8_t* p, uint64_t size) {
    // PATCH-UPLOAD-INVALIDATION-RANGE: an entry starting more than the largest
    // cached copy before p cannot overlap. The bound only grows during a submit.
    if(!p || !size || g_copies.empty())return;
    ++g_invalidate_calls;
    const uintptr_t begin=reinterpret_cast<uintptr_t>(p);
    if(!g_range_filter.may_overlap(begin,size)){++g_invalidate_rejected;return;}
    const uintptr_t first=begin>g_largest_copy ? begin-g_largest_copy : 0;
    const bool overflow=size>UINTPTR_MAX-begin;
    auto last=overflow ? g_copies.end() : g_copies.lower_bound(reinterpret_cast<const uint8_t*>(begin+size));
    auto it=g_copies.lower_bound(reinterpret_cast<const uint8_t*>(first));
    while(it!=last) {
        ++g_invalidate_visits;
        const uintptr_t address=reinterpret_cast<uintptr_t>(it->first);
        if(address<begin && it->second.size<=begin-address) {++it;continue;}
        if(Front& f=front_of(it->first);f.p==it->first)f.generation=0;
        it=g_copies.erase(it);
    }
}

// c[0], the NVN driver's constants, as far as shaders read them (docs/nvn/TRANSLATOR.md): buffer descriptors
// {u64 GPU address; u32 size} of what is bound, which compute shaders search to find the buffer an address falls in
// (they wrote garbage with a zero table), and the maximum point size.
std::array<uint8_t, 0x1000> driver_constants(ShaderStage stage, int st) {
    std::array<uint8_t, 0x1000> c0{};
    auto put = [&](uint32_t at, const Range& r) {
        if (at + 12 > c0.size()) return;
        std::memcpy(c0.data() + at, &r.address, 8);
        uint32_t size = uint32_t(std::min<uint64_t>(r.size, 0xFFFFFFFFu));
        std::memcpy(c0.data() + at + 8, &size, 4);
    };
    if (stage == ShaderStage::Compute) {
        for (int n = 0; n < 16; n++) put(0x210 + 0x10 * n, g_state.uniforms[st][n]);
        for (int n = 0; n < 16; n++) put(0x310 + 0x10 * n, g_state.storage[st][n]);
    } else {
        int hw = stage == ShaderStage::Fragment ? 4 : 0;  // Maxwell stage numbers: vertex 0, fragment 4
        for (int n = 0; n < 16; n++) put(0x110 + 0x100 * hw + 0x10 * n, g_state.storage[st][n]);
        float max_point = 64.0f;
        std::memcpy(c0.data() + 0x610, &max_point, 4);
    }
    return c0;
}

void dedup_log() {
    if (g_copied + g_saved)
        log("nvn: uploads copied %.1f MB, reused %.1f MB", double(g_copied) / 1e6, double(g_saved) / 1e6);
    if(g_invalidate_calls && std::getenv("NX_RENDER_STATS"))
        log("nvn: upload invalidation: %llu updates, %llu cached ranges examined", (unsigned long long)g_invalidate_calls, (unsigned long long)g_invalidate_visits);
    if(std::getenv("NX_RENDER_STATS"))log("nvn: upload range reuse: %llu contained requests, %llu disjoint invalidations skipped; filter %zu KiB fixed",
        (unsigned long long)g_subrange_hits,(unsigned long long)g_invalidate_rejected,sizeof g_range_filter/1024);
    g_subrange_hits=g_invalidate_rejected=0;
    g_invalidate_calls=g_invalidate_visits=0; // PATCH-UPLOAD-INVALIDATION-RANGE
    if (g_zero_requests && std::getenv("NX_RENDER_STATS"))
        log("nvn: read-only zero uploads: %llu requests, %llu shared, %.2f MiB filled, %.2f MiB avoided",
            (unsigned long long)g_zero_requests,(unsigned long long)g_zero_reuses,
            double(g_zero_fill_bytes)/(1<<20),double(g_zero_saved_bytes)/(1<<20));
    g_zero_requests=g_zero_reuses=g_zero_fill_bytes=g_zero_saved_bytes=0;
    if (std::getenv("NX_RENDER_STATS"))
        log("nvn: upload snapshot variants: %llu padded-front hits, %llu larger payloads preserved; extra fixed metadata %zu KiB",
            (unsigned long long)g_alternate_hits,(unsigned long long)g_canonical_preserved,
            sizeof(Entry)*1024/1024);
    g_alternate_hits=g_canonical_preserved=0;
    g_copied = g_saved = 0;
}

}  // namespace nx::nvn::replay
