#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace viewer {

struct Snapshot {
    bool running = false, connected = false, gameInput = false;
    int width = 0, height = 0, inputRttMs = -1;
    std::wstring status;
    uint64_t videoFrames = 0, audioBuffers = 0;
};

class Viewer {
public:
    explicit Viewer(HWND notifyWindow);
    ~Viewer();
    Viewer(const Viewer&) = delete;
    Viewer& operator=(const Viewer&) = delete;

    void connect(HWND videoWindow, std::wstring address, std::wstring passcode, int fps, bool audio);
    void disconnect();
    bool send(const uint8_t* data, size_t len, bool unreliable = false);
    Snapshot poll();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace viewer
