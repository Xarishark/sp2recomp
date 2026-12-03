#pragma once
#include <windows.h>

namespace nx::plat {
// Window-thread only. Recentring handles aim; Windows confines movement between messages.
class MouseCursorClip {
    bool owned_ = false;
public:
    bool update(HWND window) {
        RECT client{};
        POINT first{}, last{};
        if (!window || GetForegroundWindow() != window || IsIconic(window) ||
            !GetClientRect(window, &client) || client.right <= client.left || client.bottom <= client.top) {
            release();
            return false;
        }
        first = {client.left, client.top};
        last = {client.right, client.bottom};
        if (!ClientToScreen(window, &first) || !ClientToScreen(window, &last)) {
            release();
            return false;
        }
        const RECT screen{first.x, first.y, last.x, last.y};
        if (!ClipCursor(&screen)) {
            release();
            return false;
        }
        owned_ = true;
        return true;
    }
    void release() {
        if (owned_) ClipCursor(nullptr);
        owned_ = false;
    }
};
} // namespace nx::plat
