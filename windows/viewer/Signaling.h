#pragma once
#include "HttpClient.h"
#include "Json.h"
#include <atomic>
#include <string>

namespace viewer {

struct Endpoint {
    std::wstring host, origin;
    uint16_t port{};
    bool secure{};
};

Endpoint parseEndpoint(const std::wstring& address);
bool splitShareLink(std::wstring& address, std::wstring& passcode);

struct Desktop {
    std::string id;
    bool gameInput{};
};

class Signaling {
public:
    explicit Signaling(const std::wstring& address);
    ~Signaling();
    Desktop login(const std::wstring& passcode, const std::atomic<bool>& cancelled);
    bool loopback() const { return endpoint_.host == L"127.0.0.1"; }
    std::string offer(const std::string& sdp, const Desktop& desktop, int fps, bool audio);

private:
    tv::JsonDoc request(const wchar_t* method, const wchar_t* path, std::string_view body = {});
    Endpoint endpoint_;
    tv::http::Session http_;
    tv::http::Connection connection_;
    std::wstring headers_, sessionPath_;
};
} // namespace viewer
