#pragma once

#include <windows.h>
#include <array>
#include <cstdint>

namespace viewer {
class Viewer;
struct Snapshot;

class Input {
public:
    void attach(Viewer& session, HWND video);
    bool startGame();
    void release();
    void captureLost();
    void updateClip();
    void tick();
    void raw(HRAWINPUT handle);
    bool key(UINT message, WPARAM vk, LPARAM flags);
    void mouse(UINT message, WPARAM flags, POINT point, const Snapshot& state);
    bool gaming() const { return gaming_; }

private:
    bool mode(bool enabled);
    void sample(int button = -1, bool down = false, bool reliable = false);
    void absolute(int button, bool down);
    void sendKey(uint8_t scan, bool down);
    void wheel(float dx, float dy);

    Viewer* session_{};
    HWND video_{};
    std::array<bool, 256> held_{};
    std::array<bool, 5> buttons_{};
    bool gaming_{}, pending_{};
    uint32_t epoch_{}, seq_{}, totalX_{}, totalY_{}, pointerSeq_{};
    uint16_t x_{}, y_{};
    ULONGLONG lastMove_{};
};
} // namespace viewer
