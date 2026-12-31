# TailRemote Viewer for Windows

This fork adds a native x64 client for Windows hosts. It uses Win32, WinHTTP, GStreamer WebRTC, Direct3D 11 and WASAPI. It requires no browser engine. The original host and browser viewer remain usable independently.

## Connect

1. On the remote PC, run the Windows host built from this branch. Keep its adjacent Web directory. Use your existing Tailscale connection or Direct mode on a trusted LAN or VPN. Direct uses HTTP for signaling. Do not expose Direct to the public internet.
2. On the viewing PC, extract the entire viewer ZIP and run **TailRemote Viewer.cmd**. The launcher confines plugin lookup to the extracted folder and starts **bin\TailRemote Viewer.exe**. It does not change machine settings.
3. Paste the address copied from the host. Supported examples include https://pc.example.ts.net:7443 and http://192.168.1.10:7444. A Direct share link moves the code into the masked field. An address without a scheme uses HTTPS. Enter a separate LAN code only for Direct. Choose 30, 60, 90 or 120 fps, then connect.
4. Click inside the video for normal control. Press **F8** to capture the mouse for a game. **Esc** releases capture, then leaves fullscreen or returns keyboard focus to the controls. **F11** toggles fullscreen. These shortcuts are local. Losing focus releases held input. Capture always requires an explicit action.
5. The desktop browser has a **Game mouse** control when the host advertises support and Pointer Lock is available. A browser can refuse the request. Click the button after activating the tab. Esc exits Pointer Lock.

The current native scope covers the primary screen, H.264 SDR, optional Opus audio, keyboard, five mouse buttons and scrolling. Keep the browser available for other workflows such as file transfer, clipboard, display selection and HEVC/HDR. Hardware decoding depends on the graphics driver. The client selects a software decoder if the D3D11 decoder is unavailable. If the audio endpoint is unavailable, try reconnecting with audio disabled.

The Windows host uses standard SendInput. Games that reject synthetic input, protected desktops or elevated processes may not accept the events. Windows pointer settings can affect relative movement. No input drivers, system sensitivity edits or privilege changes are required. Rollback uses the previous host binaries and Web directory. No data migration is involved.

## Build

Use an x64 Developer PowerShell with Visual Studio 2022 Build Tools, a Windows SDK, CMake 3.24+ and Git. The host uses the existing [Windows build](../README.md). The viewer has a separate CMake target so the original host build requires no GStreamer installation.

Install the **MSVC x86_64** development package from [GStreamer](https://gstreamer.freedesktop.org/download/). Packaging targets the official [1.28.10 Windows distribution](https://gstreamer.freedesktop.org/data/pkg/windows/1.28.10/msvc/). The verified SHA-256 of gstreamer-1.0-msvc-x86_64-1.28.10.exe is 7c43ad886d746267f818e84aeaddafca1f7d41099a35ef0762b7bef181d3df11. Compare the file with its published digest before running it. The commands below assume a current-user installation.

From the repository root run

~~~powershell
$gst = Join-Path $env:LOCALAPPDATA 'Programs\gstreamer\1.0\msvc_x86_64'
$env:Path = "$gst\bin;$env:Path"
.\windows\build.ps1 -Architecture x64 -Cache .build\host-build -UnitTests
cmake -S windows/viewer -B .build/viewer -A x64 "-DGST_ROOT=$gst" -DVIEWER_TESTS=ON
cmake --build .build/viewer --config Release --parallel
.\windows\viewer\package.ps1 -Viewer '.build\viewer\Release\TailRemote Viewer.exe' -Destination '.build\viewer-portable' -GstRoot $gst
~~~

Use a fresh package destination. The test peer uses the Mbed TLS build prepared by the host build. Omit VIEWER_TESTS for a client-only build. The package script resolves DLL imports with dumpbin and stages the WebRTC, appsrc/appsink, RTP, audio and video plugins and SDK licenses. The plain EXE alone does not contain those DLLs. The resulting builds are unsigned local test builds. Check the bundled notices and source distribution requirements before publishing binaries.

## Connection and input

- **Main.cpp and Input.cpp** own the native window, DPI, focus, input state and Raw Input registration. Clicks in normal mode use coordinates fitted to the video. Game mode uses foreground WM_INPUT and never needs to recenter the cursor. The UI never stores credentials on disk.
- **Signaling.cpp** uses the in-tree HTTP client and JSON types. WinHTTP validates HTTPS and keeps cookies per connection session. The flow uses POST /api/auth when necessary, GET /api/status, POST /api/offer and DELETE /api/sessions/{id}. No additional service or relay is used.
- **Viewer.cpp** negotiates receive-only H.264 and Opus with [webrtcbin](https://gstreamer.freedesktop.org/documentation/webrtc/). Both data channels use the same WebRTC session. The starting jitter buffer is 15 ms. A two-frame queue can discard older decoded images. A stalled stream requests a keyframe after two seconds and ends the session after six seconds without another frame. A running Windows host sends still frames even on a quiet desktop. Revisit the buffer after testing packet loss, frame pacing and input-to-display latency on real hardware.
- The in-tree TailRTC engine answers offers and sends host media. It does not implement a full receiver. GStreamer adds runtime size but provides native decoding, jitter handling and RTCP feedback. A custom receiver would require implementing and validating those features separately. Revisit the choice if measured latency, supported codecs or packaging cost warrant it.

### Game input wire format

The Windows status response adds **gameInput = 1**. Older clients ignore it. Without the capability the viewer sends only the existing desktop protocol. Multi-byte fields are little-endian. A new capture uses a nonzero epoch and starts cumulative motion and sequence counters at zero.

| Tag | Size | Channel | Fields after tag |
| --- | ---: | --- | --- |
| 0x0a | 6 | input | enabled u8, epoch u32 |
| 0x0b | 17 | mouse | epoch u32, seq u32, cumulative X and Y in 32-bit two's complement |
| 0x0c | 19 | input | same snapshot as 0x0b, DOM button 0–4, down u8 |
| 0x0d | 5 | input | probe ID u32 |
| 0x17 | 5 | host reply | same probe ID |

Motion normally uses the unordered **mouse** channel with zero retransmissions. The next cumulative position recovers a missed sample. Reliable button events include a position snapshot. An idle tail sample also uses the reliable **input** channel. The receiver subtracts modulo 2³², ignores stale movement, limits a single delta to ±32767 per axis and still applies an overtaken button transition. It ignores absolute positioning during capture. Wheel frames omit coordinates. Keyboard and button transitions remain reliable. Mode exit releases the held keys and buttons. Disconnect closes the input sink.

The RTT field measures a round trip through the reliable input channel and the host's echo handler. It does not include the game's response, encoding, decoding or display latency. The probe sends no key or pointer data. Compare desktop movement, dragging, keys alone and simultaneous movement and keys under the same network and video conditions. For end-to-end latency, film the physical input, host display and viewing display together.

## Verification

The loopback test runs a mock HTTP endpoint and the real TailRTC transport compiled with a loopback-only socket. It exercises two connections in one viewer, first without game support and then with it. It checks authentication, cookie scope, both data channels, decoded video and audio, mode transitions, motion, echo and session cleanup. The peer uses a synthetic intra frame and Opus silence. It never accesses a desktop or injects real input. The test-only frame generator uses the x264 plugin in the full development SDK.

~~~powershell
node --test tests/*.test.mjs
ctest --test-dir .build/host-build/build-x64 -C Release -R '^test_(input|session_bitrate|stylus)$' --output-on-failure
ctest --test-dir .build/viewer -C Release --output-on-failure
gst-launch-1.0.exe -q videotestsrc pattern=smpte num-buffers=1 ! 'video/x-raw,format=I420,width=320,height=180,framerate=25/1' ! x264enc tune=zerolatency speed-preset=ultrafast byte-stream=true key-int-max=1 ! 'video/x-h264,stream-format=byte-stream,alignment=au,profile=constrained-baseline' ! filesink 'location=.build/test-frame.h264'
python -B tests/windows/test_native_viewer.py --peer .build/viewer/Release/viewer_loopback.exe --client .build/viewer/Release/viewer_smoke.exe --idr .build/test-frame.h264
~~~

For a two-PC check, turn through several full rotations in both directions in a window and in fullscreen. Repeat while holding a mouse button and W. Test Esc, Alt+Tab, loss of connectivity and a second connection. Verify that held inputs are released and desktop clicks correctly follow the video at non-native aspect ratios. Check a game with and without its own Raw Input option. Do not assume loopback RTT predicts game latency.
