// nn::hid at the API level: player 1's Npad state comes from the platform (XInput + keyboard on Windows, game
// controllers + touch on Android). Vibration is accepted and dropped.
#include <array>
#include <cmath>  // PATCH-SIXAXIS-WOBBLE
#include <cstdlib>
#include <atomic>
#include <deque>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <nx/runtime.h>

#include "ipc.h"
#include "platform.h"
#if defined(_WIN32)
#include "mouse_gyro.h"
#endif

namespace nx {

namespace {

using namespace plat;

constexpr uint32_t kStyleFullKey = 1u << 0;
uint64_t g_sampling = 0;

// Scripted input for automated runs: NX_INPUT="3300:A,3900:A,4200:Down" holds the button for 8 frames from the
// given presented frame.
struct Scripted {
    uint64_t frame;
    uint64_t buttons;
};

std::vector<Scripted> input_script() {
    std::vector<Scripted> v;
    const char* e = std::getenv("NX_INPUT");
    if (!e) return v;
    std::string s = e;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t comma = s.find(',', pos);
        std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        size_t colon = item.find(':');
        if (colon != std::string::npos) {
            std::string b = item.substr(colon + 1);
            uint64_t bits = b == "A" ? kA : b == "B" ? kB : b == "X" ? kX : b == "Y" ? kY : b == "Plus" ? kPlus :
                            b == "Minus" ? kMinus : b == "Up" ? kUp : b == "Down" ? kDown : b == "Left" ? kLeft :
                            b == "Right" ? kRight : b == "L" ? kL : b == "R" ? kR : b == "ZL" ? kZL :
                            b == "ZR" ? kZR : b == "StickL" ? kStickL : b == "StickR" ? kStickR :
                            b == "LLeft" ? kStickLLeft : b == "LRight" ? kStickLRight :
                            b == "LUp" ? kStickLUp : b == "LDown" ? kStickLDown :
                            b == "RLeft" ? kStickRLeft : b == "RRight" ? kStickRRight :
                            b == "RUp" ? kStickRUp : b == "RDown" ? kStickRDown : 0;
            v.push_back({std::strtoull(item.c_str(), nullptr, 10), bits});
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return v;
}

PadState read() {
    PadState p;
    static const std::vector<Scripted> script = input_script();
    uint64_t scripted = 0;
    for (const auto& s : script)
        if (g_frame >= s.frame && g_frame < s.frame + 8) scripted |= s.buttons;
    read_pad(p);
    p.buttons |= scripted;
    // PATCH-ZLZR-HOLD (temporary): the title screen appears at a load-time dependent frame, so a fixed
    // NX_INPUT window can miss it. NX_ZLZR_HOLD=<from>-<to> holds ZL+ZR over a presented-frame range,
    // the same state the working NX_INPUT schedule produced (8-frame entries back to back).
    {
        static const char* hold = std::getenv("NX_ZLZR_HOLD");
        static const char* dash = hold ? std::strchr(hold, '-') : nullptr;
        static const uint64_t hold_from = hold ? std::strtoull(hold, nullptr, 10) : 0;
        static const uint64_t hold_to = dash ? std::strtoull(dash + 1, nullptr, 10) : 0;
        if (dash && g_frame >= hold_from && g_frame < hold_to) p.buttons |= kZL | kZR;
    }
    // A scripted stick direction also moves the stick, not just its reported button bit: a screen that asks for the
    // stick (the controller tutorial) reads the analog value.
    const uint64_t ldir = scripted & (kStickLLeft | kStickLRight | kStickLUp | kStickLDown);
    if (ldir) {
        p.lx = (ldir & kStickLLeft) ? -kStickMax : (ldir & kStickLRight) ? kStickMax : 0;
        p.ly = (ldir & kStickLUp) ? kStickMax : (ldir & kStickLDown) ? -kStickMax : 0;
    }
    const uint64_t rdir = scripted & (kStickRLeft | kStickRRight | kStickRUp | kStickRDown);
    if (rdir) {
        p.rx = (rdir & kStickRLeft) ? -kStickMax : (rdir & kStickRRight) ? kStickMax : 0;
        p.ry = (rdir & kStickRUp) ? kStickMax : (rdir & kStickRDown) ? -kStickMax : 0;
    }
    { // PATCH-STICK-SEEK (temporary): closed-loop right-stick elevation for the aim tutorial.
      // The six-axis does not drive this camera; the right stick does.  RDown pitches up here
      // (this save has inverted Y).  A small continuous deflection is used because full-stick
      // pulses move ~2 degrees per frame and walked straight over the balloon.
        static const bool on = std::getenv("NX_STICK_SEEK") != nullptr;
        static uint32_t last_serial = 0;
        static int stale = 0;
        if (on && g_debug_aim.active) {
            const uint32_t serial = g_debug_aim.serial;
            if (serial != last_serial) {
                last_serial = serial;
                stale = 0;
            } else if (stale < 100000) {
                stale++;
            }
            if (stale < 90) {
                const bool aim = g_debug_aim.aim != 0;
                const float d = g_debug_aim.dist;
                if (!aim || d > 4.0f) {
                    p.rx = 0;
                    p.ry = -kStickMax / 4;
                }
            }
        }
    } // PATCH-STICK-SEEK (temporary)
    // Stick directions as buttons, like the hid sysmodule reports them.
    constexpr int32_t t = kStickMax / 2;
    if (p.lx < -t) p.buttons |= kStickLLeft;
    if (p.lx > t) p.buttons |= kStickLRight;
    if (p.ly > t) p.buttons |= kStickLUp;
    if (p.ly < -t) p.buttons |= kStickLDown;
    if (p.rx < -t) p.buttons |= kStickRLeft;
    if (p.rx > t) p.buttons |= kStickRRight;
    if (p.ry > t) p.buttons |= kStickRUp;
    if (p.ry < -t) p.buttons |= kStickRDown;
    return p;
}

// NpadFullKeyState / NpadJoyDualState / NpadHandheldState:
// {s64 sampling; u64 buttons; {s32 x, y} left; {s32 x, y} right; u32 attributes; pad}
void GetNpadState(CPU& c) {
    uint64_t out = c.x[0];
    uint32_t id = ld<uint32_t>(c.x[1]);
    std::memset(reinterpret_cast<void*>(out), 0, 0x28);
    st<int64_t>(out, int64_t(++g_sampling));
    {
        static std::set<std::pair<uint32_t, std::string>> seen;
        static std::mutex m;
        std::lock_guard lk(m);
        if (seen.insert({id, hle_current_name()}).second) log("hid: reads id %#x via %s", id, hle_current_name());
    }
    if (id != 0) return;  // only player 1 is connected
    PadState p = read();
    {
        static uint64_t last = 0;
        static int changes = 0;
        if (p.buttons != last && changes < 60) {
            log("hid: buttons %llx -> %llx at frame %llu", (unsigned long long)last, (unsigned long long)p.buttons,
                (unsigned long long)g_frame);
            last = p.buttons;
            changes++;
        }
    }
    st<uint64_t>(out + 8, p.buttons);
    st<int32_t>(out + 16, p.lx);
    st<int32_t>(out + 20, p.ly);
    st<int32_t>(out + 24, p.rx);
    st<int32_t>(out + 28, p.ry);
    st<uint32_t>(out + 32, 1);  // IsConnected
}

// GetNpadStates(State* out, int count, const u32& id) -> number written: the newest first. One sample: the current
// one for player 1's full-key style, a not-connected one otherwise.
// GetNpadStates(State* out, int count, const u32& id) -> number written, newest first. Like the real hid, a history:
// Wonder ignores the return value and reads all 16 entries it asks for, telling new samples by their sampling
// numbers, so every call adds a sample and returns up to 16 of the latest (older entries stay as they were).
void GetNpadStatesFullKey(CPU& c) {
    {
        static std::atomic<uint64_t> calls{0};
        uint64_t n = ++calls;
        if (n % 3000 == 0) log("hid: %llu full-key reads (lr %s)", (unsigned long long)n, describe(c.x[30]).c_str());
    }
    uint64_t out = c.x[0], id_ref = c.x[2];
    int n = int(c.x[1]);
    if (n < 1) {
        c.x[0] = 0;
        return;
    }
    static std::mutex m;
    static std::deque<std::array<uint8_t, 0x28>> history;
    std::lock_guard lk(m);
    c.x[0] = out;
    c.x[1] = id_ref;
    GetNpadState(c);  // the new sample, into out[0]
    if (ld<uint32_t>(id_ref) != 0) {
        c.x[0] = 1;
        return;
    }
    std::array<uint8_t, 0x28> now;
    std::memcpy(now.data(), reinterpret_cast<const void*>(out), now.size());
    history.push_front(now);
    if (history.size() > 16) history.pop_back();
    int count = std::min<int>(n, int(history.size()));
    for (int k = 1; k < count; k++) std::memcpy(reinterpret_cast<void*>(out + 0x28ull * k), history[k].data(), 0x28);
    c.x[0] = uint64_t(count);
}

void GetNpadStatesOther(CPU& c) {
    {
        static std::set<std::pair<uint32_t, std::string>> seen;
        static std::mutex m;
        std::lock_guard lk(m);
        uint32_t id = ld<uint32_t>(c.x[2]);
        if (seen.insert({id, hle_current_name()}).second) log("hid: reads id %#x via %s (not connected)", id, hle_current_name());
    }
    if (int(c.x[1]) < 1) {
        c.x[0] = 0;
        return;
    }
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 0x28);
    st<int64_t>(c.x[0], int64_t(g_sampling));
    c.x[0] = 1;
}

// MouseState {s64 sampling; s32 x, y, dx, dy, wheel dx, wheel dy; u32 buttons; u32 attributes}: no mouse.
void GetMouseStates(CPU& c) {
    if (int(c.x[1]) < 1) {
        c.x[0] = 0;
        return;
    }
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 0x28);
    st<int64_t>(c.x[0], int64_t(g_sampling));
    c.x[0] = 1;
}

// KeyboardState {s64 sampling; u64 modifiers; u8 keys[32]}: nothing pressed (the keyboard drives the pad).
void GetKeyboardState(CPU& c) {
    std::memset(reinterpret_cast<void*>(c.x[0]), 0, 0x30);
    st<int64_t>(c.x[0], int64_t(g_sampling));
}

void zero(CPU& c) { c.x[0] = 0; }
void one(CPU& c) { c.x[0] = 1; }

void GetNpadStyleSet(CPU& c) {
    static int logged = 0;
    if (logged++ < 4) log("hid: GetNpadStyleSet id %#x", ld<uint32_t>(c.x[0]));
    c.x[0] = ld<uint32_t>(c.x[0]) == 0 ? kStyleFullKey : 0;
}

void BindNpadStyleSetUpdateEvent(CPU& c) {  // (const u32& id, SystemEventType*, EventClearMode)
    uint64_t create = find_symbol("_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb");
    uint64_t ev = c.x[1], mode = c.x[2];
    uint32_t id = ld<uint32_t>(c.x[0]);
    c.x[0] = ev;
    c.x[1] = mode;
    c.x[2] = 0;
    call(c, create);
    // Player 1's controller is there from the start: the style set "changed" (connected) once, and games wait for
    // this event before they look at the npad.
    static uint64_t signal = find_symbol("_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE");
    if (signal) {
        c.x[0] = ev;
        call(c, signal);
    }
    log("hid: style set event bound for id %#x, signalled", id);
}

void GetVibrationDeviceHandles(CPU& c) { c.x[0] = 0; }  // no vibration devices
void ShowControllerSupport(CPU& c) {                     // (ControllerSupportResultInfo*, const Arg&)
    st<int8_t>(c.x[0], 1);        // player count
    st<uint32_t>(c.x[0] + 4, 0);  // selected npad id: No1
    c.x[0] = 0;
}
void noop(CPU& c) { c.x[0] = 0; }

}  // namespace

NX_HLE("_ZN2nn3hid14InitializeNpadEv", noop);
NX_HLE("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", noop);
NX_HLE("_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", noop);
NX_HLE("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", noop);
NX_HLE("_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS_2os15SystemEventTypeENS3_14EventClearModeE", BindNpadStyleSetUpdateEvent);
NX_HLE("_ZN2nn3hid15GetNpadStyleSetERKj", GetNpadStyleSet);
NX_HLE("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", GetNpadState);
NX_HLE("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", GetNpadState);
NX_HLE("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", GetNpadState);
NX_HLE("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", GetVibrationDeviceHandles);
NX_HLE("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", noop);
NX_HLE("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", noop);
NX_HLE("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE", ShowControllerSupport);
// SDK 16 (Super Mario Bros. Wonder)
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", GetNpadStatesFullKey);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", GetNpadStatesOther);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", GetNpadStatesOther);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", GetNpadStatesOther);
NX_HLE("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", GetNpadStatesOther);
NX_HLE("_ZN2nn3hid15InitializeMouseEv", noop);
NX_HLE("_ZN2nn3hid14GetMouseStatesEPNS0_10MouseStateEi", GetMouseStates);
NX_HLE("_ZN2nn3hid18InitializeKeyboardEv", noop);
NX_HLE("_ZN2nn3hid16GetKeyboardStateEPNS0_13KeyboardStateE", GetKeyboardState);
NX_HLE("_ZN2nn3hid14DisconnectNpadERKj", noop);
NX_HLE("_ZN2nn3hid18SwapNpadAssignmentERKjS2_", noop);
NX_HLE("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj", noop);
NX_HLE("_ZN2nn3hid21StartLrAssignmentModeEv", noop);
NX_HLE("_ZN2nn3hid20StopLrAssignmentModeEv", noop);
NX_HLE("_ZN2nn3hid20GetNpadJoyAssignmentERKj", zero);  // dual
NX_HLE("_ZN2nn3hid20IsVibrationPermittedEv", one);
NX_HLE("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", noop);
// PATCH-SIXAXIS: hand the game a live motion sensor.  A SixAxisSensorHandle is {u32 npad_id,
// u32 sensor_index}; a SixAxisSensorState is 0x60 bytes: u64 delta ns, u64 sampling, accel xyz, gyro
// xyz, angle xyz, a 3x3 direction matrix, u32 attributes, u32 reserved.  Held level: identity
// direction, gravity along -Z, no rotation.  NX_SIXAXIS=0 keeps the old empty behaviour.
namespace {

bool sixaxis_on() {
    static const bool on = std::getenv("NX_SIXAXIS") == nullptr || std::atoi(std::getenv("NX_SIXAXIS")) != 0;
    return on;
}

uint64_t g_sixaxis_sampling[2] = {};

bool sixaxis_wobble() {
    static const bool on = std::getenv("NX_SIXAXIS_WOBBLE") != nullptr;
    return on;
}

bool sixaxis_grid() {
    static const bool on = std::getenv("NX_SIXAXIS_GRID") != nullptr;
    return on;
}

// NX_SIXAXIS_POSE="<pitch>:<yaw>" (radians): hold one fixed controller orientation. The tutorial's "Tilt up slowly"
// wants a sustained tilt, not a sweep (WOBBLE) and not a closed loop (SEEK, whose error channel is never filled).
bool sixaxis_pose(float& pitch, float& yaw) {
    static const bool on = std::getenv("NX_SIXAXIS_POSE") != nullptr;
    static const float p0 = [] {
        const char* e = std::getenv("NX_SIXAXIS_POSE");
        return e ? float(std::atof(e)) : 0.0f;
    }();
    static const float y0 = [] {
        const char* e = std::getenv("NX_SIXAXIS_POSE");
        const char* c = e ? std::strchr(e, ':') : nullptr;
        return c ? float(std::atof(c + 1)) : 0.0f;
    }();
    pitch = p0, yaw = y0;
    return on;
}

bool sixaxis_seek() {
    static const bool on = std::getenv("NX_SIXAXIS_SEEK") != nullptr;
    return on;
}

// PATCH-SIXAXIS-GRID (temporary diagnostic): a dwell grid around the tutorial balloon's aim.
// Each pose is held long enough for SeqMgrTutorial::stateAimAirBall's 120-frame timer; ZR is
// pressed throughout, so a shot goes out at every pose.
struct SixAxisPose { float pitch, yaw; };
static const SixAxisPose kGridPoses[] = {
    {0.00f, -0.60f}, {0.00f, -0.45f}, {0.00f, -0.30f}, {0.00f, -0.15f}, {0.00f, 0.00f}, {0.00f, 0.15f},
    {-0.20f, -0.45f}, {-0.20f, -0.30f}, {0.20f, -0.45f}, {0.20f, -0.30f}, {-0.20f, 0.00f}, {0.20f, 0.00f},
};
static const int kGridCount = int(sizeof(kGridPoses) / sizeof(kGridPoses[0]));
static const int kGridDwell = 140;  // frames held at a pose (the aim timer needs 120)
static const int kGridRamp = 30;    // frames spent moving to the next pose

#if defined(_WIN32)
void store_mouse_gyro_state(uint64_t addr,const nx::plat::MouseGyroSample& sample) {
    std::memset(reinterpret_cast<void*>(addr),0,0x60);
    st<uint64_t>(addr,sample.delta_ns);st<uint64_t>(addr+8,sample.sampling_number);
    for(unsigned i=0;i<3;i++) {
        st<float>(addr+0x10+4*i,sample.acceleration[i]);
        st<float>(addr+0x1c+4*i,sample.velocity[i]);
        st<float>(addr+0x28+4*i,sample.angle[i]);
    }
    for(unsigned i=0;i<9;i++)st<float>(addr+0x34+4*i,sample.direction[i]);
    st<uint32_t>(addr+0x58,1);
}
#endif

void fill_sixaxis_state(uint64_t addr, uint32_t sensor) {
    std::memset(reinterpret_cast<void*>(addr), 0, 0x60);
    st<uint64_t>(addr + 0x00, 16666667ull);  // one frame at 60 Hz, in ns
    st<uint64_t>(addr + 0x08, ++g_sixaxis_sampling[sensor]);
    float ax = 0.0f, ay = 0.0f, az = -1.0f, gx = 0.0f, gy = 0.0f, gz = 0.0f;
    float angx = 0.0f, angy = 0.0f, angz = 0.0f;
    float m[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    if (sixaxis_seek()) {  // PATCH-SEEK / PATCH-SEEK-HOLD
        // Closed loop: the guest reports the angular error between the shot guide and the balloon
        // (positive = aim up/left).  Gyro rates proportional to it turn the camera until it is null.
        static float sp = 0.0f, syw = 0.0f, hold_p = 0.0f, hold_y = 0.0f;
        static unsigned last_serial = 0;
        static int stale = 0;
        static int logs = 0;
        const int active = g_debug_aim.active;
        const int aim = g_debug_aim.aim;
        const int timer = g_debug_aim.timer;
        const unsigned serial = g_debug_aim.serial;
        if (!active) {  // a fresh aim state starts the sensor at its neutral pose
            sp = syw = hold_p = hold_y = 0.0f;
            stale = 0, last_serial = serial;
        }
        if (serial != last_serial) { last_serial = serial; stale = 0; } else if (stale < 100000) { stale++; }
        const float ep = g_debug_aim.err_pitch;
        const float ey = g_debug_aim.err_yaw;
        const bool fresh = active && stale < 3 && std::isfinite(ep) && std::isfinite(ey) &&
                           std::fabs(ep) < 3.0f && std::fabs(ey) < 3.0f;
        static const float gain = [] {
            const char* e = std::getenv("NX_SIXAXIS_SEEK_GAIN");
            return e ? float(std::atof(e)) : 0.6f;
        }();
        static const float sp_sign = [] {
            const char* e = std::getenv("NX_SIXAXIS_SEEK_SIGN");
            return (e && e[0] == '-') ? -1.0f : 1.0f;
        }();
        static const float sy_sign = [] {
            const char* e = std::getenv("NX_SIXAXIS_SEEK_SIGN");
            return (e && e[1] == '-') ? -1.0f : 1.0f;
        }();
        float rp = hold_p, ry = hold_y;
        if (fresh) {  // the guide publishes a few times per second: keep turning between updates
            if (aim || timer > 0) {
                // PATCH-SEEK-FREEZE: once the guide is on the balloon, stop rotating.
                // Continuing to integrate the (unsigned) error walked straight past the target.
                rp = ry = 0.0f;
            } else {
                rp = sp_sign * ep * gain;
                ry = sy_sign * ey * gain;
                rp = rp < -1.0f ? -1.0f : (rp > 1.0f ? 1.0f : rp);
                ry = ry < -1.0f ? -1.0f : (ry > 1.0f ? 1.0f : ry);
            }
            hold_p = rp, hold_y = ry;
        } else if (!active || stale > 30) {
            rp = ry = hold_p = hold_y = 0.0f;
        }
        if (active) {
            sp += rp / 60.0f;
            syw += ry / 60.0f;
            sp = sp < -1.5f ? -1.5f : (sp > 1.5f ? 1.5f : sp);
            syw = syw < -1.5f ? -1.5f : (syw > 1.5f ? 1.5f : syw);
        }
        gx = rp;
        gy = ry;
        angx = sp;
        angy = syw;
        const double cp = std::cos(sp), spp = std::sin(sp), cy = std::cos(syw), sy = std::sin(syw);
        m[0] = float(cy), m[1] = float(sy * spp), m[2] = float(sy * cp);
        m[3] = 0.0f, m[4] = float(cp), m[5] = float(-spp);
        m[6] = float(-sy), m[7] = float(cy * spp), m[8] = float(cy * cp);
        ax = -m[2], ay = -m[5], az = -m[8];
        if ((logs++ % 10) == 0) {
            log("SEEK p=%.3f y=%.3f ep=%.3f ey=%.3f d=%.2f rp=%.2f ry=%.2f act=%d aim=%d t=%d stale=%d f=%d",
                sp, syw, ep, ey, g_debug_aim.dist, rp, ry, active, aim, timer, stale, int(fresh));
        }
    } else if (sixaxis_grid()) {  // PATCH-SIXAXIS-GRID
        const long long f = (long long)g_frame.load();
        const int period = kGridDwell + kGridRamp;
        const int step = int((f / period) % kGridCount);
        const int local = int(f % period);
        const int prev = (step + kGridCount - 1) % kGridCount;
        const float a = local < kGridRamp ? float(local) / float(kGridRamp) : 1.0f;
        const float pitch = kGridPoses[prev].pitch + (kGridPoses[step].pitch - kGridPoses[prev].pitch) * a;
        const float yaw = kGridPoses[prev].yaw + (kGridPoses[step].yaw - kGridPoses[prev].yaw) * a;
        gx = local < kGridRamp ? (kGridPoses[step].pitch - kGridPoses[prev].pitch) / (float(kGridRamp) / 60.0f) : 0.0f;
        gy = local < kGridRamp ? (kGridPoses[step].yaw - kGridPoses[prev].yaw) / (float(kGridRamp) / 60.0f) : 0.0f;
        angx = pitch;
        angy = yaw;
        const double cp = std::cos(pitch), sp = std::sin(pitch), cy = std::cos(yaw), sy = std::sin(yaw);
        m[0] = float(cy), m[1] = float(sy * sp), m[2] = float(sy * cp);
        m[3] = 0.0f, m[4] = float(cp), m[5] = float(-sp);
        m[6] = float(-sy), m[7] = float(cy * sp), m[8] = float(cy * cp);
        ax = -m[2], ay = -m[5], az = -m[8];
    } else if (float fp, fy; sixaxis_pose(fp, fy)) {  // NX_SIXAXIS_POSE: one held orientation
        gx = gy = 0.0f;  // no rotation rate: the controller is stationary at that tilt
        angx = fp, angy = fy;
        const double cp = std::cos(fp), sp = std::sin(fp), cy = std::cos(fy), sy = std::sin(fy);
        m[0] = float(cy), m[1] = float(sy * sp), m[2] = float(sy * cp);
        m[3] = 0.0f, m[4] = float(cp), m[5] = float(-sp);
        m[6] = float(-sy), m[7] = float(cy * sp), m[8] = float(cy * cp);
        ax = -m[2], ay = -m[5], az = -m[8];
    } else if (sixaxis_wobble()) {  // PATCH-SIXAXIS-WOBBLE: a controller being tilted through every direction
        const double t = double(g_frame.load()) / 60.0;
        const double pitch = 0.55 * std::sin(2.0 * 3.14159265358979 * t / 4.0);
        const double yaw = 0.55 * std::sin(2.0 * 3.14159265358979 * t / 6.0);
        gx = float(0.55 * (2.0 * 3.14159265358979 / 4.0) * std::cos(2.0 * 3.14159265358979 * t / 4.0));
        gy = float(0.55 * (2.0 * 3.14159265358979 / 6.0) * std::cos(2.0 * 3.14159265358979 * t / 6.0));
        angx = float(pitch), angy = float(yaw);
        const double cp = std::cos(pitch), sp = std::sin(pitch), cy = std::cos(yaw), sy = std::sin(yaw);
        m[0] = float(cy), m[1] = float(sy * sp), m[2] = float(sy * cp);
        m[3] = 0.0f, m[4] = float(cp), m[5] = float(-sp);
        m[6] = float(-sy), m[7] = float(cy * sp), m[8] = float(cy * cp);
        ax = -m[2], ay = -m[5], az = -m[8];  // gravity in the sensor frame
    }
#if defined(_WIN32)
    // Compatibility single-state entry point; normal GetStates returns the
    // numbered 200 Hz stream directly below without making samples per read.
    if (!sixaxis_seek() && !sixaxis_grid() && !sixaxis_wobble()) {
        float p,y;nx::plat::MouseGyroSample sample;
        if (!sixaxis_pose(p,y) && nx::plat::read_mouse_gyro(sensor,sample)) {
            store_mouse_gyro_state(addr,sample);return;
        }
    }
#endif
    st<float>(addr + 0x10, ax);
    st<float>(addr + 0x14, ay);
    st<float>(addr + 0x18, az);
    st<float>(addr + 0x1c, gx);
    st<float>(addr + 0x20, gy);
    st<float>(addr + 0x24, gz);
    st<float>(addr + 0x28, angx);
    st<float>(addr + 0x2c, angy);
    st<float>(addr + 0x30, angz);
    for (int i = 0; i < 9; i++) st<float>(addr + 0x34 + 4 * i, m[i]);
    st<uint32_t>(addr + 0x58, 1);  // SixAxisSensorAttribute: IsConnected
}

void GetSixAxisSensorHandles(CPU& c) {  // (SixAxisSensorHandle*, int, const u32& npad_id, style)
    const uint64_t out = c.x[0];
    const int count = int(uint32_t(c.x[1]));
    const uint32_t id = ld<uint32_t>(c.x[2]);
    const uint32_t style = uint32_t(c.x[3]);
    // The API returns the number of handles written, and sead stores that as its sensor count: returning
    // 0 (a Result) made the game think the controller had no sensor at all and never read a state.
    // JoyDual has two sensors (left/right); every other style has one.
    int n = 0;
    if (sixaxis_on()) {
        n = style ? ((style & 2u) ? 2 : 1) : 0;
        if (n > count) n = count;
        for (int i = 0; i < n; i++) {
            st<uint32_t>(out + 8 * i, id);
            st<uint32_t>(out + 8 * i + 4, uint32_t(i));
        }
    }
    static int logs = 0;
    if (logs++ < 4) log("hid: six-axis handles id %u style %#x count %d -> %d", id, style, count, n);
    c.x[0] = uint64_t(n);
}

void StartSixAxisSensor(CPU& c) {  // (const SixAxisSensorHandle&)
    static int logs = 0;
    if (sixaxis_on() && logs++ < 4) log("hid: six-axis start id %u sensor %u", ld<uint32_t>(c.x[0]), ld<uint32_t>(c.x[0] + 4));
    c.x[0] = 0;
}

void GetSixAxisSensorStates(CPU& c) {  // (SixAxisSensorState*, int, const SixAxisSensorHandle&)
    const uint64_t out = c.x[0];
    const int count = int(uint32_t(c.x[1]));
    c.x[0] = 0;
    if (count <= 0) return;
    const int capacity = std::min(count, 16);
    std::memset(reinterpret_cast<void*>(out), 0, size_t(capacity) * 0x60);
    if (!sixaxis_on()) return;
    const uint32_t id = ld<uint32_t>(c.x[2]), sensor = ld<uint32_t>(c.x[2] + 4);
    if (id != 0 || sensor >= 2) return;  // only player 1's sensors are connected
#if defined(_WIN32)
    float pose_pitch,pose_yaw;
    if (!sixaxis_seek() && !sixaxis_grid() && !sixaxis_wobble() && !sixaxis_pose(pose_pitch,pose_yaw)) {
        nx::plat::MouseGyroSample samples[16];
        const unsigned n=nx::plat::read_mouse_gyro_states(sensor,samples,unsigned(capacity));
        // PATCH-GYRO-STREAM-CONTINUITY: no sensor data means no new samples.
        // Fabricated fallback samples can jump sead's last-sampling counter.
        for(unsigned i=0;i<n;i++)store_mouse_gyro_state(out+0x60ull*i,samples[i]);
        c.x[0]=n;return;
    }
#endif
    static std::mutex m;
    static std::deque<std::array<uint8_t, 0x60>> history[2];
    std::lock_guard lk(m);
    static uint64_t reads = 0;
    reads++;
    if (reads <= 3 || reads % 600 == 0)
        log("hid: six-axis states read %llu id %u sensor %u count %d", (unsigned long long)reads, id, sensor, count);
    fill_sixaxis_state(out, sensor);
    std::array<uint8_t, 0x60> now;
    std::memcpy(now.data(), reinterpret_cast<const void*>(out), now.size());
    auto& samples = history[sensor];
    samples.push_front(now);
    if (samples.size() > 16) samples.pop_back();
    const int written = std::min(capacity, int(samples.size()));
    for (int i = 1; i < written; i++)
        std::memcpy(reinterpret_cast<void*>(out + 0x60ull * i), samples[i].data(), 0x60);
    c.x[0] = uint64_t(written);
}

}  // namespace

NX_HLE("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", GetSixAxisSensorHandles);
NX_HLE("_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", StartSixAxisSensor);
NX_HLE("_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", GetSixAxisSensorStates);

// ---- the 'hid' service at the IPC level -------------------------------------------------------------------------
//
// The SDK's own hid implementation (hid::detail::SharedMemoryAccessor, reached from InitializeDebugPad and the other
// nn::hid initialization) asks this service for an applet resource, then for the shared memory handle, which it maps
// itself. The block stays zeroed -- the SDK sees no controllers -- while the game's input path (the HLE'd nn::hid API
// above) reads the platform's pads.
namespace {

std::shared_ptr<KSharedMemory> hid_shared_memory() {
    static std::shared_ptr<KSharedMemory> shm = make_shared_memory("hid", 0x1000);
    return shm;
}

std::shared_ptr<Service> applet_resource() {
    auto s = std::make_shared<Service>("IAppletResource");
    s->cmds[0] = [](IpcCtx& c) {  // GetSharedMemoryHandle -> NativeHandle
        c.out_copy.push_back(handle_add(hid_shared_memory()));
        return 0u;
    };
    return s;
}

}  // namespace

ServiceRegistrar r_hid("hid", [] {
    auto s = std::make_shared<Service>("hid");
    s->cmds[0] = [](IpcCtx& c) {  // CreateAppletResource(AppletResourceUserId) -> IAppletResource
        c.push_object(applet_resource());
        return 0u;
    };
    return s;
});

}  // namespace nx
