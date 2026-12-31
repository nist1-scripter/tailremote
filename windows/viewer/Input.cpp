#include "Input.h"
#include "Viewer.h"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace viewer {
namespace {
// Physical Set-1 positions, independent of the active keyboard layout.
std::string_view domCode(uint8_t scan) {
    static constexpr const char* keys[] = {
        "", "Escape", "Digit1", "Digit2", "Digit3", "Digit4", "Digit5", "Digit6",
        "Digit7", "Digit8", "Digit9", "Digit0", "Minus", "Equal", "Backspace", "Tab",
        "KeyQ", "KeyW", "KeyE", "KeyR", "KeyT", "KeyY", "KeyU", "KeyI",
        "KeyO", "KeyP", "BracketLeft", "BracketRight", "Enter", "ControlLeft", "KeyA", "KeyS",
        "KeyD", "KeyF", "KeyG", "KeyH", "KeyJ", "KeyK", "KeyL", "Semicolon",
        "Quote", "Backquote", "ShiftLeft", "Backslash", "KeyZ", "KeyX", "KeyC", "KeyV",
        "KeyB", "KeyN", "KeyM", "Comma", "Period", "Slash", "ShiftRight", "NumpadMultiply",
        "AltLeft", "Space", "CapsLock", "F1", "F2", "F3", "F4", "F5",
        "F6", "F7", "F8", "F9", "F10", "NumLock", "ScrollLock", "Numpad7",
        "Numpad8", "Numpad9", "NumpadSubtract", "Numpad4", "Numpad5", "Numpad6", "NumpadAdd", "Numpad1",
        "Numpad2", "Numpad3", "Numpad0", "NumpadDecimal", "", "", "IntlBackslash", "F11",
        "F12", "NumpadEqual",
    };
    if (scan < std::size(keys)) return keys[scan];
    static constexpr const char* high[] = {
        "F13", "F14", "F15", "F16", "F17", "F18", "F19", "F20", "F21", "F22", "F23"
    };
    if (scan >= 0x64 && scan <= 0x6e) return high[scan - 0x64];
    switch (scan) {
    case 0x70: return "KanaMode";
    case 0x73: return "IntlRo";
    case 0x76: return "F24";
    case 0x79: return "Convert";
    case 0x7b: return "NonConvert";
    case 0x7d: return "IntlYen";
    case 0x7e: return "NumpadComma";
    case 0x9c: return "NumpadEnter";
    case 0x9d: return "ControlRight";
    case 0xb5: return "NumpadDivide";
    case 0xb7: return "PrintScreen";
    case 0xb8: return "AltRight";
    case 0xc7: return "Home";
    case 0xc8: return "ArrowUp";
    case 0xc9: return "PageUp";
    case 0xcb: return "ArrowLeft";
    case 0xcd: return "ArrowRight";
    case 0xcf: return "End";
    case 0xd0: return "ArrowDown";
    case 0xd1: return "PageDown";
    case 0xd2: return "Insert";
    case 0xd3: return "Delete";
    case 0xdb: return "MetaLeft";
    case 0xdc: return "MetaRight";
    case 0xdd: return "ContextMenu";
    case 0xfe: return "Pause";
    default: return {};
    }
}

uint8_t modifiers() {
    return static_cast<uint8_t>((GetKeyState(VK_SHIFT) < 0 ? 1 : 0) |
        (GetKeyState(VK_CONTROL) < 0 ? 2 : 0) | (GetKeyState(VK_MENU) < 0 ? 4 : 0) |
        (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0 ? 8 : 0) |
        (GetKeyState(VK_CAPITAL) & 1 ? 16 : 0));
}

// Windows targets are little-endian. Packet fields are not naturally aligned.
template<typename T>
void put(uint8_t* dst, T value) {
    std::memcpy(dst, &value, sizeof(value));
}

void unregisterMouse() {
    RAWINPUTDEVICE device{1, 2, RIDEV_REMOVE, nullptr};
    RegisterRawInputDevices(&device, 1, sizeof(device));
}
} // namespace

void Input::attach(Viewer& session, HWND video) {
    session_ = &session;
    video_ = video;
}

bool Input::mode(bool enabled) {
    uint8_t bytes[6]{0x0a, static_cast<uint8_t>(enabled)};
    put(bytes + 2, epoch_);
    return session_->send(bytes, sizeof(bytes));
}

bool Input::startGame() {
    if (GetFocus() != video_ || GetForegroundWindow() != GetAncestor(video_, GA_ROOT)) return false;
    release();
    RAWINPUTDEVICE device{1, 2, 0, video_};
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) return false;
    if (!++epoch_) ++epoch_;
    seq_ = totalX_ = totalY_ = 0;
    if (!mode(true)) {
        unregisterMouse();
        return false;
    }
    gaming_ = true;
    updateClip();
    if (gaming_) SetCursor(nullptr);
    return gaming_;
}

void Input::updateClip() {
    if (!gaming_) return;
    RECT rect{};
    GetClientRect(video_, &rect);
    MapWindowPoints(video_, nullptr, reinterpret_cast<POINT*>(&rect), 2);
    if (GetFocus() != video_ || GetForegroundWindow() != GetAncestor(video_, GA_ROOT) ||
        IsRectEmpty(&rect) || !ClipCursor(&rect)) release();
}

void Input::release() {
    if (!session_) return;
    const bool wasGaming = gaming_;
    gaming_ = false;
    if (wasGaming) {
        ClipCursor(nullptr);
        unregisterMouse();
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        if (pending_) sample(-1, false, true);
        mode(false); // Matching epoch releases all held keys and buttons on the host.
    } else {
        for (int i = 0; i < 5; ++i) if (buttons_[i]) absolute(i, false);
        for (int i = 0; i < 256; ++i) if (held_[i]) sendKey(static_cast<uint8_t>(i), false);
    }
    held_.fill(false);
    buttons_.fill(false);
    pending_ = false;
    if (GetCapture() == video_) ReleaseCapture();
}

void Input::captureLost() {
    // ReleaseCapture also posts this notification on a normal button-up.
    // Only an interrupted drag should release the rest of the held inputs.
    if (!gaming_ && std::any_of(buttons_.begin(), buttons_.end(), [](bool b) { return b; }))
        release();
}

void Input::sample(int button, bool down, bool reliable) {
    uint8_t bytes[19]{static_cast<uint8_t>(button < 0 ? 0x0b : 0x0c)};
    put(bytes + 1, epoch_);
    if (!++seq_) ++seq_;
    put(bytes + 5, seq_);
    put(bytes + 9, totalX_);
    put(bytes + 13, totalY_);
    if (button >= 0) {
        bytes[17] = static_cast<uint8_t>(button);
        bytes[18] = static_cast<uint8_t>(down);
        reliable = true;
    }
    const bool sent = session_->send(bytes, button < 0 ? 17 : 19, !reliable);
    pending_ = !reliable || !sent;
}

void Input::raw(HRAWINPUT handle) {
    if (!gaming_ || GetFocus() != video_ || GetForegroundWindow() != GetAncestor(video_, GA_ROOT)) return;
    RAWINPUT raw{};
    UINT size = sizeof(raw);
    if (GetRawInputData(handle, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == UINT(-1) ||
        raw.header.dwType != RIM_TYPEMOUSE) return;
    const auto& m = raw.data.mouse;
    if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) || !(m.lLastX || m.lLastY)) return;
    // Unsigned addition preserves the two's-complement wire bits across wraparound.
    totalX_ += static_cast<uint32_t>(m.lLastX);
    totalY_ += static_cast<uint32_t>(m.lLastY);
    lastMove_ = GetTickCount64();
    sample();
}

void Input::tick() {
    if (gaming_ && pending_ && GetTickCount64() - lastMove_ >= 30) sample(-1, false, true);
}

void Input::sendKey(uint8_t scan, bool down) {
    const auto code = domCode(scan);
    if (code.empty() || (!down && !held_[scan])) return;
    uint8_t bytes[32]{static_cast<uint8_t>(down ? 5 : 6), modifiers(),
        static_cast<uint8_t>(down && held_[scan]), static_cast<uint8_t>(code.size())};
    std::memcpy(bytes + 4, code.data(), code.size());
    if (session_->send(bytes, code.size() + 4)) held_[scan] = down;
}

bool Input::key(UINT message, WPARAM vk, LPARAM flags) {
    const bool down = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
    if (vk == VK_F4 && (flags & (1LL << 29))) return false;
    auto scan = static_cast<uint8_t>(((flags >> 16) & 0x7f) | ((flags >> 17) & 0x80));
    if (vk == VK_PAUSE) scan = 0xfe;
    if (vk == VK_NUMLOCK) scan = 0x45;
    if (vk == VK_SNAPSHOT) scan = 0xb7;
    if (down && (flags & (1LL << 30)) && !held_[scan]) return true;
    sendKey(scan, down);
    return true;
}

void Input::absolute(int button, bool down) {
    uint8_t bytes[11]{static_cast<uint8_t>(button < 0 ? 1 : down ? 2 : 3), modifiers()};
    auto* pos = bytes + 2;
    if (button >= 0) *pos++ = static_cast<uint8_t>(button);
    put(pos, x_);
    put(pos + 2, y_);
    if (!++pointerSeq_) ++pointerSeq_;
    put(pos + 4, pointerSeq_);
    const bool dragging = std::any_of(buttons_.begin(), buttons_.end(), [](bool b) { return b; });
    session_->send(bytes, button < 0 ? 10 : 11, button < 0 && !dragging);
}

void Input::wheel(float dx, float dy) {
    uint8_t bytes[15]{4, modifiers()};
    put(bytes + 7, dx);
    put(bytes + 11, dy);
    session_->send(bytes, sizeof(bytes));
}

void Input::mouse(UINT message, WPARAM flags, POINT point, const Snapshot& state) {
    const bool down = message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN ||
        message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN;
    if (down) SetFocus(video_);
    if (GetFocus() != video_) return;
    if (!gaming_) {
        RECT rect{};
        GetClientRect(video_, &rect);
        if (state.width < 1 || state.height < 1 || rect.right < 1 || rect.bottom < 1) return;
        const double scale = std::min(double(rect.right) / state.width, double(rect.bottom) / state.height);
        const int w = std::max(1, int(scale * state.width + .5));
        const int h = std::max(1, int(scale * state.height + .5));
        point.x -= (rect.right - w) / 2;
        point.y -= (rect.bottom - h) / 2;
        if ((point.x < 0 || point.y < 0 || point.x >= w || point.y >= h) && GetCapture() != video_) return;
        x_ = static_cast<uint16_t>(MulDiv(std::clamp<LONG>(point.x, 0, w - 1), 65535, std::max(1, w - 1)));
        y_ = static_cast<uint16_t>(MulDiv(std::clamp<LONG>(point.y, 0, h - 1), 65535, std::max(1, h - 1)));
    }
    int button;
    switch (message) {
    case WM_MOUSEMOVE:
        if (!gaming_) absolute(-1, false);
        return;
    case WM_MOUSEWHEEL: wheel(0, -float(GET_WHEEL_DELTA_WPARAM(flags))); return;
    case WM_MOUSEHWHEEL: wheel(float(GET_WHEEL_DELTA_WPARAM(flags)), 0); return;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: button = 0; break;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: button = 1; break;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: button = 2; break;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: button = GET_XBUTTON_WPARAM(flags) == XBUTTON1 ? 3 : 4; break;
    default: return;
    }
    if (buttons_[button] == down) return;
    buttons_[button] = down;
    if (gaming_) {
        sample(button, down);
        return;
    }
    if (down) SetCapture(video_);
    absolute(button, down);
    if (!down && GetCapture() == video_ &&
        std::none_of(buttons_.begin(), buttons_.end(), [](bool b) { return b; })) ReleaseCapture();
}
} // namespace viewer
