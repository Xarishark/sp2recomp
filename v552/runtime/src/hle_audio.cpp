#include <nx/game.h>
#include "sp2_audio_renderer.h" // PATCH-SP2-NATIVE-AUDIO
// nn::audio AudioOut at the API level. FMOD (inside main) mixes s16 stereo 48 kHz into AudioOutBuffers and appends
// them; a player thread hands each one to the platform's audio device (XAudio2 / AAudio / SDL3) and gives it back to
// the game (released + system event signalled) when it has been played, so the device clock paces FMOD's mixer.
// Without a device the same pacing runs on a timer. Audio input reports no devices. SDK 16 games (Wonder) use the
// AudioRenderer instead, rendered in process; its final mix goes to the same device (see below).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <map>
#include <thread>
#include <vector>

#include "kernel.h"
#include "platform.h"

namespace nx {

namespace {

constexpr uint64_t kBytesPerSecond = 48000 * 2 * 2;
constexpr uint32_t kMaxInFlight = 4;  // buffers queued in the device (4 x ~21 ms)

// Our AudioOutBuffer layout (only our HLE reads it): {void* data; u64 capacity; u64 size}.
struct Out {
    std::mutex lock;
    std::condition_variable cv;
    std::deque<uint64_t> queued, released;
    std::shared_ptr<EventState> event = std::make_shared<EventState>();
    bool started = false;
};
Out g_out;

void release(void* ctx) {
    std::lock_guard lk(g_out.lock);
    g_out.released.push_back(reinterpret_cast<uint64_t>(ctx));
    g_out.event->signaled = true;
    notify_all();
    g_out.cv.notify_all();
}

// The platform device has one completion callback: AudioOut buffers are guest addresses, the renderer's blocks
// live in g_render (below) and go back to its free list.
void render_block_done(void* ctx);
bool render_owns(void* ctx);

void device_done(void* ctx) {
    if (render_owns(ctx))
        render_block_done(ctx);
    else
        release(ctx);
}

bool device_open() {
    static const bool ok = plat::audio_open(device_done);
    return ok;
}

void player() {
    plat::set_thread_name("audio player");
    bool device = device_open();
    log("audio: %s", device ? "device output (48 kHz stereo s16)" : "no audio device, timer pacing");
    using clock = std::chrono::steady_clock;
    auto next = clock::now();
    for (;;) {
        uint64_t buf = 0, size = 0;
        {
            std::unique_lock lk(g_out.lock);
            auto ready = [&] {
                return g_out.started && !g_out.queued.empty() && (!device || plat::audio_queued() < kMaxInFlight);
            };
            g_out.cv.wait_for(lk, std::chrono::milliseconds(5), ready);
            if (!ready()) continue;
            buf = g_out.queued.front();
            g_out.queued.pop_front();
            size = ld<uint64_t>(buf + 16);
        }
        if (device && plat::audio_submit(reinterpret_cast<const void*>(ld<uint64_t>(buf)), size,
                                         reinterpret_cast<void*>(buf)))
            continue;
        next = std::max(next, clock::now() - std::chrono::milliseconds(50));
        next += std::chrono::microseconds(size * 1000000 / kBytesPerSecond);
        std::this_thread::sleep_until(next);
        release(reinterpret_cast<void*>(buf));
    }
}

void InitializeAudioOutParameter(CPU& c) {  // {u32 sample_rate; u16 channels; u16 reserved}
    st<uint32_t>(c.x[0], 0);
    st<uint16_t>(c.x[0] + 4, 0);
    st<uint16_t>(c.x[0] + 6, 0);
}

void OpenDefaultAudioOut(CPU& c) {  // (AudioOut*, os::SystemEvent*, const AudioOutParameter&)
    uint64_t out = c.x[0], sysev = c.x[1];
    // Give the guest a system event backed by our kernel event: nn::os::AttachSystemEvent(type, read, managed,
    // write, managed, clear mode = manual).
    auto w = std::make_shared<KEvent>();
    auto r = std::make_shared<KEvent>();
    w->state = r->state = g_out.event;
    uint32_t hr = handle_add(r), hw = handle_add(w);
    uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
    uint64_t saved[8];
    for (int k = 0; k < 8; k++) saved[k] = c.x[k];
    c.x[0] = sysev;
    c.x[1] = hr;
    c.x[2] = 1;
    c.x[3] = hw;
    c.x[4] = 1;
    c.x[5] = 1;  // manual clear
    call(c, attach);
    for (int k = 0; k < 8; k++) c.x[k] = saved[k];
    st<uint64_t>(out, 0xA0D10);  // opaque
    static std::once_flag once;
    std::call_once(once, [] { std::thread(player).detach(); });
    c.x[0] = 0;
}

void StartAudioOut(CPU& c) {
    std::lock_guard lk(g_out.lock);
    g_out.started = true;
    g_out.cv.notify_all();
    c.x[0] = 0;
}

void StopAudioOut(CPU&) {
    std::lock_guard lk(g_out.lock);
    g_out.started = false;
}

void CloseAudioOut(CPU&) {}

void SetAudioOutBufferInfo(CPU& c) {  // (AudioOutBuffer*, void* data, size_t capacity, size_t size)
    st<uint64_t>(c.x[0], c.x[1]);
    st<uint64_t>(c.x[0] + 8, c.x[2]);
    st<uint64_t>(c.x[0] + 16, c.x[3]);
}

void GetAudioOutBufferDataPointer(CPU& c) { c.x[0] = ld<uint64_t>(c.x[0]); }

void AppendAudioOutBuffer(CPU& c) {  // (AudioOut*, AudioOutBuffer*)
    std::lock_guard lk(g_out.lock);
    g_out.queued.push_back(c.x[1]);
    g_out.cv.notify_all();
    c.x[0] = 1;  // bool: appended
}

void GetReleasedAudioOutBuffer(CPU& c) {
    std::lock_guard lk(g_out.lock);
    if (g_out.released.empty()) {
        c.x[0] = 0;
        return;
    }
    c.x[0] = g_out.released.front();
    g_out.released.pop_front();
    if (g_out.released.empty()) g_out.event->signaled = false;
}

void ListAudioIns(CPU& c) { c.x[0] = 0; }
void audio_in_fail(CPU& c) { c.x[0] = (1u << 9) | 153u; }  // audio: not found
void zero(CPU& c) { c.x[0] = 0; }

// SDK 16 (Super Mario Bros. Wonder): the AudioRenderer. The sdk carries the renderer's server side too and can
// reach it in process ("direct function call") instead of over IPC to audren:u: hand out that one.
// Both return nn::sf::SharedPointer<IAudioRendererManager> through x8.
// PATCH-AUDIO-MANAGER: build the REAL in-process audren manager instead of failing the call.
//
// The chain proved by disassembly:
//   CreateAudioRendererManager          (sdk+0x161754, 4-byte trampoline)
//     -> sdk+0x2bc97c -> "br x17" through GOT slot sdk+0x6b5048
//     -> that reloc {0x6b5048, R_AARCH64_JUMP_SLOT-ish, sym 11755} names
//        _ZN2nn5audio32CreateAudioRendererManagerByHipcEv  (sdk+0x164678).
// So the "in-process" manager IS this ByHipc function - there is no separate in-process variant, and stubbing
// it to fail (the old c.x[0] = 0xBA01) makes EVERY manager path fail. Downstream that leaves the manager's
// vtable slot +0x20 null, and OpenAudioRenderer's generated body dies on "blr x8" -> FATAL: call to 0.
//
// The sdk's own body (gen/sdk/code_030.cpp:2185) builds the object and returns it through x8, which is exactly
// what the caller expects. NX_AUDIO_NO_MANAGER=1 restores the failing stub.
void CreateAudioRendererManagerByHipc(CPU& c) {
    static const bool disabled = std::getenv("NX_AUDIO_NO_MANAGER") != nullptr;
    if (disabled) {
        log("audio: audren manager requested (NX_AUDIO_NO_MANAGER): failing the call");
        c.x[0] = 0xBA01;
        return;
    }
    static uint64_t real = find_symbol("_ZN2nn5audio32CreateAudioRendererManagerByHipcEv");
    if (!real) {
        log("audio: sdk has no CreateAudioRendererManagerByHipc: failing the call");
        c.x[0] = 0xBA01;
        return;
    }
    call(c, real);
    log("audio: audren manager created (real): rc %u, x8 %llx", uint32_t(c.x[0]),
        (unsigned long long)c.x[8]);
}

// The AudioRenderer, in process (DFC). On the console the ADSP renders one audio frame every 5 ms and signals the
// renderer's system event, which paces the game's sound thread. In process nothing does that on its own: the
// renderer object (AudioRendererManagerImpl::AudioRendererImpl) has ExecuteAudioRendererRendering, which generates
// the frame's commands and runs the sdk's own DSP command processor on the calling thread, and its render system
// (impl + 0x60) signals its own event, which has no kernel object in process. A guest thread of ours renders every
// 5 ms and signals the game's event itself, then sends the frame's final mix to the host device.
constexpr uint64_t kRendererVtable = 0xd04910;     // sdk: vtable of the sf object wrapping AudioRendererImpl
// REMOVED: kExecuteRendering = 0x20cac8 was believed to be AudioRendererImpl::ExecuteAudioRendererRendering,
// but sdk+0x20cac8 is inside _ZNSt3__19__num_putIwE21__widen_and_group_intE (a libc locale function), and the
// loader now refuses the call as "into the middle of a function" (sound18). The render thread drives the public
// nn::audio::RequestUpdateAudioRenderer by symbol instead (PATCH-AUDIO-RENDER-BY-API).

// The in-process render system hands the client a readable handle of 0 for the renderer's event (there is no
// kernel event behind it), so the SystemEvent the game waits on is ours: an InterProcessEventType keeps its
// readable handle at +0x14 and its writable one at +0x18 (nn::os::detail::WaitInterProcessEvent, sdk+1305a0).
std::shared_ptr<EventState> g_audio_frame = std::make_shared<EventState>();

std::mutex g_renderers_lock;
std::vector<uint64_t> g_renderers;  // AudioRendererImpl*

// PATCH-AUDIO-SDKBASE: the SDK module's base, addressed BY NAME.
//
// The old body located the module by the symbol "nvnBootstrapLoader" and took whatever module that symbol lives in.
// Measured from a run's own log ("loaded <name> at <base>"), the modules are
//   main 0x7100000000, sdk 0x7140000000, subsdk0 0x7180000000, subsdk1 0x71c0000000, ...
// and nvnBootstrapLoader resolves into subsdk0, so sdk_base() returned 0x7180000000. Every arithmetic use was then
// 1 GiB wrong: the 5 ms render thread computed sdk_base() + 0x20cac8 = 0x718020cac8 (subsdk0 + that offset) instead
// of the real AudioRendererImpl::ExecuteAudioRendererRendering at 0x714020cac8, and the run died with
//   FATAL: call to 718020cac8, lr sdk+82ecc (nn::os::detail::ThreadManager::CreateThread+228)
// Find the module whose NAME is "sdk" instead, and say so loudly if it is not there.
uint64_t sdk_base() {
    static uint64_t base = [] {
        if (const LoadedModule* m = module_named("sdk")) return m->base;
        // Fallback: the old heuristic. It is known-wrong on this build (it finds subsdk0), so a run that takes it
        // must not be mistaken for a working one.
        const LoadedModule* m = module_at(find_symbol("nvnBootstrapLoader"));
        const uint64_t wrong = m ? m->base : 0;
        log("audio: WARNING module 'sdk' not found by name; sdk_base() fell back to %llx (seen: subsdk0, WRONG)",
            (unsigned long long)wrong);
        return wrong;
    }();
    return base;
}

// The AudioRendererImpl behind an AudioRendererHandle: an sf object whose vtable pointer is that one, within two
// pointer hops of the handle.
uint64_t find_renderer(uint64_t handle) {
    uint64_t vptr = sdk_base() + kRendererVtable + 0x10;
    auto valid = [](uint64_t p) { return p >= kModuleBase && p < kKernelBase + kKernelSize && (p & 7) == 0; };
    for (uint64_t a = 0; a < 0x40; a += 8) {
        uint64_t p = ld<uint64_t>(handle + a);
        if (!valid(p)) continue;
        if (ld<uint64_t>(p) == vptr) return p + 0x10;
        for (uint64_t b = 0; b < 0x40; b += 8) {
            uint64_t q = ld<uint64_t>(p + b);
            if (valid(q) && ld<uint64_t>(q) == vptr) return q + 0x10;
        }
    }
    return 0;
}

// ---- the renderer's final mix to the host device ----
// The command list ends with a DeviceSink command (id 19) naming the final mix's buffers, but the sdk's DSP command
// processor skips it: on the console the ADSP's sink stage hands those buffers to the output device. So
// CommandListProcessor::Process is wrapped: after the real one has run the list, the sink's input mix buffers (s32
// samples in the PCM16 range, one buffer per channel) are summed into g_render.mix; the render thread converts each
// 5 ms frame to s16 stereo and queues it on the device. Command header: {u32 magic 0xcafebabe; u8 enabled; s8 id;
// s16 size; u32 estimated time}. DeviceSink (CommandBuffer::Generate<DeviceSink>, sdk+211e10): +0x128 the mix
// buffers (or the upsampler's), +0x130 input count, +0x134 s16 buffer index per input.
constexpr uint8_t kCmdDownMix6chTo2ch = 17, kCmdDeviceSink = 19;
constexpr int kFrame = 240;          // samples per 5 ms at 48 kHz
constexpr int kBlocks = 64;          // 320 ms of output blocks
constexpr uint32_t kMaxQueued = 12;  // 60 ms in the device queue: past that, frames are dropped
constexpr size_t kPrime = 4;         // after an underrun, 20 ms are gathered before playing again

struct RenderOut {
    std::mutex lock;
    int32_t mix[kFrame * 2] = {};
    bool mixed = false;
    int16_t blocks[kBlocks][kFrame * 2];
    std::vector<int> free, held;
    bool priming = true;
    // statistics since the last log, and the optional dump (NX_AUDIO_DUMP=file.wav: 10 s from the first sound)
    uint64_t frames = 0, dropped = 0, underruns = 0, silent = 0;
    double sum_sq = 0;
    int peak = 0;
    std::vector<int16_t> dump;
    RenderOut() {
        for (int k = kBlocks - 1; k >= 0; k--) free.push_back(k);
    }
};
RenderOut g_render;

bool render_owns(void* ctx) {
    auto p = static_cast<const uint8_t*>(ctx), b = reinterpret_cast<const uint8_t*>(g_render.blocks);
    return p >= b && p < b + sizeof g_render.blocks;
}

void render_block_done(void* ctx) {
    std::lock_guard lk(g_render.lock);
    g_render.free.push_back(int((static_cast<int16_t*>(ctx) - g_render.blocks[0]) / (kFrame * 2)));
}

void capture_device_sink(uint64_t proc) {  // proc: nn::audio::dsp::CommandListProcessor after Process
    uint64_t cmd = ld<uint64_t>(proc) + 0x20;  // the list header, then the commands (+8 is the cursor: at the end)
    uint32_t count = ld<uint32_t>(proc + 0x1c), samples = ld<uint32_t>(proc + 0x20), rate = ld<uint32_t>(proc + 0x28);
    uint32_t frames = rate == 48000 ? samples : kFrame;  // other rates: the upsampler's 48 kHz buffers
    bool downmixed = false;
    for (uint32_t i = 0; i < count && ld<uint32_t>(cmd) == 0xcafebabe; i++, cmd += ld<int16_t>(cmd + 6)) {
        if (!ld<uint8_t>(cmd + 4)) continue;
        uint8_t id = ld<uint8_t>(cmd + 5);
        if (id == kCmdDownMix6chTo2ch) downmixed = true;
        if (id != kCmdDeviceSink) continue;
        uint64_t buffers = ld<uint64_t>(cmd + 0x128);
        uint32_t inputs = ld<uint32_t>(cmd + 0x130);
        static bool once = false;
        if (!once) {
            once = true;
            log("audio: device sink '%s', %u inputs%s, %u samples at %u Hz", reinterpret_cast<const char*>(cmd + 0x20),
                inputs, downmixed ? " (downmixed to stereo)" : "", samples, rate);
        }
        if (!buffers || !inputs || frames != kFrame) continue;
        auto ch = [&](uint32_t k) {
            return reinterpret_cast<const int32_t*>(buffers + uint64_t(ld<int16_t>(cmd + 0x134 + 2 * k)) * frames * 4);
        };
        const int32_t* l = ch(0);
        const int32_t* r = inputs > 1 ? ch(1) : l;
        // Six channels without the sdk's own downmix (FL FR FC LFE RL RR): fold them to stereo here.
        const int32_t *c = nullptr, *rl = nullptr, *rr = nullptr;
        if (inputs >= 6 && !downmixed) c = ch(2), rl = ch(4), rr = ch(5);
        std::lock_guard lk(g_render.lock);
        for (int s = 0; s < kFrame; s++) {
            int64_t a = l[s], b = r[s];
            if (c) {
                a += (int64_t(c[s]) + rl[s]) * 707 / 1000;
                b += (int64_t(c[s]) + rr[s]) * 707 / 1000;
            }
            g_render.mix[2 * s] += int32_t(std::clamp<int64_t>(a, INT32_MIN, INT32_MAX));
            g_render.mix[2 * s + 1] += int32_t(std::clamp<int64_t>(b, INT32_MIN, INT32_MAX));
        }
        g_render.mixed = true;
    }
}

// AudioRenderSystem::Update (the game's RequestUpdate) takes the render system's mutex, but GenerateCommand runs
// without it: on the console both run on the audio system's side, one after the other. Here the game's sound thread
// updates while our render thread generates, and an effect being updated mid-generation crashed
// (EffectContext::UpdateStateByDspShared on a null effect). Both are serialized by this lock.
std::mutex g_render_system;

// One update per rendered frame, as on the console: an update copies the game's parameters and a new effect's
// "initialize" status rides on exactly one of them. Our render thread signals the game's audio event every 5 ms
// whether or not it rendered since the last update, so a sound thread that fell behind updated twice in a row, the
// second update overwrote the status, and the next render applied a LightLimiter whose state was never initialized
// (null pointers in ApplyLightLimiterEffect, an intermittent crash at startup; docs/nvn/DEBUG.md #28). An update
// now waits (at most 1 s, outside the lock) until a render ran since the previous one.
// PATCH-AUDIO-RENDER-BY-API: the render thread and the RequestUpdateAudioRenderer HLE share one symbol lookup, and
// the thread reuses the config pointer the game passed (it is the struct the game's own Acquire*/Add* calls fill in).
std::atomic<uint64_t> g_last_config{0};
uint64_t request_update_fn() {
    static const uint64_t fn = find_symbol(
        "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE");
    return fn;
}

std::mutex g_pace_lock;
std::condition_variable g_pace_cv;
uint64_t g_renders = 0, g_renders_at_update = ~0ull;

void AudioRenderSystemUpdate(CPU& c) {
    static uint64_t real = find_symbol("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm");
    {
        std::unique_lock pk(g_pace_lock);
        static uint64_t waited = 0;
        if (g_renders == g_renders_at_update && waited++ < 5) log("audio: update waits for a render");
        // 1 s, not 50 ms: at boot, with every thread loading, a render took longer and the second update went through
        // (the limiter crash again, once in ~25 Windows runs). The render thread runs every 5 ms: 1 s only bounds a stall.
        if (!g_pace_cv.wait_for(pk, std::chrono::seconds(1), [] { return g_renders != g_renders_at_update; }))
            log("audio: no render for 1 s since the last update: updating anyway");
    }
    std::lock_guard lk(g_render_system);
    call(c, real);
    // Counted after the update, under the render lock (renders count themselves under it too): a render that began
    // before this update and ended after it no longer passes for one that used it (the limiter crash, DEBUG-2 #74).
    std::lock_guard pk(g_pace_lock);
    g_renders_at_update = g_renders;
}

void CommandListProcessorProcess(CPU& c) {
    static uint64_t real = find_symbol("_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv");
    uint64_t proc = c.x[0];
    call(c, real);
    capture_device_sink(proc);
}

void write_wav(const char* path, const std::vector<int16_t>& pcm) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
    uint32_t bytes = uint32_t(pcm.size() * 2);
    std::fwrite("RIFF", 1, 4, f), u32(36 + bytes), std::fwrite("WAVEfmt ", 1, 8, f);
    u32(16), u16(1), u16(2), u32(48000), u32(48000 * 4), u16(4), u16(16);
    std::fwrite("data", 1, 4, f), u32(bytes), std::fwrite(pcm.data(), 2, pcm.size(), f);
    std::fclose(f);
    log("audio: wrote %s (%zu frames)", path, pcm.size() / 2);
}

// Called by the render thread after each 5 ms frame.
void render_submit() {
    static const bool device = device_open();
    static const char* dump_path = std::getenv("NX_AUDIO_DUMP");
    std::lock_guard lk(g_render.lock);
    RenderOut& o = g_render;
    if (!o.mixed) return;
    o.mixed = false;
    int16_t pcm[kFrame * 2];
    bool any = false;
    for (int s = 0; s < kFrame * 2; s++) {
        int v = std::clamp(o.mix[s], -32768, 32767);
        pcm[s] = int16_t(v);
        o.mix[s] = 0;
        o.peak = std::max(o.peak, std::abs(v));
        o.sum_sq += double(v) * v;
        any |= v != 0;
    }
    o.silent += !any;
    if (dump_path && o.dump.size() < 48000 * 2 * 10 && (any || !o.dump.empty())) {
        o.dump.insert(o.dump.end(), pcm, pcm + kFrame * 2);
        if (o.dump.size() >= 48000 * 2 * 10) write_wav(dump_path, o.dump);
    }
    if (++o.frames % 2000 == 0) {
        log("audio: mix out: peak %d, rms %.0f, %llu of 2000 frames silent, %llu dropped, %llu underruns, queue %u",
            o.peak, std::sqrt(o.sum_sq / (2000.0 * kFrame * 2)), (unsigned long long)o.silent,
            (unsigned long long)o.dropped, (unsigned long long)o.underruns, device ? plat::audio_queued() : 0);
        o.peak = 0, o.sum_sq = 0, o.silent = o.dropped = o.underruns = 0;
    }
    if (!device) return;
    uint32_t queued = plat::audio_queued();
    if (queued + o.held.size() >= kMaxQueued || o.free.empty()) {  // the device fell behind: keep latency bounded
        o.dropped++;
        return;
    }
    if (queued == 0 && !o.priming) o.priming = true, o.underruns++;
    int k = o.free.back();
    o.free.pop_back();
    std::memcpy(o.blocks[k], pcm, sizeof pcm);
    o.held.push_back(k);
    if (o.priming && o.held.size() < kPrime) return;
    o.priming = false;
    for (int h : o.held) if (!plat::audio_submit(o.blocks[h], sizeof pcm, o.blocks[h])) o.free.push_back(h); // PATCH-SP2-AUDIO-OUTPUT
    o.held.clear();
}

void audio_render_thread(CPU& c) {
    log("audio: render thread running");
    uint64_t next = plat::monotonic_ns();
    for (;;) {
        next += 5'000'000;
        int64_t wait = int64_t(next - plat::monotonic_ns());
        if (wait > 0) plat::sleep_ns(wait);
        std::vector<uint64_t> list;
        {
            std::lock_guard lk(g_renderers_lock);
            list = g_renderers;
        }
        static uint64_t frames = 0, busy_ns = 0, last_rc = 0;
        uint64_t t0 = plat::monotonic_ns();
        // PATCH-AUDIO-RENDER-BY-API: drive the renderer through the PUBLIC entry point, by symbol name, with the
        // SAME config pointer the game itself passes - never a hardcoded offset.
        //
        // kExecuteRendering was 0x20cac8 and was believed to be AudioRendererImpl::ExecuteAudioRendererRendering.
        // MEASURED (sound18): with sdk_base() finally correct, the call landed at sdk+20cac8 and the loader refused
        // it - "FATAL: call into the middle of a function: sdk+20cac8 (_ZNSt3__19__num_putIwE21__widen_and_group_intE
        // ...+6c)". That offset is inside an unrelated libc locale function; there is no renderer entry there at all.
        // (Before the sdk_base fix the same offset sent the call into subsdk0+20cac8 instead, which is why the two
        // failures looked different while having one cause.)
        // RequestUpdateAudioRenderer is the documented per-frame call and the game invokes it itself
        // (RequestUpdateAudioRenderer HLE below forwards it); it needs (handle, const AudioRendererConfig*), where
        // the config is the struct the game's own Acquire*/Add* calls filled in. Its pointer is captured there.
        static const bool logged_fn = [] {
            log("audio: render thread drives %s",
                g_last_config ? "nn::audio::RequestUpdateAudioRenderer with the game's config"
                              : "NOTHING yet (no AudioRendererConfig captured)");
            return true;
        }();
        (void)logged_fn;
        // MEASURED (sound19): calling the renderer from THIS thread is wrong by default. Splatoon 2 uses atk, whose
        // SoundSystem drives the render through nn::audio::server::AudioRenderSystem::Update - which this port
        // already HLE-forwards (AudioRenderSystemUpdate below) - so the game renders on its own thread. A second
        // driver on this thread races that one during bring-up and the SDK aborts deliberately:
        //   FATAL: svcBreak(0,0,0)  #12 atk::detail::driver::HardwareManager::DetachMemoryPool
        //   #13 HardwareManager::Initialize ... #16 aal::SDKFoundation::initialize
        // So this thread only PACES the game (it signals the frame event; AudioRenderSystemUpdate waits on g_renders
        // through it). NX_AUDIO_THREAD_RENDER=1 restores the second driver for experiments.
        static const bool thread_render = std::getenv("NX_AUDIO_THREAD_RENDER") != nullptr;
        if (!thread_render) {
            // Pacing only: count this tick so AudioRenderSystemUpdate's wait is satisfied. Everything else in the
            // loop still runs (render_submit pushes what the game's own thread rendered to the device).
            std::lock_guard pk(g_pace_lock);
            g_renders++;
            g_pace_cv.notify_all();
        }
        for (uint64_t impl : list) {
            if (!thread_render) break;  // the game's own AudioRenderSystem::Update is the driver
            const uint64_t config = g_last_config.load();
            if (!config) break;  // the game has not issued a RequestUpdateAudioRenderer yet: it will
            uint64_t saved[31];
            std::memcpy(saved, c.x, sizeof saved);
            c.x[0] = impl;      // AudioRendererHandle
            c.x[1] = config;    // const AudioRendererConfig*, from the game's own call
            {
                std::lock_guard lk(g_render_system);
                call(c, request_update_fn());
            }
            last_rc = c.x[0];
            std::memcpy(c.x, saved, sizeof saved);
            std::lock_guard pk(g_pace_lock);  // counted under the render lock (AudioRenderSystemUpdate)
            g_renders++;
            g_pace_cv.notify_all();
        }
        busy_ns += plat::monotonic_ns() - t0;
        render_submit();
        if (++frames % 2000 == 0)
            log("audio: %llu frames rendered, %.1f us each, last result %llx", (unsigned long long)frames,
                double(busy_ns) / 1000.0 / 2000.0, (unsigned long long)last_rc), busy_ns = 0;
        g_audio_frame->signaled = true;
        notify_all();
    }
}

void start_render_thread(CPU& c) {
    uint64_t create = find_symbol("_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi");
    uint64_t start = find_symbol("_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE");
    if (!create || !start) {
        log("audio: nn::os::CreateThread/StartThread not found, no render thread");
        return;
    }
    uint64_t thread = kernel_alloc(0x1000), stack = kernel_alloc(0x40000);
    uint64_t saved[31];
    std::memcpy(saved, c.x, sizeof saved);
    c.x[0] = thread, c.x[1] = hle_address("__audio_render_thread"), c.x[2] = 0, c.x[3] = stack, c.x[4] = 0x40000;
    c.x[5] = 16;  // high priority, like the audio system's own threads
    call(c, create);
    uint64_t rc = c.x[0];
    c.x[0] = thread;
    if (rc == 0) call(c, start);
    std::memcpy(c.x, saved, sizeof saved);
    if (rc) log("audio: CreateThread failed (%llx)", (unsigned long long)rc);
}

// OpenAudioRenderer(AudioRendererHandle*, os::SystemEvent*, const AudioRendererParameter&, void* work, size_t)
//
// Splatoon 2's SDK renders audio on the audren:u side only (there is no in-process AudioRenderSystem and no DFC
// manager to build one), so the port serves the renderer here: a dummy handle for the handle-based calls (all
// stubbed) and, like the DSP would, our 5 ms thread signals the game's frame event. The voice/config calls are pure
// client-side code and still fill the game's AudioRendererConfig; RequestUpdateAudioRenderer is dropped, so the game
// runs silently but at the right pace.
// PATCH-AUDIO-REALRENDERER: run the SDK's OWN renderer instead of a dummy handle.
//
// The stub below handed the game the literal handle 0x41554452 ("AUDR") and never registered anything in
// g_renderers, so the 5 ms thread looped over an empty vector and called NOTHING: the log's "0.1 us each" was
// the cost of an empty loop, CommandListProcessor::Process was never driven, capture_device_sink never saw a
// DeviceSink, RenderOut.mix stayed zero, and only silence reached the device (measured: 60,000 frames, no
// "device sink" line, no NX_AUDIO_DUMP wav).
//
// This SDK build DOES carry the real renderer: OpenAudioRenderer at sdk+0x1619bc (the SystemEvent overload
// Splatoon 2 links), RequestUpdateAudioRenderer at sdk+0x161c6c (body generated at gen/sdk/code_029.cpp:13594),
// Start/Stop/Close at 0x161aa0/0x161ac0/0x161a58. Calling the real open gives the game a genuine
// AudioRendererImpl*, which is also what find_renderer() needs - with the "AUDR" literal it could never match
// the sf vtable, so g_renderers could not have been filled either way.
// MEASURED: this path alone CRASHES AT BOOT. The game calls the OTHER overload
// (OpenAudioRenderer(handle*, const Param&, void*, size_t), sdk+0x1617e4), whose generated body does
// "blr x8" through [manager_vtable + 0x20] - and that slot is null because CreateAudioRendererManagerByHipc
// deliberately fails (no audren:u). Result: "FATAL: call to 0, lr sdk+1618c8". So the real renderer needs a
// working in-process IAudioRendererManager first; forwarding a config to a renderer that cannot be
// constructed is not enough. Until that manager exists this stays OPT-IN: NX_AUDIO_REAL_RENDERER=1 enables it.
// The default is the dummy-handle stub, which boots and runs (silently) as before.
#include "sp2_audio_bridge.h" // PATCH-SP2-NATIVE-AUDIO

void OpenAudioRenderer(CPU& c) {
    if(sp2_audio_enabled()){sp2_audio_open(c);return;} // PATCH-SP2-NATIVE-AUDIO
    uint64_t handle = c.x[0], sysev = c.x[1];
    // MEASURED (sound8): even with the audren:u service served (svc_audren.cpp), the sdk's audren manager client
    // fails with rc 0x407236F0 BEFORE issuing any IPC command - its own sf client plumbing runs through PLT slots
    // (sdk_002C9D8C -> GOT 0x6bb_a50, sdk_002C732C -> GOT 0x6ba_520) that this build does not supply. So the real
    // path still crashes at boot on "blr x8" through the null manager vtable. Keep it OPT-IN until that client
    // plumbing is solved; the default is the dummy-handle stub, which boots and runs (silently) as before.
    // NX_AUDIO_REAL_RENDERER=1 enables the real path; NX_AUDIO_STUB_RENDERER=1 forces the stub.
    static const bool stub = std::getenv("NX_AUDIO_REAL_RENDERER") == nullptr;
    if (!stub) {
        static uint64_t real_open = find_symbol(
            "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm");
        if (real_open) {
            uint64_t saved[31];
            std::memcpy(saved, c.x, sizeof saved);
            call(c, real_open);  // (handle*, SystemEvent*, const AudioRendererParameter&, void* work, size_t)
            uint32_t rc = uint32_t(c.x[0]);
            // PATCH-AUDIO-IMPL-DIRECT: the real path writes a live AudioRendererImpl* into the handle
            // (measured: handle* = 0x71407237f0 with a vtable at 0x71406a0e78). find_renderer() probes for the
            // sf-object vtable at kRendererVtable+0x10 and does not match what this overload produces, so prefer
            // the pointer the sdk actually stored and only fall back to the vtable probe.
            uint64_t stored = ld<uint64_t>(handle);
            uint64_t impl = 0;
            // MEASURED: with the audren:u service served, the real open returns rc 0 and writes a live object
            // pointer into the handle (handle* = 0x71407237f0, its first word a vtable at 0x71406a0e78, inside the
            // sdk module). Earlier attempts to validate that pointer by address bounds were wrong twice over:
            // the module slots are 16 GiB apart (main 0x7100_0000_00, sdk 0x7140_0000_00) while kModuleBase's
            // reserved span is only 0x2000_0000, and sdk_base() + 0x2000_0000 does not cover the sdk either.
            // rc == 0 is the sdk telling us it succeeded, and a non-null handle word is the object it built, so
            // trust exactly that and keep find_renderer() only as a fallback for the sf-object form.
            if (!rc && stored && ld<uint64_t>(stored)) impl = stored;
            if (!impl) impl = find_renderer(stored);
            std::memcpy(c.x, saved, sizeof saved);
            if (!rc && impl) {
                {
                    std::lock_guard lk(g_renderers_lock);
                    bool known = false;
                    for (uint64_t k : g_renderers) known |= k == impl;
                    if (!known) g_renderers.push_back(impl);
                }
                log("audio: renderer opened (real): handle %llx impl %llx, %zu renderer(s) registered",
                    (unsigned long long)ld<uint64_t>(handle), (unsigned long long)impl, g_renderers.size());
                start_render_thread(c);
                c.x[0] = 0;
                return;
            }
            // Diagnose why the impl could not be resolved: dump the handle's first words so the next run shows
            // whether the sdk wrote a pointer (and find_renderer's vtable probe missed it) or wrote nothing.
            log("audio: real OpenAudioRenderer: rc %u impl %llx handle* %llx words %llx %llx %llx %llx",
                rc, (unsigned long long)impl, (unsigned long long)ld<uint64_t>(handle),
                (unsigned long long)(handle ? ld<uint64_t>(ld<uint64_t>(handle)) : 0),
                (unsigned long long)(handle && ld<uint64_t>(handle) ? ld<uint64_t>(ld<uint64_t>(handle) + 8) : 0),
                (unsigned long long)(handle && ld<uint64_t>(handle) ? ld<uint64_t>(ld<uint64_t>(handle) + 16) : 0),
                (unsigned long long)(handle && ld<uint64_t>(handle) ? ld<uint64_t>(ld<uint64_t>(handle) + 24) : 0));
            log("audio: real OpenAudioRenderer failed (rc %u, impl %llx): falling back to the stub",
                rc, (unsigned long long)impl);
        } else {
            log("audio: sdk has no OpenAudioRenderer, falling back to the stub");
        }
    }
    st<uint64_t>(handle, 0x41554452ull);  // "AUDR": opaque to the game, never dereferenced
    if (sysev) {
        // The SDK's own OpenAudioRenderer initializes the event the caller hands it (nn::os::AttachSystemEvent with
        // the renderer's handles); do the same, backed by the frame event our 5 ms thread signals.
        auto r = std::make_shared<KEvent>(), w = std::make_shared<KEvent>();
        r->state = w->state = g_audio_frame;
        uint32_t hr = handle_add(r), hw = handle_add(w);
        uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
        uint64_t saved[8];
        for (int k = 0; k < 8; k++) saved[k] = c.x[k];
        c.x[0] = sysev;
        c.x[1] = hr;
        c.x[2] = 1;
        c.x[3] = hw;
        c.x[4] = 1;
        c.x[5] = 1;  // auto clear: the DSP's frame signal
        call(c, attach);
        for (int k = 0; k < 8; k++) c.x[k] = saved[k];
    }
    log("audio: renderer opened (stub): handle %llx, frame event %llx, work %llx size %llu",
        (unsigned long long)ld<uint64_t>(handle), (unsigned long long)sysev, (unsigned long long)c.x[3],
        (unsigned long long)c.x[4]);
    start_render_thread(c);
    c.x[0] = 0;
}

void renderer_ok(CPU& c) { c.x[0] = 0; }

// PATCH-AUDIO-REALRENDERER: forward the calls that actually drive the renderer to the SDK's own code. Kept
// separate from renderer_ok so a missing symbol degrades to the old silent behaviour instead of breaking boot.
void renderer_forward(CPU& c, const char* name) {
    static std::map<std::string, uint64_t> cache;
    auto it = cache.find(name);
    uint64_t fn = 0;
    if (it == cache.end()) {
        fn = find_symbol(name);
        cache[name] = fn;
        log("audio: %s -> %s", name, fn ? "sdk" : "STUB (symbol missing)");
    } else {
        fn = it->second;
    }
    if (!fn) {
        c.x[0] = 0;
        return;
    }
    call(c, fn);
}

// MEASURED: forwarding this to the sdk while the handle is the "AUDR" stub crashes
// ("data address 41554452": the real function dereferences the handle). So it is only forwarded when a real
// impl was registered; otherwise it stays the no-op that keeps the game paced but silent.
void RequestUpdateAudioRenderer(CPU& c) {
    if(sp2_audio_handle(c.x[0])){std::lock_guard lk(g_sp2_audio_update);call(c,request_update_fn());return;} // PATCH-SP2-NATIVE-AUDIO
    // PATCH-AUDIO-RENDER-BY-API: remember the config the game passes. The 5 ms render thread calls the same entry
    // point with THIS pointer, so the renderer runs on the struct the game's own Acquire*/Add* calls filled in
    // (device sinks, voice slots, mix buffers) instead of on a null or reconstructed one.
    if (c.x[1]) g_last_config.store(c.x[1]);
    {
        std::lock_guard lk(g_renderers_lock);
        if (g_renderers.empty()) { c.x[0] = 0; return; }
    }
    renderer_forward(c, "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE");
}
void StartAudioRenderer(CPU& c) {
    if(sp2_audio_handle(c.x[0])){sp2_audio_start(c);return;} // PATCH-SP2-NATIVE-AUDIO
    { std::lock_guard lk(g_renderers_lock); if (g_renderers.empty()) { c.x[0] = 0; return; } }
    renderer_forward(c, "_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE");
}
void StopAudioRenderer(CPU& c) {
    if(sp2_audio_handle(c.x[0])){sp2_audio_stop(c);return;} // PATCH-SP2-NATIVE-AUDIO
    { std::lock_guard lk(g_renderers_lock); if (g_renderers.empty()) { c.x[0] = 0; return; } }
    renderer_forward(c, "_ZN2nn5audio17StopAudioRendererENS0_19AudioRendererHandleE");
}
void CloseAudioRenderer(CPU& c) {
    if(sp2_audio_handle(c.x[0])){sp2_audio_close(c);return;} // PATCH-SP2-NATIVE-AUDIO
    { std::lock_guard lk(g_renderers_lock); if (g_renderers.empty()) { c.x[0] = 0; return; } }
    renderer_forward(c, "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE");
}

// With no audren server nothing ever applies RequestAttachMemoryPool, and the game's atk HardwareManager polls
// GetMemoryPoolState until it reads Attached (it waits forever otherwise, before RootTask finishes preparing).
void pool_attached(CPU& c) { c.x[0] = 1; }  // MemoryPoolState::Attached / bool true

// nn::audio::GetAudioRendererWorkBufferSize(const AudioRendererParameter&) -> size_t
//
// This number is NOT advisory, which is what this stub used to assume. Read from the guest's own
// HardwareManager::Initialize (main+0xe209ac), the block main+0xe20a90..main+0xe20b0c:
//
//     x20 = GetAudioRendererWorkBufferSize(&param)                  // main+0xe20a58  bl 0x1413608 (GOT 0x2f9b0b8)
//     OpenAudioRenderer(h*, event*, &param, workBuffer, x20)        // main+0xe20a80  bl 0x14136c8  (x4 = x20)
//     x21 = workBuffer + x20                                        // main+0xe20aac  add x21, x24, x20
//     cfgSize = GetAudioRendererConfigWorkBufferSize(&param)        // main+0xe20aac  bl 0x1413618 -> x8
//     InitializeAudioRendererConfig(cfg, &param, x21, cfgSize)      // main+0xe20ad4  bl 0x14136d8
//     /* later: the memory pool is placed AFTER both areas */
//     poolBase = round_up(workBuffer + x20 + cfgSize, 0x1000)       // add x8,x21,cfgSize ; add #0xfff ; and #~0xfff
//     AcquireMemoryPool(cfg, &pool, poolBase, round_up(cbsSize))    // main+0xe20e10  bl 0x1413638
//
// So ONE value - this return value - fixes the renderer work area's size AND, because everything after it is
// addressed relative to workBuffer + that size, the base of both the renderer config and the memory pool. Only
// the config's own size is a separate number, and that one already comes from the sdk (main imports
// GetAudioRendererConfigWorkBufferSize and the sdk defines it, so it is linked, not shadowed by any HLE here).
//
// Handing back a fabricated constant therefore desynchronises three things at once: the size the renderer is told
// it owns, the address the config is built at, and the address/size of the memory pool. With the old 0x400000 the
// caller allocates exactly 0x400000 of work buffer and Initialize then asks for the pool at
// round_up(0x400000 + cfgSize), i.e. PAST THE END of the buffer it owns. The sdk's per-frame size validation
// compares what the memory-pool manager reports against what the config recorded and rejects the frame. That is
// what the bring-up dies on:
//
//   the sdk's nn::audio::RequestUpdateAudioRenderer (sdk+0x161c6c) returns Result 0x5299 - module 0x99
//   (nn::audio), description (0x5299 >> 9) & 0x1fff == 41 - and atk::detail::driver::HardwareManager::
//   RequestUpdateAudioRenderer (main+0xe207b4) treats exactly that result as fatal:
//
//     (the guest's own decompiled body, main_00E207B4, in gen/main/code_305.cpp)
//       cbz  w19, #0xe20814              ; result 0 -> success
//       and  w8,  w19, #0x1ff            ; module field
//       cmp  w8,  #0x99                  ; 153 = nn::audio; anything else is returned, not fatal
//       b.ne #0xe20828                   ; -> return w19 to the caller
//       and  w8,  w19, #0x3ffe00         ; description field
//       cmp  w8,  #0x5400                ; 42 -> "tolerated": x19 = 0 and it returns success
//       b.ne #0xe2081c
//       cmp  w8,  #0x5200                ; 41 -> the fatal one, falls into the abort block at 0xe20844
//       b.eq #0xe20844                   ;    -> diag::AbortImpl -> AbortEv -> svcBreak(0,0,0)
//   i.e. 0x5299 aborts, 0x5499 is tolerated, anything else is returned to the caller. main+0xe20858 is
//   "bl AbortImpl", whose return address 0xe2085c is *exactly* the entry point of DetachMemoryPool (which follows
//   RequestUpdateAudioRenderer, 0xe207b4 + 0xa8 = 0xe2085c), so a backtrace names that frame
//   "HardwareManager::DetachMemoryPool" even though the abort came from RequestUpdateAudioRenderer. The reported
//   #12/#13 "#12 DetachMemoryPool, #13 Initialize" is therefore one real frame (Initialize -> RequestUpdateAudioRenderer)
//   seen twice across that symbol boundary; DetachMemoryPool never runs during bring-up.
//
// The obvious answer - "let the SDK compute it, it defines the same function at sdk+0x161758" - was TRIED and
// MEASURED (sound22) to be WRONG for this build, and the reason is worth recording because it redirects the work.
//
// sdk+0x161758 does take x0 = const AudioRendererParameter* (so this wrapper's argument is right), but it does not
// compute anything itself. Its body:
//     bl sdk_002BC97C -> GOT sdk+0x6b5048 -> nn::audio::CreateAudioRendererManagerByHipc   (sret through x8)
//        i.e. the SDK constructs the AudioRendererManager itself: there is no object for the port to supply
//     str xzr, [sp, #8]                    ; an 8-byte OUT slot, zeroed
//     x1 = &out ; x2 = the parameter ; blr [manager->vtable + 0x28]
//     on status 0: size = out, returned in x0
// and that virtual slot (sdk+0x164abc -> sdk+0x2c7cac -> GOT sdk+0x6ba9e0) is a CMIF round-trip to audren:u:
//     Hipc2ClientCoreProcessor<..., CoreMethodInfo<tuple<OutRawArgumentInfo<8,8,0>,
//                                                   InRawArgumentInfo<52,4,0>>, Lm52, Lm8, false>>::Process
//     52 bytes in == sizeof(AudioRendererParameter), 8 bytes out == size_t, command w3 == 1
// So the size is the SERVER's answer. This port's audren:u (svc_audren.cpp) is a stub that "succeeds with no
// output" and never fills the raw out argument, so the slot stays 0 and the SDK faithfully returns 0 - measured as
// exactly 0 for all three parameters it was called with. Nothing is wrong with the register convention or the
// vtable: the out parameter is the size and it is empty because no real server is behind the method.
//
// Therefore forwarding this call cannot produce a size until audren:u actually serves command 1 (52-in/8-out) with
// a real layout answer - the same work as implementing the renderer. Until then forward only a usable answer; a 0
// is treated below as "the sdk could not answer" and the port's own allocation is used. The constant also stays for
// the shipped default path, where the dummy handle means nothing is laid out inside the buffer anyway.
void WorkBufferSize(CPU& c) {
    static const bool real = std::getenv("NX_AUDIO_REAL_RENDERER") != nullptr;
    static uint64_t sdk_size =
        real ? find_symbol("_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE") : 0;
    static int logged = 0;
    if (sdk_size) {
        // The caller's AudioRendererParameter& is already in x0: forward it unchanged.
        uint64_t saved[31];
        std::memcpy(saved, c.x, sizeof saved);
        call(c, sdk_size);
        uint64_t size = c.x[0];
        std::memcpy(c.x, saved, sizeof saved);
        // MEASURED (sound22): the sdk function returned 0 for all three parameters it was called with. That is not
        // a size, and handing 0 back would make the caller lay the config and the memory pool out over a
        // zero-length work buffer, which is worse than any constant. Treat 0 as "the sdk could not answer" and
        // fall back to the port's own allocation, saying so once.
        if (!size) {
            if (logged++ < 8)
                log("audio: the sdk work-buffer-size call answered 0 for param %llx: it cannot answer without a "
                    "live audren:u server (see the note above), using the 0x400000 this port allocates",
                    (unsigned long long)saved[0]);
            c.x[0] = 0x400000;
            return;
        }
        c.x[0] = size;
        if (logged++ < 8)
            log("audio: work buffer size from the sdk for param %llx: %llu (the config work buffer goes at "
                "work+that)",
                (unsigned long long)saved[0], (unsigned long long)size);
        return;
    }
    if (real && logged++ < 4)
        log("audio: NX_AUDIO_REAL_RENDERER=1 but the sdk has no GetAudioRendererWorkBufferSize: falling back to "
            "0x400000, the work/config layout may disagree and the renderer will reject the frame");
    c.x[0] = 0x400000;  // default path only
}

// The audio device (output) side: one stereo output that never changes.
constexpr const char* kOutputName = "AudioTvOutput";

void AcquireAudioDeviceNotificationForOutput(CPU& c) {  // (os::SystemEvent*): an event that is never signaled
    auto w = std::make_shared<KEvent>(), r = std::make_shared<KEvent>();
    r->state = w->state = std::make_shared<EventState>();
    uint32_t hr = handle_add(r), hw = handle_add(w);
    uint64_t attach = find_symbol("_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE");
    uint64_t saved[8];
    for (int k = 0; k < 8; k++) saved[k] = c.x[k];
    c.x[1] = hr, c.x[2] = 1, c.x[3] = hw, c.x[4] = 1, c.x[5] = 1;  // x0: the SystemEvent's SystemEventType
    call(c, attach);
    for (int k = 0; k < 8; k++) c.x[k] = saved[k];
    c.x[0] = 0;
}

void ListAudioOutputDeviceName(CPU& c) {  // int (AudioDeviceName* names, int count): 256 chars each
    if (int(c.x[1]) < 1) {
        c.x[0] = 0;
        return;
    }
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 256);
    std::strcpy(reinterpret_cast<char*>(c.x[0]), kOutputName);
    c.x[0] = 1;
}

void GetActiveAudioOutputDeviceName(CPU& c) {  // (AudioDeviceName*)
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 256);
    std::strcpy(reinterpret_cast<char*>(c.x[0]), kOutputName);
    c.x[0] = 0;
}

void two(CPU& c) { c.x[0] = 2; }

}  // namespace

NX_HLE("_ZN2nn5audio39AcquireAudioDeviceNotificationForOutputEPNS_2os11SystemEventE", AcquireAudioDeviceNotificationForOutput);
NX_HLE("_ZN2nn5audio25ListAudioOutputDeviceNameEPNS0_15AudioDeviceNameEi", ListAudioOutputDeviceName);
NX_HLE("_ZN2nn5audio19ListAudioDeviceNameEPNS0_15AudioDeviceNameEi", ListAudioOutputDeviceName);
NX_HLE("_ZN2nn5audio24GetActiveAudioDeviceNameEPNS0_15AudioDeviceNameE", GetActiveAudioOutputDeviceName);
NX_HLE("_ZN2nn5audio36AcquireAudioDeviceSwitchNotificationEPNS_2os11SystemEventE", AcquireAudioDeviceNotificationForOutput);
NX_HLE("_ZN2nn5audio21GetActiveChannelCountEv", two);
NX_HLE("_ZN2nn5audio34SetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleEi", renderer_ok);
NX_HLE("_ZN2nn5audio34GetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleE", zero);
NX_HLE("_ZN2nn5audio30GetActiveAudioOutputDeviceNameEPNS0_15AudioDeviceNameE", GetActiveAudioOutputDeviceName);
NX_HLE("_ZN2nn5audio26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf", zero);
NX_HLE("_ZN2nn5audio41GetActiveAudioDeviceChannelCountForOutputEv", two);
NX_HLE("_ZN2nn5audio27InitializeAudioOutParameterEPNS0_17AudioOutParameterE", InitializeAudioOutParameter);
NX_HLE("_ZN2nn5audio19OpenDefaultAudioOutEPNS0_8AudioOutEPNS_2os11SystemEventERKNS0_17AudioOutParameterE", OpenDefaultAudioOut);
NX_HLE("_ZN2nn5audio13StartAudioOutEPNS0_8AudioOutE", StartAudioOut);
NX_HLE("_ZN2nn5audio12StopAudioOutEPNS0_8AudioOutE", StopAudioOut);
NX_HLE("_ZN2nn5audio13CloseAudioOutEPNS0_8AudioOutE", CloseAudioOut);
NX_HLE("_ZN2nn5audio21SetAudioOutBufferInfoEPNS0_14AudioOutBufferEPvmm", SetAudioOutBufferInfo);
NX_HLE("_ZN2nn5audio28GetAudioOutBufferDataPointerEPKNS0_14AudioOutBufferE", GetAudioOutBufferDataPointer);
NX_HLE("_ZN2nn5audio20AppendAudioOutBufferEPNS0_8AudioOutEPNS0_14AudioOutBufferE", AppendAudioOutBuffer);
NX_HLE("_ZN2nn5audio25GetReleasedAudioOutBufferEPNS0_8AudioOutE", GetReleasedAudioOutBuffer);
NX_HLE("_ZN2nn5audio12ListAudioInsEPNS0_11AudioInInfoEi", ListAudioIns);
NX_HLE("_ZN2nn5audio11OpenAudioInEPNS0_7AudioInEPKcRKNS0_16AudioInParameterE", audio_in_fail);
NX_HLE("_ZN2nn5audio26InitializeAudioInParameterEPNS0_16AudioInParameterE", zero);
NX_HLE("_ZN2nn5audio32CreateAudioRendererManagerByHipcEv", CreateAudioRendererManagerByHipc);
NX_HLE("_ZN2nn5audio26CreateAudioRendererManagerEv", CreateAudioRendererManagerByHipc);
NX_HLE("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm", OpenAudioRenderer);
NX_HLE("_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE", WorkBufferSize);
NX_HLE("_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE", StartAudioRenderer);
NX_HLE("_ZN2nn5audio17StopAudioRendererENS0_19AudioRendererHandleE", StopAudioRenderer);
NX_HLE("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", CloseAudioRenderer);
NX_HLE("_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE", RequestUpdateAudioRenderer);
NX_HLE("_ZN2nn5audio18GetMemoryPoolStateEPKNS0_14MemoryPoolTypeE", pool_attached);
NX_HLE("_ZN2nn5audio20IsMemoryPoolAttachedEPKNS0_14MemoryPoolTypeE", pool_attached);
NX_HLE("__audio_render_thread", audio_render_thread);
NX_HLE("_ZN2nn5audio3dsp20CommandListProcessor7ProcessEv", CommandListProcessorProcess);
NX_HLE("_ZN2nn5audio6server17AudioRenderSystem6UpdateEPvmS3_mPKvm", AudioRenderSystemUpdate);

// NEWSEND-BGM: how the port reports that the news-ending BGM handover has to be
// driven by the port instead of the game's xlink audio callbacks.  See
// tools/patches/patch-newsend-bgm-handover.py for the guest-side detail.
//
// The hook is driven by what the audio layer actually delivered: it counts the
// xlink-backed BGM events a working stream path would produce.  The port stubs
// the nn::atk stream player and drops those callbacks, so the count stays at 0
// and the callers fall back to the reserved-delay timing.  Once a real backend
// delivers them, the hook reports itself unavailable and the game's own
// handover runs unchanged.
namespace {
std::atomic<uint32_t>& bgm_play_events() {
  static std::atomic<uint32_t> n{0};
  return n;
}
// One slot per SceneBgmPlaza instance is enough: the plaza scene owns exactly one.
std::atomic<uint64_t>& bgm_owner() {
  static std::atomic<uint64_t> s{0};
  return s;
}
// PATCH-NEWS-ENDING-RESERVATION: the original request divides count by
// the float 60.0 at main+0x289d708, independently of broadcast frame rate.
std::atomic<uint64_t>& bgm_started_ns() {
  static std::atomic<uint64_t> started{0};
  return started;
}
std::atomic<uint64_t>& bgm_delay() {
  static std::atomic<uint64_t> d{0};
  return d;
}
// 0 = idle, 1 = waiting for the reserved delay, 2 = handover due, 3 = handover done
std::atomic<uint32_t>& bgm_phase() {
  static std::atomic<uint32_t> p{0};
  return p;
}
std::atomic<uint64_t>& bgm_slink() {
  static std::atomic<uint64_t> s{0};
  return s;  // NEWSPROBE: the xlink handle the reservation belongs to
}
}  // namespace

void hle_audio_note_bgm_play_event() { bgm_play_events().fetch_add(1); }

bool hle_audio_news_bgm_available() { return bgm_play_events().load() == 0; }

void hle_audio_news_bgm_arm(uint64_t plaza, int32_t frames) {
  if (plaza == 0) return;
  bgm_owner().store(plaza);
  bgm_delay().store(frames > 0 ? uint64_t(frames) : 1u);
  bgm_started_ns().store(plat::monotonic_ns());
  bgm_phase().store(1);
}

void hle_audio_news_bgm_set_slink(uint64_t slink) { bgm_slink().store(slink); }

uint64_t hle_audio_news_bgm_get_slink() { return bgm_slink().load(); }

bool hle_audio_news_bgm_elapsed(uint64_t plaza) {
  if (plaza == 0 || bgm_owner().load() != plaza) return false;
  uint32_t p = bgm_phase().load();
  if (p == 2 || p == 3) return true;
  if (p != 1) return false;
  // Polling must not advance time: several audio callbacks can run in one
  // presented frame, or none while a conductor is absent. Keep the exact
  // count/60 reservation even in either case.
  const uint64_t started = bgm_started_ns().load();
  const uint64_t now = plat::monotonic_ns();
  const uint64_t duration = (bgm_delay().load() * 1000000000ull + 59) / 60;
  if (now < started || now - started < duration) return false;
  uint32_t waiting = 1;
  bgm_phase().compare_exchange_strong(waiting, 2);
  return bgm_phase().load() >= 2;
}

bool hle_audio_news_bgm_pending(uint64_t plaza) {
  if (plaza == 0 || bgm_owner().load() != plaza) return false;
  uint32_t p = bgm_phase().load();
  // Stay "pending" after the handover as well: the pose's clock gate only
  // starts counting once the old news handle is no longer current, so the
  // predicate has to keep answering 1 while the ending plays out.  The gate
  // is still +0x410, which the BGM actor clears when it leaves the news.
  return p != 0;
}

bool hle_audio_news_bgm_take(uint64_t plaza) {
  if (plaza == 0 || bgm_owner().load() != plaza) return false;
  uint32_t p = 2;
  return bgm_phase().compare_exchange_strong(p, 3);
}

void hle_audio_news_bgm_retire(uint64_t plaza) {
  if (plaza == 0 || bgm_owner().load() != plaza) return;
  bgm_phase().store(3);
}

uint64_t hle_audio_news_bgm_owner() {
  uint32_t p = bgm_phase().load();
  return (p == 1 || p == 2) ? bgm_owner().load() : 0;
}

}  // namespace nx
namespace nx {
NX_HLE("__sp2_audio_rate", sp2_audio_rate);
NX_HLE("__sp2_audio_samples", sp2_audio_samples);
NX_HLE("__sp2_audio_buffers", sp2_audio_buffers);
NX_HLE("__sp2_audio_state", sp2_audio_state);
NX_HLE("__sp2_audio_request", sp2_audio_request);
}
// PATCH-SP2-NATIVE-AUDIO-END
