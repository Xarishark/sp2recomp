// No desktop cursor changes: exercise the production confinement helper with Win32 API fakes.
#include <windows.h>
#include <algorithm>
#include <cassert>
#include <cstdio>

static HWND game = reinterpret_cast<HWND>(1), foreground = game;
static RECT client{0, 0, 1280, 720}, clipped{};
static POINT origin{120, 80};
static bool iconic = false, geometry_ok = true, convert_ok = true, clip_ok = true, confined = false;
static int releases = 0;
static HWND WINAPI FakeForeground() { return foreground; }
static BOOL WINAPI FakeIconic(HWND) { return iconic; }
static BOOL WINAPI FakeClient(HWND, RECT* r) { *r = client; return geometry_ok; }
static BOOL WINAPI FakeScreen(HWND, POINT* p) { p->x += origin.x; p->y += origin.y; return convert_ok; }
static BOOL WINAPI FakeClip(const RECT* r) {
    if (!r) { confined = false; ++releases; return TRUE; }
    if (!clip_ok) return FALSE;
    clipped = *r; confined = true; return TRUE;
}
#define GetForegroundWindow FakeForeground
#define IsIconic FakeIconic
#define GetClientRect FakeClient
#define ClientToScreen FakeScreen
#define ClipCursor FakeClip
#include "mouse_cursor_clip.h"
#include "mouse_capture_lock.h"

int main() {
    nx::plat::MouseCursorClip clip;
    nx::plat::MouseCaptureLock mode;
    assert(mode.toggle() && clip.update(game));
    assert(confined && clipped.left == 120 && clipped.top == 80 && clipped.right == 1400 && clipped.bottom == 800);
    // The API receives the client rectangle in screen coordinates, including negative monitor origins.
    origin = {-1920, -200}; client = {0, 0, 1920, 1080};
    assert(clip.update(game));
    assert(clipped.left == -1920 && clipped.top == -200 && clipped.right == 0 && clipped.bottom == 880);
    assert(mode.button(true) && mode.button(false)); // Right-button release keeps F1 lock.
    assert(!mode.toggle()); clip.release(); assert(!confined && releases == 1);
    clip.release(); assert(releases == 1); // Do not release another application's clip when we own none.
    assert(mode.button(true) && clip.update(game));
    foreground = reinterpret_cast<HWND>(2);
    assert(!clip.update(game) && !confined); assert(!mode.release());
    int before = releases;
    assert(!clip.update(game) && releases == before); // Background refresh cannot steal cursor confinement.
    foreground = game; assert(clip.update(game));
    iconic = true; assert(!clip.update(game) && !confined); iconic = false;
    assert(clip.update(game)); client.right = 0; assert(!clip.update(game) && !confined); client.right = 1920;
    assert(clip.update(game)); geometry_ok = false; assert(!clip.update(game) && !confined); geometry_ok = true;
    assert(clip.update(game)); convert_ok = false; assert(!clip.update(game) && !confined); convert_ok = true;
    assert(clip.update(game)); clip_ok = false; assert(!clip.update(game) && !confined); clip_ok = true;
    assert(!clip.update(nullptr));
    std::puts("PASS: client bounds, monitor move/resize, F1/button state, focus loss, minimize, geometry/API failure, release ownership");
}
