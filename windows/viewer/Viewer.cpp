#include "Viewer.h"
#include "Signaling.h"
#include <gst/gst.h>
#include <gst/sdp/sdp.h>
#include <gst/video/videooverlay.h>
#include <gst/webrtc/webrtc.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

namespace viewer {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

template<class T, auto release>
using Handle = std::unique_ptr<T, decltype(release)>;
using Description = Handle<GstWebRTCSessionDescription, gst_webrtc_session_description_free>;
using Promise = Handle<GstPromise, gst_promise_unref>;

bool available(const char* name) {
    auto factory = gst_element_factory_find(name);
    if (factory) gst_object_unref(factory);
    return factory != nullptr;
}

bool isOpen(GstWebRTCDataChannel* channel) {
    GstWebRTCDataChannelState state{};
    if (channel) g_object_get(channel, "ready-state", &state, nullptr);
    return state == GST_WEBRTC_DATA_CHANNEL_STATE_OPEN;
}

void checkPromise(GstPromise* promise) {
    if (gst_promise_wait(promise) != GST_PROMISE_RESULT_REPLIED)
        throw L"Согласование WebRTC прервано.";
    const auto* reply = gst_promise_get_reply(promise);
    if (reply && gst_structure_has_field(reply, "error"))
        throw L"Не удалось согласовать параметры WebRTC.";
}

void describe(GstElement* rtc, const char* action, GstWebRTCSessionDescription* desc) {
    Promise p(gst_promise_new(), gst_promise_unref);
    g_signal_emit_by_name(rtc, action, desc, p.get());
    checkPromise(p.get());
}

void addTrack(GstElement* rtc, const char* capsText) {
    auto* caps = gst_caps_from_string(capsText);
    if (!caps) throw L"Неверные параметры кодека.";
    GstWebRTCRTPTransceiver* track = nullptr;
    g_signal_emit_by_name(rtc, "add-transceiver", GST_WEBRTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY, caps, &track);
    gst_caps_unref(caps);
    if (!track) throw L"Не удалось создать дорожку WebRTC.";
    gst_object_unref(track);
}

GstWebRTCDataChannel* createChannel(GstElement* rtc, const char* name, bool unordered) {
    GstWebRTCDataChannel* result = nullptr;
    auto* options = gst_structure_new("options", "ordered", G_TYPE_BOOLEAN, !unordered, nullptr);
    if (unordered) gst_structure_set(options, "max-retransmits", G_TYPE_INT, 0, nullptr);
    g_signal_emit_by_name(rtc, "create-data-channel", name, options, &result);
    gst_structure_free(options);
    if (!result) throw L"Не удалось открыть канал управления.";
    return result;
}

// Each connection owns a pipeline. No UI calls are made by streaming threads.
struct Peer {
    HWND window;
    GstElement* pipeline = nullptr;
    GstElement* rtc = nullptr;
    GstElement* video = nullptr;
    GstElement* audio = nullptr;
    GstElement* screen = nullptr; // Borrowed from the video bin until pipeline teardown.
    GstWebRTCDataChannel *input = nullptr, *mouse = nullptr;
    std::atomic<int> width{}, height{}, rtt{-1};
    std::atomic<uint64_t> samples{};
    std::atomic<bool> linkFailed{};
    std::mutex probeMutex;
    Clock::time_point probeSent{};
    uint32_t probeId = 0;
    bool awaitingProbe = false;
    explicit Peer(HWND target) : window(target) {}

    ~Peer() {
        if (pipeline) gst_element_set_state(pipeline, GST_STATE_NULL);
        if (input) {
            g_signal_handlers_disconnect_by_data(input, this);
            g_object_unref(input);
        }
        if (mouse) g_object_unref(mouse);
        if (pipeline) gst_object_unref(pipeline);
    }

    static void onPad(GstElement*, GstPad* pad, gpointer opaque) {
        auto& self = *static_cast<Peer*>(opaque);
        if (GST_PAD_DIRECTION(pad) != GST_PAD_SRC) return;
        auto* caps = gst_pad_get_current_caps(pad);
        if (!caps || !gst_caps_get_size(caps)) {
            if (caps) gst_caps_unref(caps);
            self.linkFailed = true;
            return;
        }
        auto* media = gst_structure_get_string(gst_caps_get_structure(caps, 0), "media");
        auto* target = g_strcmp0(media, "video") == 0 ? self.video :
                       g_strcmp0(media, "audio") == 0 ? self.audio : nullptr;
        gst_caps_unref(caps);
        if (!target) return;
        auto* sink = gst_element_get_static_pad(target, "sink");
        if (gst_pad_link(pad, sink) != GST_PAD_LINK_OK) self.linkFailed = true;
        gst_object_unref(sink);
    }

    uint64_t renderedFrames() const {
        GstStructure* stats = nullptr;
        g_object_get(screen, "stats", &stats, nullptr);
        if (!stats) return 0;
        guint64 count = 0;
        gst_structure_get_uint64(stats, "rendered", &count);
        gst_structure_free(stats);
        return count;
    }

    static GstPadProbeReturn onVideo(GstPad*, GstPadProbeInfo* info, gpointer opaque) {
        auto& self = *static_cast<Peer*>(opaque);
        auto* event = GST_PAD_PROBE_INFO_EVENT(info);
        if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
            GstCaps* caps = nullptr;
            gst_event_parse_caps(event, &caps);
            auto* size = gst_caps_get_structure(caps, 0);
            int w = 0, h = 0;
            if (gst_structure_get_int(size, "width", &w) && gst_structure_get_int(size, "height", &h)) {
                self.width = w;
                self.height = h;
            }
        }
        return GST_PAD_PROBE_OK;
    }

    static GstPadProbeReturn onAudio(GstPad*, GstPadProbeInfo*, gpointer opaque) {
        ++static_cast<Peer*>(opaque)->samples;
        return GST_PAD_PROBE_OK;
    }

    GstElement* branch(const std::string& description, bool picture) {
        GError* error = nullptr;
        auto* bin = gst_parse_bin_from_description(description.c_str(), TRUE, &error);
        if (!bin || error) {
            if (error) { GST_WARNING("Decoder configuration: %s", error->message); g_error_free(error); }
            if (bin) gst_object_unref(bin);
            throw L"Не хватает компонентов GStreamer для видео или звука.";
        }
        gst_bin_add(GST_BIN(pipeline), bin);
        auto* sink = gst_bin_get_by_name(GST_BIN(bin), "output");
        if (picture && window) {
            gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(sink), reinterpret_cast<guintptr>(window));
            gst_video_overlay_handle_events(GST_VIDEO_OVERLAY(sink), FALSE);
        }
        auto* pad = gst_element_get_static_pad(sink, "sink");
        if (picture) {
            screen = sink;
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, onVideo, this, nullptr);
        } else {
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, onAudio, this, nullptr);
        }
        gst_object_unref(pad);
        gst_object_unref(sink);
        return bin;
    }

    static void onMessage(GstWebRTCDataChannel*, GBytes* bytes, gpointer opaque) {
        if (!bytes || g_bytes_get_size(bytes) != 5) return;
        auto* data = static_cast<const uint8_t*>(g_bytes_get_data(bytes, nullptr));
        if (data[0] != 0x17) return;
        auto& self = *static_cast<Peer*>(opaque);
        uint32_t sent;
        std::memcpy(&sent, data + 1, 4);
        std::lock_guard lock(self.probeMutex);
        if (self.awaitingProbe && sent == self.probeId) {
            self.awaitingProbe = false;
            self.rtt = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - self.probeSent).count());
        }
    }

    std::string start(bool sound, bool loopback) {
        if (!gst_init_check(nullptr, nullptr, nullptr)) throw L"Не удалось запустить GStreamer.";
        if (!available("appsrc") || !available("appsink"))
            throw L"Нет компонентов GStreamer для канала управления.";
        pipeline = gst_pipeline_new(nullptr);
        rtc = gst_element_factory_make("webrtcbin", "connection");
        if (!rtc) throw L"Не найден плагин GStreamer WebRTC.";
        gst_bin_add(GST_BIN(pipeline), rtc);
        g_object_set(rtc, "bundle-policy", GST_WEBRTC_BUNDLE_POLICY_MAX_BUNDLE, "latency", 15u, nullptr);
        if (loopback) {
            // The synthetic test peer never binds to a user's network adapter.
            GstWebRTCICE* ice = nullptr;
            gboolean added = FALSE;
            g_object_get(rtc, "ice-agent", &ice, nullptr);
            if (ice) {
                g_signal_emit_by_name(ice, "add-local-ip-address", "127.0.0.1", &added);
                gst_object_unref(ice);
            }
            if (!added) throw L"Недоступен тестовый локальный интерфейс.";
        }
        auto decoder = available("d3d11h264dec") ? "d3d11h264dec" :
                       available("avdec_h264") ? "avdec_h264 max-threads=2" : "openh264dec";
        std::string picture = "rtph264depay request-keyframe=true ! h264parse ! ";
        picture += decoder;
        // Drop old decoded frames, never arbitrary RTP packets or reference pictures.
        picture += " ! queue leaky=downstream max-size-buffers=2 max-size-time=0 max-size-bytes=0 ! ";
        picture += window ? "d3d11videosink enable-navigation-events=false force-aspect-ratio=true" : "fakesink";
        video = branch(picture + " name=output sync=false async=false", true);
        if (sound) {
            std::string speaker = "rtpopusdepay ! opusdec plc=true ! audioconvert ! audioresample ! ";
            speaker += window ? "wasapi2sink low-latency=true" : "fakesink";
            audio = branch(speaker + " name=output sync=false async=false", false);
        }
        g_signal_connect(rtc, "pad-added", G_CALLBACK(onPad), this);
        if (gst_element_set_state(pipeline, GST_STATE_READY) == GST_STATE_CHANGE_FAILURE)
            throw L"Не удалось подготовить декодер или аудиоустройство.";
        addTrack(rtc, "application/x-rtp,media=video,encoding-name=H264,payload=96,clock-rate=90000,"
            "packetization-mode=(string)1,profile-level-id=(string)42e033,level-asymmetry-allowed=(string)1,"
            "rtcp-fb-nack=(boolean)true,rtcp-fb-nack-pli=(boolean)true,rtcp-fb-transport-cc=(boolean)true,"
            "extmap-3=(string)http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
        if (sound) addTrack(rtc, "application/x-rtp,media=audio,encoding-name=OPUS,encoding-params=(string)2,"
                                "payload=111,clock-rate=48000");
        input = createChannel(rtc, "input", false);
        mouse = createChannel(rtc, "mouse", true);
        g_signal_connect(input, "on-message-data", G_CALLBACK(onMessage), this);
        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
            throw L"Ошибка запуска медиапотока.";
        Promise p(gst_promise_new(), gst_promise_unref);
        g_signal_emit_by_name(rtc, "create-offer", nullptr, p.get());
        checkPromise(p.get());
        auto* reply = gst_promise_get_reply(p.get());
        GstWebRTCSessionDescription* result = nullptr;
        if (!reply || !gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &result, nullptr))
            throw L"Не удалось подготовить запрос WebRTC.";
        Description local(result, gst_webrtc_session_description_free);
        describe(rtc, "set-local-description", result);
        auto* text = gst_sdp_message_as_text(result->sdp);
        std::string sdp(text);
        g_free(text);
        return sdp;
    }

    void accept(const std::string& sdp) {
        GstSDPMessage* msg = nullptr;
        if (gst_sdp_message_new_from_text(sdp.c_str(), &msg) != GST_SDP_OK)
            throw L"Неверный формат ответа WebRTC.";
        Description remote(gst_webrtc_session_description_new(GST_WEBRTC_SDP_TYPE_ANSWER, msg),
                           gst_webrtc_session_description_free);
        describe(rtc, "set-remote-description", remote.get());
    }

    bool send(const uint8_t* data, size_t len, bool unreliable) {
        auto* dc = unreliable && isOpen(mouse) ? mouse : input;
        if (!isOpen(dc)) return false;
        guint64 queued = 0;
        g_object_get(dc, "buffered-amount", &queued, nullptr);
        if (unreliable && queued > 2048) return false;
        auto* bytes = g_bytes_new(data, len);
        bool ok = gst_webrtc_data_channel_send_data_full(dc, bytes, nullptr);
        g_bytes_unref(bytes);
        return ok;
    }

    void probe() {
        uint8_t message[5]{0x0d};
        {
            std::lock_guard lock(probeMutex);
            if (awaitingProbe) rtt = -1;
            awaitingProbe = true;
            probeSent = Clock::now();
            ++probeId;
            std::memcpy(message + 1, &probeId, 4);
        }
        send(message, sizeof(message), false);
    }
};
} // namespace

struct Viewer::Impl {
    std::mutex mutex;
    std::thread worker;
    Snapshot state;
    Peer* active = nullptr;
    std::atomic<bool> stop{};

    void status(std::wstring text) {
        std::lock_guard lock(mutex);
        state.status = std::move(text);
    }

    void stream(Peer& peer, bool gameInput) {
        Handle<GstBus, gst_object_unref> bus(gst_element_get_bus(peer.pipeline), gst_object_unref);
        const auto started = Clock::now();
        auto nextProbe = started;
        auto lastFrame = started;
        auto requestAfter = started + 2s;
        uint64_t lastCount = 0;
        while (!stop) {
            auto* message = gst_bus_timed_pop_filtered(bus.get(), 30 * GST_MSECOND,
                GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_EOS));
            if (message) {
                if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
                    GError* error = nullptr;
                    gst_message_parse_error(message, &error, nullptr);
                    if (error) { GST_WARNING("Playback failure: %s", error->message); g_error_free(error); }
                }
                gst_message_unref(message);
                throw L"Поток остановлен. Проверьте видео и устройство звука.";
            }
            if (peer.linkFailed) throw L"Не удалось подключить декодер.";
            GstWebRTCPeerConnectionState connection{};
            g_object_get(peer.rtc, "connection-state", &connection, nullptr);
            if (connection == GST_WEBRTC_PEER_CONNECTION_STATE_FAILED ||
                connection == GST_WEBRTC_PEER_CONNECTION_STATE_CLOSED ||
                connection == GST_WEBRTC_PEER_CONNECTION_STATE_DISCONNECTED)
                throw L"Связь с хостом потеряна.";
            auto now = Clock::now();
            const auto frames = peer.renderedFrames();
            const bool ready = frames && isOpen(peer.input) && isOpen(peer.mouse);
            if (frames != lastCount) {
                lastCount = frames;
                lastFrame = now;
                requestAfter = now + 2s;
            }
            // Windows sends occasional still frames even while the desktop is idle.
            if (now >= requestAfter && isOpen(peer.input)) {
                gst_webrtc_data_channel_send_string_full(peer.input, "request-keyframe", nullptr);
                requestAfter = now + 2s;
            }
            if (frames && now - lastFrame > 6s) throw L"Видео остановилось. Подключитесь заново.";
            if (!ready && now - started > 12s) throw L"Нет потока или управления. Проверьте доступность UDP.";
            if (ready && gameInput && now >= nextProbe) {
                peer.probe();
                nextProbe = now + 1s;
            }
            std::lock_guard lock(mutex);
            if (state.connected && !ready) throw L"Канал управления закрыт.";
            if (ready && !state.connected) {
                active = &peer;
                state.connected = true;
                state.gameInput = gameInput;
                state.status = gameInput ? L"Подключено" : L"Подключено · обычный режим";
            }
            state.width = peer.width; state.height = peer.height;
            state.videoFrames = frames; state.audioBuffers = peer.samples;
            state.inputRttMs = peer.rtt;
        }
    }

    void run(HWND target, const std::wstring& address, std::wstring& passcode, int fps, bool audio) {
        Signaling host(address);
        auto desktop = host.login(passcode, stop);
        SecureZeroMemory(passcode.data(), passcode.size() * sizeof(wchar_t));
        passcode.clear();
        if (stop) return;
        status(L"Подготовка видео…");
        Peer peer(target);
        auto sdp = peer.start(audio, host.loopback());
        if (stop) return;
        peer.accept(host.offer(sdp, desktop, fps, audio));
        status(L"Ожидание изображения…");
        struct Detach {
            Impl& self;
            ~Detach() {
                std::lock_guard lock(self.mutex);
                self.active = nullptr;
                self.state.connected = false;
            }
        } guard{*this};
        stream(peer, desktop.gameInput);
    }
};

Viewer::Viewer(HWND) : impl_(std::make_unique<Impl>()) {}

Viewer::~Viewer() {
    disconnect();
    if (impl_->worker.joinable()) impl_->worker.join();
}

void Viewer::connect(HWND target, std::wstring address, std::wstring passcode, int fps, bool audio) {
    if (poll().running) return;
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->stop = false;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->state = {};
        impl_->state.running = true;
        impl_->state.status = L"Подключение…";
    }
    impl_->worker = std::thread([this, target, address=std::move(address), passcode=std::move(passcode), fps, audio]() mutable {
        std::wstring result = L"Отключено";
        try { impl_->run(target, address, passcode, fps, audio); }
        catch (const wchar_t* e) { result = e; }
        catch (const std::wstring& e) { result = e; }
        catch (...) { result = L"Не удалось запустить сеанс."; }
        SecureZeroMemory(passcode.data(), passcode.size() * sizeof(wchar_t));
        std::lock_guard lock(impl_->mutex);
        impl_->state = {};
        impl_->state.status = impl_->stop ? L"Отключено" : result;
    });
}

void Viewer::disconnect() { impl_->stop = true; }

Snapshot Viewer::poll() {
    std::lock_guard lock(impl_->mutex);
    return impl_->state;
}

bool Viewer::send(const uint8_t* data, size_t len, bool unreliable) {
    std::lock_guard lock(impl_->mutex);
    return impl_->active && impl_->active->send(data, len, unreliable);
}
} // namespace viewer
