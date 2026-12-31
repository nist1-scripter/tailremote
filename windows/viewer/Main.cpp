#include "Viewer.h"
#include "Input.h"
#include "Signaling.h"
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <algorithm>
#include <memory>
#include <string>

namespace viewer {
namespace {
constexpr wchar_t windowClass[] = L"TailRemoteViewer";
constexpr wchar_t videoClass[] = L"TailRemoteVideo";
constexpr COLORREF paper = RGB(245, 247, 251), ink = RGB(23, 35, 57), muted = RGB(76, 93, 119);
constexpr COLORREF accent = RGB(34, 82, 204), screen = RGB(17, 25, 41), white = RGB(255, 255, 255);
enum Control { Address = 101, Passcode, Fps, Audio, Connect, Game, Full, AddressLabel, PassLabel, FpsLabel };

void fill(HDC dc, RECT rect, COLORREF color) {
    SetDCBrushColor(dc, color);
    FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void text(HDC dc, HFONT font, RECT rect, const wchar_t* value, COLORREF color, UINT align = DT_LEFT) {
    auto old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, value, -1, &rect, align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
}

std::wstring readText(HWND control) {
    std::wstring value(GetWindowTextLengthW(control) + 1, L'\0');
    int length = GetWindowTextW(control, value.data(), static_cast<int>(value.size()));
    value.resize(length);
    return value;
}

struct Window {
    HWND root{}, video{};
    std::unique_ptr<Viewer> session;
    Input input;
    Snapshot state{};
    UINT dpi{96};
    HFONT body{}, bold{}, caption{}, title{};
    HBRUSH background{CreateSolidBrush(paper)};
    bool full{}, closing{};
    WINDOWPLACEMENT saved{sizeof(WINDOWPLACEMENT)};
    LONG_PTR oldStyle{};
    std::wstring notice;
    ULONGLONG noticeUntil{};

    ~Window() {
        clearFonts();
        DeleteObject(background);
    }
    int px(int value) const { return MulDiv(value, int(dpi), 96); }
    HWND control(int id) const { return GetDlgItem(root, id); }
    HWND add(int id, const wchar_t* kind, const wchar_t* label, DWORD flags, DWORD ext = 0) {
        return CreateWindowExW(ext, kind, label, WS_CHILD | WS_VISIBLE | flags,
            0, 0, 1, 1, root, reinterpret_cast<HMENU>(INT_PTR(id)), GetModuleHandle(nullptr), nullptr);
    }
    void clearFonts() {
        for (auto font : {body, bold, caption, title}) if (font) DeleteObject(font);
    }
    void fonts() {
        clearFonts();
        auto make = [&](int size, int weight) {
            return CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        };
        body = make(15, FW_NORMAL);
        bold = make(15, FW_SEMIBOLD);
        caption = make(13, FW_NORMAL);
        title = make(22, FW_SEMIBOLD);
        for (int id = Address; id <= FpsLabel; ++id)
            SendMessage(control(id), WM_SETFONT, WPARAM(id >= AddressLabel ? caption : body), TRUE);
        for (int id : {Address, Passcode})
            SendMessage(control(id), EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(px(7), px(7)));
    }

    bool init() {
        dpi = GetDpiForWindow(root);
        constexpr DWORD edits = WS_TABSTOP | ES_AUTOHSCROLL;
        add(AddressLabel, L"STATIC", L"Адрес компьютера", 0);
        add(Address, L"EDIT", L"", edits, WS_EX_CLIENTEDGE);
        SendMessage(control(Address), EM_SETLIMITTEXT, 2048, 0);
        SendMessage(control(Address), EM_SETCUEBANNER, TRUE, LPARAM(L"Ссылка из TailRemote · LAN или Tailscale"));
        add(PassLabel, L"STATIC", L"Код LAN", 0);
        add(Passcode, L"EDIT", L"", edits | ES_PASSWORD, WS_EX_CLIENTEDGE);
        SendMessage(control(Passcode), EM_SETLIMITTEXT, 256, 0);
        add(FpsLabel, L"STATIC", L"Кадров/с", 0);
        add(Fps, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL);
        for (auto value : {L"30", L"60", L"90", L"120"})
            SendMessage(control(Fps), CB_ADDSTRING, 0, LPARAM(value));
        SendMessage(control(Fps), CB_SETCURSEL, 1, 0);
        add(Audio, L"BUTTON", L"Звук", WS_TABSTOP | BS_AUTOCHECKBOX);
        SendMessage(control(Audio), BM_SETCHECK, BST_CHECKED, 0);
        add(Connect, L"BUTTON", L"Подключить", WS_TABSTOP | BS_OWNERDRAW);
        add(Game, L"BUTTON", L"Игровой режим   F8", WS_TABSTOP | BS_OWNERDRAW);
        add(Full, L"BUTTON", L"Во весь экран   F11", WS_TABSTOP | BS_OWNERDRAW);
        video = CreateWindowExW(0, videoClass, L"Удалённый экран", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            0, 0, 1, 1, root, nullptr, GetModuleHandle(nullptr), this);
        if (!video) return false;
        for (int id = Address; id <= FpsLabel; ++id) if (!control(id)) return false;
        session = std::make_unique<Viewer>(root);
        input.attach(*session, video);
        fonts();
        layout();
        refresh(true);
        SetFocus(control(Address));
        return SetTimer(root, 1, 100, nullptr) != 0;
    }

    void layout() {
        if (!video || IsIconic(root)) return;
        RECT r{};
        GetClientRect(root, &r);
        const int w = r.right, h = r.bottom;
        auto place = [&](int id, int x, int y, int width, int height) {
            SetWindowPos(control(id), nullptr, x, px(y), width, px(height),
                SWP_NOZORDER | SWP_NOACTIVATE | (full ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
        };
        place(AddressLabel, px(20), 48, w - px(493), 20);
        place(Address, px(20), 71, w - px(493), 28);
        place(PassLabel, w - px(461), 48, px(134), 20);
        place(Passcode, w - px(461), 71, px(134), 28);
        place(FpsLabel, w - px(315), 48, px(74), 20);
        place(Fps, w - px(315), 72, px(74), 166);
        place(Audio, w - px(226), 70, px(68), 30);
        place(Connect, w - px(154), 67, px(134), 36);
        place(Game, w - px(376), 8, px(174), 34);
        place(Full, w - px(192), 8, px(172), 34);
        const int inset = full ? 0 : px(20);
        MoveWindow(video, inset, full ? 0 : px(116), w - 2 * inset, full ? h : h - px(162), TRUE);
        input.updateClip();
        InvalidateRect(root, nullptr, TRUE);
    }

    void fullscreen() {
        if (!full && !state.connected) return;
        full = !full;
        if (full) {
            GetWindowPlacement(root, &saved);
            oldStyle = GetWindowLongPtr(root, GWL_STYLE);
            MONITORINFO info{sizeof(MONITORINFO)};
            GetMonitorInfo(MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST), &info);
            const RECT& r = info.rcMonitor;
            SetWindowLongPtr(root, GWL_STYLE, oldStyle & ~LONG_PTR(WS_OVERLAPPEDWINDOW));
            SetWindowPos(root, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_FRAMECHANGED);
        } else {
            SetWindowLongPtr(root, GWL_STYLE, oldStyle);
            SetWindowPlacement(root, &saved);
            SetWindowPos(root, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
        layout();
        if (state.connected) SetFocus(video);
    }

    void message(const wchar_t* value) {
        notice = value;
        noticeUntil = GetTickCount64() + 4000;
        InvalidateRect(root, nullptr, FALSE);
    }

    void refresh(bool force = false) {
        auto next = session->poll();
        const bool changed = force || next.connected != state.connected || next.running != state.running ||
            next.gameInput != state.gameInput;
        const bool repaint = changed || state.status != next.status || state.width != next.width ||
            state.height != next.height || state.inputRttMs != next.inputRttMs;
        if (!next.connected || (!next.gameInput && input.gaming())) input.release();
        input.tick();
        state = std::move(next);
        if (changed) {
            if (!state.connected && full) fullscreen();
            SetWindowText(control(Connect), state.running ? L"Отключить" : L"Подключить");
            EnableWindow(control(Game), state.connected && state.gameInput);
            EnableWindow(control(Full), state.connected);
            for (int id : {Address, Passcode, Fps, Audio}) EnableWindow(control(id), !state.running);
            ShowWindow(video, state.running ? SW_SHOWNA : SW_HIDE);
            if (!state.running && GetFocus() == video) SetFocus(control(Address));
        }
        if (repaint || (!notice.empty() && GetTickCount64() >= noticeUntil)) {
            if (GetTickCount64() >= noticeUntil) notice.clear();
            InvalidateRect(root, nullptr, FALSE);
        }
    }

    void connect() {
        notice.clear();
        if (state.running) {
            input.release();
            session->disconnect();
        } else {
            auto address = readText(control(Address));
            if (address.empty()) {
                message(L"Вставьте ссылку из панели TailRemote на удалённом компьютере.");
                SetFocus(control(Address));
                return;
            }
            auto pass = readText(control(Passcode));
            SetWindowText(control(Passcode), L"");
            const int fps = _wtoi(readText(control(Fps)).c_str());
            const bool audio = SendMessage(control(Audio), BM_GETCHECK, 0, 0) == BST_CHECKED;
            session->connect(video, std::move(address), std::move(pass), fps, audio);
        }
        refresh(true);
    }

    void game() {
        if (!state.connected || !state.gameInput) return;
        if (input.gaming()) input.release();
        else {
            SetFocus(video);
            if (!input.startGame()) message(L"Не удалось захватить мышь. Верните фокус в окно и нажмите F8.");
        }
        refresh(true);
    }

    bool route(MSG& msg) {
        const bool down = msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN;
        const bool key = down || msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP;
        if (key && GetForegroundWindow() == root) {
            const bool initial = down && !(msg.lParam & (1LL << 30));
            if (msg.wParam == VK_F11 || msg.wParam == VK_F8) {
                if (initial) {
                    if (msg.wParam == VK_F11) fullscreen();
                    else game();
                }
                return true;
            }
            if (msg.wParam == VK_ESCAPE && (input.gaming() || full || GetFocus() == video)) {
                if (initial) {
                    if (input.gaming()) game();
                    else if (full) fullscreen();
                    else SetFocus(control(Connect));
                }
                return true;
            }
            if (GetFocus() == video && state.connected)
                return input.key(msg.message, msg.wParam, msg.lParam);
            if (msg.wParam == VK_RETURN && (msg.hwnd == control(Address) || msg.hwnd == control(Passcode))) {
                if (initial) connect();
                return true;
            }
        }
        if (state.connected && msg.message >= WM_MOUSEFIRST && msg.message <= WM_MOUSELAST &&
            (msg.hwnd == video || IsChild(video, msg.hwnd))) {
            POINT p = msg.pt;
            ScreenToClient(video, &p);
            input.mouse(msg.message, msg.wParam, p, state);
            return true;
        }
        return false;
    }

    void button(const DRAWITEMSTRUCT& item) {
        const bool primary = item.CtlID == Connect;
        const bool active = item.CtlID == Game && input.gaming();
        const bool disabled = item.itemState & ODS_DISABLED;
        const COLORREF bg = disabled ? RGB(232, 236, 243) :
            item.itemState & ODS_SELECTED ? RGB(26, 56, 135) :
            primary ? accent : active ? RGB(19, 117, 90) : RGB(220, 230, 250);
        const auto dc = item.hDC;
        RECT r = item.rcItem;
        fill(dc, r, paper);
        auto pen = SelectObject(dc, GetStockObject(NULL_PEN));
        auto brush = SelectObject(dc, GetStockObject(DC_BRUSH));
        SetDCBrushColor(dc, bg);
        RoundRect(dc, 0, 0, r.right, r.bottom, px(14), px(14));
        SelectObject(dc, brush);
        SelectObject(dc, pen);
        text(dc, bold, r, active ? L"Отпустить   Esc" : readText(item.hwndItem).c_str(),
            disabled ? muted : primary || active || (item.itemState & ODS_SELECTED) ? white : ink, DT_CENTER);
        if (item.itemState & ODS_FOCUS) {
            InflateRect(&r, -px(4), -px(4));
            DrawFocusRect(dc, &r);
        }
    }

    void paint(HDC print = nullptr) {
        PAINTSTRUCT ps{};
        HDC dc = print ? print : BeginPaint(root, &ps);
        RECT r{};
        GetClientRect(root, &r);
        const int w = r.right, h = r.bottom;
        fill(dc, r, paper);
        text(dc, title, {px(20), 0, px(175), px(49)}, L"TailRemote", ink);
        text(dc, body, {px(157), 0, w - px(390), px(49)}, L"Удалённый экран", muted);
        if (!state.running) {
            RECT area{px(20), px(116), w - px(20), h - px(46)};
            fill(dc, area, screen);
            const int mid = (area.top + area.bottom) / 2;
            const int x = w / 2;
            fill(dc, {x - px(30), mid - px(61), x + px(30), mid - px(23)}, RGB(138, 174, 255));
            fill(dc, {x - px(27), mid - px(58), x + px(27), mid - px(26)}, screen);
            fill(dc, {x - px(10), mid - px(19), x + px(10), mid - px(16)}, RGB(138, 174, 255));
            text(dc, title, {0, mid, w, mid + px(34)}, L"Подключитесь к компьютеру", white, DT_CENTER);
            text(dc, body, {0, mid + px(39), w, mid + px(67)},
                L"Скопируйте адрес из панели TailRemote и вставьте его в поле выше.", RGB(188, 202, 229), DT_CENTER);
        }
        std::wstring metrics;
        if (state.connected) {
            if (state.width > 0 && state.height > 0)
                metrics = std::to_wstring(state.width) + L" × " + std::to_wstring(state.height);
            if (state.inputRttMs >= 0)
                metrics += state.inputRttMs == 0 ? L"     RTT < 1 мс" : L"     RTT " + std::to_wstring(state.inputRttMs) + L" мс";
        }
        std::wstring status = !notice.empty() ? notice : input.gaming() ? L"Мышь захвачена. Esc — отпустить" :
            state.connected && !state.gameInput ? L"Подключено. Хост не поддерживает игровой режим" :
            state.connected && GetFocus() != video ? L"Нажмите на экран, чтобы управлять компьютером" :
            state.connected ? L"Управление активно. Esc — вернуть фокус" : state.status;
        if (status.empty()) status = L"Ожидание подключения";
        text(dc, body, {px(20), h - px(46), w - px(metrics.empty() ? 20 : 256), h}, status.c_str(), ink);
        text(dc, body, {w - px(250), h - px(46), w - px(20), h}, metrics.c_str(), muted, DT_RIGHT);
        if (!print) EndPaint(root, &ps);
    }
};

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCT*>(lp);
        auto* app = static_cast<Window*>(create->lpCreateParams);
        SetWindowLongPtr(hwnd, GWLP_USERDATA, LONG_PTR(app));
        if (!create->hwndParent) app->root = hwnd;
    }
    auto* app = reinterpret_cast<Window*>(GetWindowLongPtr(hwnd, GWLP_USERDATA));
    if (!app) return DefWindowProc(hwnd, msg, wp, lp);
    if (hwnd != app->root) {
        switch (msg) {
        case WM_INPUT:
            if (GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT && app->state.connected)
                app->input.raw(reinterpret_cast<HRAWINPUT>(lp));
            break; // DefWindowProc owns foreground raw-input cleanup.
        case WM_SETCURSOR:
            if (app->input.gaming()) { SetCursor(nullptr); return TRUE; }
            break;
        case WM_CAPTURECHANGED:
            app->input.captureLost();
            break;
        case WM_KILLFOCUS: case WM_CANCELMODE:
            app->input.release();
            InvalidateRect(app->control(Game), nullptr, TRUE);
            [[fallthrough]];
        case WM_SETFOCUS:
            InvalidateRect(app->root, nullptr, FALSE);
            break;
        }
        return DefWindowProc(hwnd, msg, wp, lp);
    }
    switch (msg) {
    case WM_CREATE: return app->init() ? 0 : -1;
    case WM_GETMINMAXINFO: {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
        limits->ptMinTrackSize = {app->px(790), app->px(435)};
        return 0;
    }
    case WM_DPICHANGED: {
        app->dpi = HIWORD(wp);
        app->fonts();
        auto* rect = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd, nullptr, rect->left, rect->top, rect->right - rect->left,
            rect->bottom - rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
        app->layout();
        return 0;
    }
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) app->input.release();
        else app->layout();
        return 0;
    case WM_MOVE: app->input.updateClip(); return 0;
    case WM_ACTIVATEAPP:
        if (!wp) app->input.release();
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == Address && HIWORD(wp) == EN_CHANGE) {
            auto address = readText(app->control(Address));
            std::wstring token;
            if (splitShareLink(address, token)) {
                SetWindowText(app->control(Address), address.c_str());
                SetWindowText(app->control(Passcode), token.c_str());
                SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
            } else if (app->control(Passcode)) {
                // Never carry a previous host's code over to a different address.
                SetWindowText(app->control(Passcode), L"");
            }
        }
        if (HIWORD(wp) == BN_CLICKED) {
            if (LOWORD(wp) == Connect) app->connect();
            if (LOWORD(wp) == Game) app->game();
            if (LOWORD(wp) == Full) app->fullscreen();
        }
        return 0;
    case WM_TIMER:
        if (wp == 1 && app->session) {
            app->refresh();
            if (app->closing && !app->state.running) PostMessage(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    case WM_CTLCOLORBTN: case WM_CTLCOLORSTATIC:
        SetTextColor(HDC(wp), muted);
        SetBkColor(HDC(wp), paper);
        return LRESULT(app->background);
    case WM_DRAWITEM:
        app->button(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_ERASEBKGND: return TRUE;
    case WM_PAINT: app->paint(); return 0;
    case WM_PRINTCLIENT: app->paint(HDC(wp)); return 0;
    case WM_CLOSE:
        app->input.release();
        if (app->session->poll().running) {
            // D3D11 may send messages to the video window during teardown.
            app->closing = true;
            app->session->disconnect();
            EnableWindow(hwnd, FALSE);
            return 0;
        }
        KillTimer(hwnd, 1);
        app->session.reset(); // Tear down rendering while the video HWND is still valid.
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}
} // namespace
} // namespace viewer

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    using namespace viewer;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX init{sizeof(init), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&init);
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpfnWndProc = proc;
    cls.hCursor = LoadCursor(nullptr, IDC_ARROW);
    cls.hIcon = LoadIcon(instance, MAKEINTRESOURCE(101));
    if (!cls.hIcon) cls.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    cls.lpszClassName = windowClass;
    if (!RegisterClassW(&cls)) return 1;
    cls.lpszClassName = videoClass;
    cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    if (!RegisterClassW(&cls)) return 1;
    Window app;
    app.dpi = GetDpiForSystem();
    RECT work{};
    SystemParametersInfo(SPI_GETWORKAREA, 0, &work, 0);
    HWND hwnd = CreateWindowExW(0, windowClass, L"TailRemote · Удалённый экран",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
        std::min<int>(app.px(1160), work.right - work.left),
        std::min<int>(app.px(828), work.bottom - work.top), nullptr, nullptr, instance, &app);
    if (!hwnd) return 1;
    COLORREF color = paper;
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &color, sizeof(color));
    ShowWindow(hwnd, show);
    SetFocus(app.control(Address));
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (app.route(msg)) continue;
        if (GetFocus() != app.video && IsDialogMessageW(hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return int(msg.wParam);
}
