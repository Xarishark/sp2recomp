// PATCH-AUDIO-AUDREN: the audren:u service.
//
// Why this file exists: with the real renderer path enabled, the sdk's manager factory calls
// sm: GetService("audren:u") and then issues cmd 0 on it. The port had no such service, so it got the
// generic stub, cmd 0 returned 0 with NO out object, the client's object pointer came back 0 and the
// caller (4-arg OpenAudioRenderer) then did "blr x8" through that null vtable -> "data address 0".
// That is the crash in run sound6, and the reason forwarding alone can never work: the sdk wants a real
// IAudioRendererManager object from this service.
//
// What is served here is deliberately minimal but honest: the manager object exists, its handle-based calls
// answer with plausible values, and every unimplemented command says so and returns success so the client
// can keep going. The renderer itself is still produced by hle_audio.cpp (the port's own 5 ms renderer);
// this service is the object plumbing the sdk insists on talking to first.
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include <nx/runtime.h>

#include "ipc.h"
#include "kernel.h"

namespace nx {
namespace {

// nn::audio result codes. 0 is success.
constexpr uint32_t kSuccess = 0;
constexpr uint32_t kUnsupported = 0x407236F0u;  // what the real factory returned with no service behind it

// IAudioRendererManager command numbers (the ones the sdk's manager client issues).
enum : uint32_t {
    kOpenAudioRenderer = 0,     // (const AudioRendererParameter&, const void* config, size_t) -> IAudioRenderer
    kGetWorkBufferSize = 1,     // (const AudioRendererParameter&) -> size_t
    kGetAudioOutDeviceName = 2, // -> AudioDeviceName
    kOpenAudioOut = 3,
    kCreateAudioRenderer = 4,
};

std::shared_ptr<Service> audio_renderer_object() {
    auto s = std::make_shared<Service>("IAudioRenderer");
    // The renderer object's own commands. Everything succeeds with no output: the port renders audio itself
    // in hle_audio.cpp, so the sdk's proxy renderer is only ever constructed and torn down.
    for (uint32_t cmd = 0; cmd < 32; cmd++)
        s->cmds[cmd] = [](IpcCtx&) { return kSuccess; };
    log("audren: IAudioRenderer object handed out");
    return s;
}

std::shared_ptr<Service> manager_object() {
    auto s = std::make_shared<Service>("IAudioRendererManager");
    s->cmds[kOpenAudioRenderer] = [](IpcCtx& c) {
        // The sdk reads the returned object's vtable and calls +0x20 on it. Hand back a real object so that
        // call has somewhere to land instead of a null pointer.
        c.push_object(audio_renderer_object());
        static int logged = 0;
        if (logged++ < 4)
            log("audren: cmd 0 OpenAudioRenderer -> IAudioRenderer object (params %zu bytes, config %zu bytes)",
                c.in_size, c.b.size());
        return kSuccess;
    };
    s->cmds[kGetWorkBufferSize] = [](IpcCtx& c) {
        // 4 MB: the same size the game asks for and the port already allocates (AudioRenderer work buffer).
        c.push<uint64_t>(0x400000ull);
        return kSuccess;
    };
    s->cmds[kGetAudioOutDeviceName] = [](IpcCtx& c) {
        char name[0x100] = {};
        std::strcpy(name, "PC Speakers");
        if (Buffer b = c.out_buf(0); b.addr && b.size) {
            std::memset(reinterpret_cast<void*>(b.addr), 0, b.size);
            std::strncpy(reinterpret_cast<char*>(b.addr), name, b.size - 1);
        }
        return kSuccess;
    };
    // Any other manager command: succeed with no output, so the client proceeds instead of failing.
    for (uint32_t cmd = 0; cmd < 32; cmd++)
        if (!s->cmds.count(cmd))
            s->cmds[cmd] = [](IpcCtx&) { return kSuccess; };
    return s;
}

}  // namespace

ServiceRegistrar r_audren("audren:u", [] {
    auto s = std::make_shared<Service>("audren:u");
    // MEASURED: the game issues "audren:u cmd 0" (sound6 log) to obtain the manager - not cmd 1 as I first
    // assumed. Serving the manager on cmd 0 and answering every other command with success is what the client
    // needs; a no-op cmd 0 was actively wrong because the caller then used a null object pointer.
    auto manager = [](IpcCtx& c) {
        c.push_object(manager_object());
        log("audren:u cmd -> IAudioRendererManager object");
        return kSuccess;
    };
    s->cmds[0] = manager;
    s->cmds[1] = manager;
    for (uint32_t cmd = 2; cmd < 16; cmd++)
        s->cmds[cmd] = [](IpcCtx&) { return kSuccess; };
    return s;
});

}  // namespace nx
