#include "Viewer.h"
#include "Signaling.h"
#include <chrono>
#include <cstdio>
#include <thread>
using namespace std::chrono_literals;

static int runSession(viewer::Viewer& viewer, const wchar_t* address, bool game);

int wmain(int argc, wchar_t** argv) {
    if (argc == 1) {
        for (auto link : {L"http://127.0.0.1:7444/t/123456", L"HTTP://127.0.0.1:7444/T/123456",
                          L"http://127.0.0.1:7444/?token=123456"}) {
            std::wstring address(link), code;
            if (!viewer::splitShareLink(address, code) || code != L"123456" ||
                viewer::parseEndpoint(address).origin != L"http://127.0.0.1:7444") return 7;
        }
        for (auto link : {L"http://example.org/t/123456?other=1", L"http://host/?token=made&bad",
                          L"http://host/t/123", L"https://host/?token=test"}) {
            std::wstring address(link), code;
            if (viewer::splitShareLink(address, code) || !code.empty()) return 8;
        }
        for (auto bad : {L"", L"file:///C:/test", L"https://foo:pass@bar", L"http://host:7444/path",
                         L"http://host:7444/?token=test", L"http://bad\r\nOrigin: other", L"ftp://test"}) {
            try { viewer::parseEndpoint(bad); return 1; } catch (const wchar_t*) {}
        }
        auto direct = viewer::parseEndpoint(L"http://127.0.0.1:7444/");
        auto tail = viewer::parseEndpoint(L"work.example.ts.net:7443");
        return direct.secure || direct.origin != L"http://127.0.0.1:7444" ||
               !tail.secure || tail.port != 7443 || tail.host != L"work.example.ts.net";
    }
    if (argc != 2 || viewer::parseEndpoint(argv[1]).host != L"127.0.0.1") return 2;
    viewer::Viewer viewer(nullptr);
    const int legacy = runSession(viewer, argv[1], false);
    return legacy ? legacy : runSession(viewer, argv[1], true);
}

static int runSession(viewer::Viewer& viewer, const wchar_t* address, bool game) {
    viewer.connect(nullptr, address, L"123456", 60, true);
    const auto deadline = std::chrono::steady_clock::now() + 25s;
    bool sent = false;
    uint64_t finishFrame = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        auto s = viewer.poll();
        if (!s.running) {
            std::fwprintf(stderr, L"Viewer stopped: %ls\n", s.status.c_str());
            return 3;
        }
        if (s.connected && (s.gameInput != game || (!game && s.inputRttMs >= 0))) return 9;
        if (s.connected && !sent) {
            const uint8_t start[6]{0x0a, 1, 1};
            const uint8_t move[17]{0x0b, 1,0,0,0, 1,0,0,0, 20};
            const uint8_t absolute[10]{0x01, 0, 0, 128, 0, 128, 1};
            sent = game ? viewer.send(start, sizeof(start)) && viewer.send(move, sizeof(move), true)
                        : viewer.send(absolute, sizeof(absolute), true);
            if (!sent) return 4;
        }
        if (sent && !finishFrame && s.videoFrames >= 10 && s.audioBuffers >= 5 && (!game || s.inputRttMs >= 0)) {
            const uint8_t end[6]{0x0a, 0, 1};
            if (game && !viewer.send(end, sizeof(end))) return 4;
            finishFrame = s.videoFrames + 3; // Allow queued SCTP messages to reach the peer.
        }
        if (finishFrame && s.videoFrames >= finishFrame) {
            std::printf("Decoded %dx%d, video=%llu, audio=%llu, input RTT=%d ms\n",
                s.width, s.height, s.videoFrames, s.audioBuffers, s.inputRttMs);
            viewer.disconnect();
            while (viewer.poll().running) {
                if (std::chrono::steady_clock::now() >= deadline) return 6;
                std::this_thread::sleep_for(20ms);
            }
            return s.width > 0 && s.height > 0 ? 0 : 5;
        }
        std::this_thread::sleep_for(20ms);
    }
    auto s = viewer.poll();
    std::fprintf(stderr, "Timeout. connected=%d video=%llu audio=%llu rtt=%d\n",
        s.connected, s.videoFrames, s.audioBuffers, s.inputRttMs);
    return 6;
}
