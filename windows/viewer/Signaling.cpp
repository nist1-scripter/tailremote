#include "Signaling.h"
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <cwctype>

namespace viewer {

Endpoint parseEndpoint(const std::wstring& address) {
    const auto url = address.find(L"://") == std::wstring::npos ? L"https://" + address : address;
    const auto invalid = L"Введите адрес из панели TailRemote или адрес хоста с портом.";
    if (address.empty() || url.size() > 2048 || url.find_first_of(L"\\?#@%") != std::wstring::npos ||
        std::any_of(url.begin(), url.end(), [](wchar_t c){ return c <= 32 || c >= 127; })) throw invalid;
    URL_COMPONENTS parts{sizeof(URL_COMPONENTS)};
    parts.dwSchemeLength = parts.dwHostNameLength = parts.dwUrlPathLength = DWORD(-1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts) ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) ||
        !parts.dwHostNameLength || !parts.nPort ||
        (parts.dwUrlPathLength && std::wstring_view(parts.lpszUrlPath, parts.dwUrlPathLength) != L"/")) throw invalid;
    Endpoint ep;
    ep.secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    ep.host.assign(parts.lpszHostName, parts.dwHostNameLength);
    auto authority = ep.host;
    if (authority.find(L':') != std::wstring::npos && !authority.starts_with(L'[')) authority = L"[" + authority + L"]";
    ep.port = parts.nPort;
    if (ep.port != (ep.secure ? 443 : 80)) authority += L":" + std::to_wstring(ep.port);
    ep.origin = (ep.secure ? L"https://" : L"http://") + authority;
    return ep;
}

// The Windows host copies /t/CODE and, for legacy Direct hosts, /?token=CODE.
// Split these before displaying the address or making any network request.
bool splitShareLink(std::wstring& address, std::wstring& passcode) {
    if (_wcsnicmp(address.c_str(), L"http://", 7) != 0) return false;
    const auto slash = address.find(L'/', 7);
    if (slash == std::wstring::npos) return false;
    auto path = std::wstring_view(address).substr(slash);
    const bool shortCode = path.starts_with(L"/t/") || path.starts_with(L"/T/");
    if (!shortCode && !path.starts_with(L"/?token=")) return false;
    const auto token = path.substr(shortCode ? 3 : 8);
    if ((shortCode && token.size() != 6) || token.empty() || token.size() > 128 ||
        token.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
            std::wstring_view::npos) return false;
    passcode.assign(token);
    SecureZeroMemory(address.data() + slash, path.size() * sizeof(wchar_t));
    address.resize(slash);
    return true;
}

Signaling::Signaling(const std::wstring& address)
    : endpoint_(parseEndpoint(address)), http_(true, 3000, 4000, 3000, 8000, L"TailRemote Viewer"),
      connection_(http_.connect(endpoint_.host.c_str(), endpoint_.port)),
      headers_(L"Origin: " + endpoint_.origin + L"\r\nContent-Type: application/json\r\n") {
    if (!connection_) throw L"Не удалось открыть соединение с хостом.";
}

tv::JsonDoc Signaling::request(const wchar_t* method, const wchar_t* path, std::string_view body) {
    tv::http::RequestOptions options;
    options.method = method;
    options.path = path;
    options.headers = headers_.c_str();
    options.body = body;
    options.secure = endpoint_.secure;
    auto response = connection_.send(options);
    if (!response.transportOk || response.truncated) {
        if (response.winHttpError == ERROR_WINHTTP_SECURE_FAILURE)
            throw L"Не удалось проверить сертификат хоста.";
        throw L"Хост недоступен. Проверьте адрес, порт и сеть.";
    }
    if (response.status == 401) throw L"Проверьте код доступа из панели хоста.";
    if (response.status == 403) throw L"Хост отклонил подключение. Проверьте права доступа.";
    if (response.status == 429) throw L"Слишком много попыток. Повторите позже.";
    if (response.status < 200 || response.status >= 300)
        throw std::wstring(L"Хост отклонил запрос, HTTP ") + std::to_wstring(response.status);
    return tv::JsonDoc::parse(response.body);
}

Desktop Signaling::login(const std::wstring& passcode, const std::atomic<bool>& cancelled) {
    if (!passcode.empty()) {
        if (passcode.size() > 128 || std::any_of(passcode.begin(), passcode.end(),
                [](wchar_t c){ return c < 33 || c > 126; })) throw L"Проверьте формат кода доступа.";
        auto auth = tv::MutJsonDoc::object();
        auth.root().set("token", std::string(passcode.begin(), passcode.end()));
        // WinHTTP keeps the cookie in this viewer session only. Never place the passcode in a URL.
        request(L"POST", L"/api/auth", auth.dump());
    }
    if (cancelled) return {};
    auto status = request(L"GET", L"/api/status");
    auto screens = status["displays"];
    Desktop desktop;
    desktop.gameInput = status.root().i32("gameInput") == 1;
    screens.forEachArray([&](tv::JsonVal screen) {
        if (desktop.id.empty() || screen.boolean("primary", false)) desktop.id = screen.str("id");
    });
    if (desktop.id.empty()) throw L"На хосте нет доступных экранов.";
    return desktop;
}

std::string Signaling::offer(const std::string& sdp, const Desktop& desktop, int fps, bool audio) {
    auto body = tv::MutJsonDoc::object();
    body.root().set("sdp", sdp).set("displayID", desktop.id).set("fps", fps)
        .set("audio", audio).set("showCursor", false).set("codec", "H264");
    auto answer = request(L"POST", L"/api/offer", body.dump());
    auto id = answer.root().str("sessionID");
    if (id.empty() || id.size() > 128 || id.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
        throw L"Некорректный идентификатор сеанса.";
    sessionPath_ = L"/api/sessions/" + std::wstring(id.begin(), id.end());
    auto remote = answer.root().str("sdp");
    if (remote.empty() || remote.find('\0') != std::string::npos) throw L"Хост не вернул параметры видео.";
    return remote;
}

Signaling::~Signaling() {
    if (!sessionPath_.empty()) {
        try { request(L"DELETE", sessionPath_.c_str()); }
        catch (...) { /* The host also expires disconnected sessions. */ }
    }
}
} // namespace viewer
