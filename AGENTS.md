# TailRemote fork

- Communicate with the owner in Russian. Use English for code, comments and technical documentation. Use Russian in the Windows viewer. Preserve the web viewer's localization and accessibility patterns.
- Keep the Windows viewer a separate C++20 Win32 target. The host and web viewer must build without the viewer SDK. Use the official versioned GStreamer MSVC x64 package with a verified digest.
- Preserve authentication, TLS certificate checks and the existing service boundaries. Never log credentials, cookies, local SDP, remote screen contents or keystrokes. Use synthetic data for tests.
- Keep ordinary desktop input compatible with upstream. Gate relative input on explicit user action and the host capability. Release held input and restore the local cursor on every exit. Do not change global mouse settings or install input drivers.
- Test the input sender and Windows input sink together when changing the wire format. Check both old and new peers, reordering, lost packets, focus loss and reconnect. Keep protocol changes documented in windows/viewer/README.md.
- Keep SDKs, build outputs and credentials outside tracked files. Ask before installing global tools, changing security settings or publishing artifacts.
