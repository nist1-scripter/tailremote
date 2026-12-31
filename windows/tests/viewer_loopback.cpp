// Synthetic TailRTC peer for the native viewer smoke test. No capture or input injection.
#include <tailrtc.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

struct Peer {
    tailrtc_t* rtc = nullptr;
    std::atomic<bool> connected{false}, disconnected{false};
    bool legacy = false;
    unsigned input = 0, mouse = 0, moves = 0, echoes = 0;
    bool started = false, ended = false, unexpected = false;
};

void onMessage(void* ctx, const uint8_t* data, size_t size) {
    auto& peer = *static_cast<Peer*>(ctx);
    if (!size) return;
    if (std::string_view(reinterpret_cast<const char*>(data), size) == "request-keyframe") return;
    if (peer.legacy) {
        constexpr uint8_t absolute[10]{0x01, 0, 0, 128, 0, 128, 1};
        if (size == sizeof(absolute) && !std::memcmp(data, absolute, size)) ++peer.moves;
        else peer.unexpected = true;
        return;
    }
    constexpr uint8_t epoch[4]{1};
    constexpr uint8_t move[17]{0x0b, 1,0,0,0, 1,0,0,0, 20};
    if (size == 6 && data[0] == 0x0a && !std::memcmp(data + 2, epoch, sizeof(epoch))) {
        if (data[1] == 1 && !peer.started) peer.started = true;
        else if (data[1] == 0 && peer.started && !peer.ended) peer.ended = true;
        else peer.unexpected = true;
    } else if (size == sizeof(move) && !std::memcmp(data, move, size)) {
        ++peer.moves;
    } else if (size == 5 && data[0] == 0x0d) {
        const uint8_t reply[] = {0x17, data[1], data[2], data[3], data[4]};
        if (tailrtc_send_datachannel_binary(peer.rtc, reply, sizeof(reply)) == 0) ++peer.echoes;
    } else peer.unexpected = true;
}

std::string localOffer(std::istream& file) {
    // Never initiate ICE checks to LAN addresses advertised by a gathering client.
    std::string offer, line;
    while (std::getline(file, line)) {
        if (line.ends_with('\r')) line.pop_back();
        if (line.find('\r') != std::string::npos || line.find('\0') != std::string::npos) return {};
        if (line.find("a=candidate:") != std::string::npos) {
            std::istringstream fields(line);
            std::string foundation, component, protocol, priority, ip;
            unsigned port = 0;
            fields >> foundation >> component >> protocol >> priority >> ip >> port;
            if (!fields || ip != "127.0.0.1" || !port || port > 65535 ||
                (protocol != "udp" && protocol != "UDP")) continue;
            line = "a=candidate:1 1 udp 2122260223 127.0.0.1 " + std::to_string(port) + " typ host";
        }
        offer += line + "\r\n";
    }
    return offer;
}

int fail(const char* reason) {
    std::cerr << reason << '\n';
    return 2;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    const bool legacy = argc == 5 && std::wstring_view(argv[4]) == L"--legacy";
    if (argc != 4 && !legacy) return fail("usage: viewer_loopback <offer.sdp> <answer.sdp> <annexb.h264> [--legacy]");
    std::ifstream sdp(fs::path(argv[1]), std::ios::binary);
    const auto offer = localOffer(sdp);
    std::ifstream video(fs::path(argv[3]), std::ios::binary);
    const std::string idr(std::istreambuf_iterator<char>{video}, std::istreambuf_iterator<char>{});
    if (offer.empty() || idr.empty()) return fail("Missing offer or H.264 IDR");

    Peer peer;
    peer.legacy = legacy;
    tailrtc_config_t cfg{};
    cfg.user_data = &peer;
    cfg.on_connected = [](void* p) { static_cast<Peer*>(p)->connected = true; };
    cfg.on_disconnected = [](void* p) { static_cast<Peer*>(p)->disconnected = true; };
    cfg.on_datachannel_open = [](void* p, const char* label) {
        auto& state = *static_cast<Peer*>(p);
        const std::string_view channel(label);
        if (channel == "mouse") ++state.mouse;
        if (channel == "input") ++state.input;
    };
    cfg.on_datachannel_message = onMessage;
    std::unique_ptr<tailrtc_t, decltype(&tailrtc_destroy)> rtc(tailrtc_create(&cfg), tailrtc_destroy);
    if (!rtc) return fail("tailrtc_create failed");
    peer.rtc = rtc.get();
    const char* ips[] = {"127.0.0.1"};
    char answer[32768]{};
    if (tailrtc_handle_offer(peer.rtc, offer.c_str(), ips, 1, answer, sizeof(answer)) != 0)
        return fail("tailrtc_handle_offer failed");
    const fs::path target(argv[2]);
    auto temp = target;
    temp += L".tmp";
    std::ofstream out(temp, std::ios::binary);
    out << answer;
    out.close();
    if (!out) return fail("Cannot write answer");
    std::error_code ec;
    fs::rename(temp, target, ec);
    if (ec) return fail("Cannot publish answer");

    tailrtc_video_frame_t frame{};
    frame.codec = TAILRTC_CODEC_H264;
    frame.data = reinterpret_cast<const uint8_t*>(idr.data());
    frame.len = idr.size();
    frame.is_keyframe = 1;
    tailrtc_stats_t stats{};
    tailrtc_get_stats(peer.rtc, &stats);
    const auto deadline = Clock::now() + 25s;
    while (!peer.connected && !peer.disconnected && Clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    auto next = Clock::now();
    for (uint32_t tick = 0; peer.connected && !peer.disconnected && Clock::now() < deadline; ++tick) {
        if (!fs::exists(target)) break; // The mock removes this session's answer on DELETE.
        // 20 ms Opus silence and a single Annex B access unit at 25 fps.
        constexpr uint8_t silence[] = {0xf8, 0xff, 0xfe};
        if (stats.audio_enabled) tailrtc_send_audio_packet(peer.rtc, silence, sizeof(silence), tick * 960u);
        if (tick % 2 == 0) {
            frame.rtp_timestamp_90khz = tick * 1800u;
            tailrtc_send_video_frame_ex(peer.rtc, &frame);
        }
        next += 20ms;
        std::this_thread::sleep_until(next);
    }
    tailrtc_get_stats(peer.rtc, &stats);
    rtc.reset(); // Join callbacks before sampling counters.
    std::cout << "{\"connected\":" << peer.connected.load()
              << ",\"legacy\":" << legacy << ",\"input\":" << peer.input << ",\"mouse\":" << peer.mouse
              << ",\"moves\":" << peer.moves << ",\"echoes\":" << peer.echoes
              << ",\"started\":" << peer.started << ",\"ended\":" << peer.ended
              << ",\"unexpected\":" << peer.unexpected
              << ",\"frames\":" << stats.frames_sent << ",\"audioPackets\":" << stats.audio_packets_sent
              << ",\"twccExtId\":" << unsigned(stats.negotiated_twcc_ext_id)
              << ",\"rtcpRR\":" << stats.rtcp_rr_received << ",\"targetBps\":" << stats.target_bitrate_bps
              << "}\n";
    return peer.connected && peer.input && peer.mouse && peer.moves && !peer.unexpected &&
           (legacy || (peer.started && peer.ended && peer.echoes)) &&
           stats.frames_sent && stats.audio_packets_sent ? 0 : 1;
}
