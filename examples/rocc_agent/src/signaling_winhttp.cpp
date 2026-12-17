#ifdef _WIN32

#include "signaling_winhttp.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace webrtc_demo {
namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

std::string FormatWinHttpError(const char* prefix, DWORD err) {
    return std::string(prefix) + " (Win32 error=" + std::to_string(err) + ")";
}

} // namespace

struct WinHttpWsClient::Impl : public std::enable_shared_from_this<WinHttpWsClient::Impl> {
    std::string host;
    int port{443};
    std::string path;
    bool use_tls{true};
    std::string origin;
    std::vector<std::pair<std::string, std::string>> headers;
    bool insecure_tls{false};

    OnOpenFn on_open;
    OnMessageFn on_message;
    OnCloseFn on_close;

    std::mutex handle_mutex;
    std::mutex send_mutex;
    bool closed{false};
    HINTERNET h_session{nullptr};
    HINTERNET h_connect{nullptr};
    HINTERNET h_websocket{nullptr};
    std::thread worker;

    void Run();
    void CloseHandles();
    void NotifyClose(int code, const std::string& reason, const std::string& error);
};

void WinHttpWsClient::Impl::CloseHandles() {
    HINTERNET ws = nullptr;
    HINTERNET conn = nullptr;
    HINTERNET sess = nullptr;
    {
        std::lock_guard<std::mutex> lock(handle_mutex);
        ws = h_websocket;
        conn = h_connect;
        sess = h_session;
        h_websocket = nullptr;
        h_connect = nullptr;
        h_session = nullptr;
    }
    if (ws) WinHttpCloseHandle(ws);
    if (conn) WinHttpCloseHandle(conn);
    if (sess) WinHttpCloseHandle(sess);
}

void WinHttpWsClient::Impl::NotifyClose(int code, const std::string& reason, const std::string& error) {
    OnCloseFn cb;
    {
        std::lock_guard<std::mutex> lock(handle_mutex);
        if (closed) return;
        closed = true;
        cb = std::move(on_close);
        on_open = nullptr;
        on_message = nullptr;
    }
    CloseHandles();
    if (cb) {
        cb(code, reason, error);
    }
}

void WinHttpWsClient::Impl::Run() {
    HINTERNET sess = WinHttpOpen(
        L"ROCCNativeWebRTC/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!sess) {
        NotifyClose(0, "", FormatWinHttpError("WinHttpOpen failed", GetLastError()));
        return;
    }

    (void)WinHttpSetTimeouts(sess, 5000, 10000, 10000, 10000);

    const std::wstring w_host = Utf8ToWide(host);
    HINTERNET conn = WinHttpConnect(sess, w_host.c_str(), static_cast<INTERNET_PORT>(port), 0);
    if (!conn) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", FormatWinHttpError("WinHttpConnect failed", err));
        return;
    }

    const std::wstring w_path = Utf8ToWide(path.empty() ? "/" : path);
    const DWORD req_flags = use_tls ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET req = WinHttpOpenRequest(
        conn,
        L"GET",
        w_path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        req_flags);
    if (!req) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", FormatWinHttpError("WinHttpOpenRequest failed", err));
        return;
    }

    if (use_tls && insecure_tls) {
        DWORD sec_flags =
            SECURITY_FLAG_IGNORE_UNKNOWN_CA |
            SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
            SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
            SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        if (!WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags, sizeof(sec_flags))) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            WinHttpCloseHandle(sess);
            NotifyClose(0, "", FormatWinHttpError("WinHttpSetOption(SECURITY_FLAGS) failed", err));
            return;
        }
    }

    if (!WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", FormatWinHttpError("WinHttpSetOption(UPGRADE_TO_WEB_SOCKET) failed", err));
        return;
    }

    auto has_crlf = [](const std::string& s) {
        return s.find('\r') != std::string::npos || s.find('\n') != std::string::npos;
    };
    std::wstring extra_headers;
    if (!origin.empty() && !has_crlf(origin)) {
        extra_headers += L"Origin: " + Utf8ToWide(origin) + L"\r\n";
    }
    for (const auto& [k, v] : headers) {
        if (!has_crlf(k) && !has_crlf(v)) {
            extra_headers += Utf8ToWide(k) + L": " + Utf8ToWide(v) + L"\r\n";
        }
    }
    if (!extra_headers.empty()) {
        if (!WinHttpAddRequestHeaders(
                req,
                extra_headers.c_str(),
                static_cast<DWORD>(extra_headers.size()),
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            WinHttpCloseHandle(sess);
            NotifyClose(0, "", FormatWinHttpError("WinHttpAddRequestHeaders failed", err));
            return;
        }
    }

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", FormatWinHttpError("WinHTTP WebSocket HTTP handshake failed", err));
        return;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (!WinHttpQueryHeaders(
            req,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code,
            &status_size,
            WINHTTP_NO_HEADER_INDEX)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", FormatWinHttpError("WinHttpQueryHeaders(STATUS_CODE) failed", err));
        return;
    }
    if (status_code != 101) {
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", "Expected HTTP 101 Switching Protocols, got HTTP " + std::to_string(status_code));
        return;
    }

    HINTERNET ws = WinHttpWebSocketCompleteUpgrade(req, 0);
    DWORD upgrade_err = GetLastError();
    WinHttpCloseHandle(req);
    if (!ws) {
        WinHttpCloseHandle(conn);
        WinHttpCloseHandle(sess);
        NotifyClose(0, "", FormatWinHttpError("WinHttpWebSocketCompleteUpgrade failed", upgrade_err));
        return;
    }

    OnOpenFn open_cb;
    {
        std::lock_guard<std::mutex> lock(handle_mutex);
        if (closed) {
            WinHttpCloseHandle(ws);
            WinHttpCloseHandle(conn);
            WinHttpCloseHandle(sess);
            return;
        }
        h_session = sess;
        h_connect = conn;
        h_websocket = ws;
        open_cb = on_open;
    }

    if (open_cb) {
        open_cb();
    }

    std::string message_acc;
    std::vector<char> chunk(32768);
    for (;;) {
        DWORD bytes_read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE buf_type{};
        DWORD err = WinHttpWebSocketReceive(
            ws,
            chunk.data(),
            static_cast<DWORD>(chunk.size()),
            &bytes_read,
            &buf_type);
        if (err != NO_ERROR) {
            NotifyClose(0, "", FormatWinHttpError("WinHttpWebSocketReceive failed", err));
            return;
        }

        if (buf_type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            USHORT close_code = 1000;
            char reason_buf[256] = {};
            DWORD reason_len = 0;
            WinHttpWebSocketQueryCloseStatus(ws, &close_code, reason_buf, sizeof(reason_buf), &reason_len);
            std::string reason_str(reason_buf, reason_len);
            NotifyClose(static_cast<int>(close_code), reason_str, "");
            return;
        }

        if (buf_type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE ||
            buf_type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
            buf_type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE ||
            buf_type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
            constexpr size_t kMaxWinHttpMessageBytes = 4 * 1024 * 1024;
            if (message_acc.size() + bytes_read > kMaxWinHttpMessageBytes) {
                NotifyClose(1009, "Message too big", "WinHTTP incoming message exceeds 4MB limit");
                return;
            }
            message_acc.append(chunk.data(), bytes_read);
            if (buf_type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                buf_type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                OnMessageFn msg_cb;
                {
                    std::lock_guard<std::mutex> lock(handle_mutex);
                    if (!closed) {
                        msg_cb = on_message;
                    }
                }
                if (msg_cb && !message_acc.empty()) {
                    msg_cb(message_acc);
                }
                message_acc.clear();
            }
        }
    }
}

WinHttpWsClient::WinHttpWsClient(std::string host,
                                 int port,
                                 std::string path,
                                 bool use_tls,
                                 std::string origin,
                                 std::vector<std::pair<std::string, std::string>> headers,
                                 bool insecure_tls,
                                 OnOpenFn on_open,
                                 OnMessageFn on_message,
                                 OnCloseFn on_close) {
    impl_ = std::make_shared<Impl>();
    impl_->host = std::move(host);
    impl_->port = port;
    impl_->path = std::move(path);
    impl_->use_tls = use_tls;
    impl_->origin = std::move(origin);
    impl_->headers = std::move(headers);
    impl_->insecure_tls = insecure_tls;
    impl_->on_open = std::move(on_open);
    impl_->on_message = std::move(on_message);
    impl_->on_close = std::move(on_close);
}

WinHttpWsClient::~WinHttpWsClient() {
    Close(1000, "Client shutdown");
    if (impl_ && impl_->worker.joinable() && impl_->worker.get_id() != std::this_thread::get_id()) {
        impl_->worker.join();
    }
}

void WinHttpWsClient::Start() {
    std::shared_ptr<Impl> keep = impl_;
    impl_->worker = std::thread([keep]() {
        keep->Run();
    });
}

void WinHttpWsClient::SendText(const std::string& text) {
    std::lock_guard<std::mutex> send_lock(impl_->send_mutex);
    HINTERNET ws = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->handle_mutex);
        if (impl_->closed || !impl_->h_websocket) return;
        ws = impl_->h_websocket;
    }

    DWORD err = WinHttpWebSocketSend(
        ws,
        WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        const_cast<char*>(text.data()),
        static_cast<DWORD>(text.size()));
    if (err != NO_ERROR) {
        impl_->NotifyClose(0, "", FormatWinHttpError("WinHttpWebSocketSend failed", err));
    }
}

void WinHttpWsClient::Close(int code, const std::string& reason) {
    HINTERNET ws = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->handle_mutex);
        if (impl_->closed) return;
        impl_->closed = true;
        impl_->on_open = nullptr;
        impl_->on_message = nullptr;
        impl_->on_close = nullptr;
        ws = impl_->h_websocket;
    }
    if (ws) {
        WinHttpWebSocketClose(
            ws,
            static_cast<USHORT>(code),
            reason.empty() ? nullptr : const_cast<char*>(reason.data()),
            static_cast<DWORD>(reason.size()));
    }
    std::lock_guard<std::mutex> send_lock(impl_->send_mutex);
    impl_->CloseHandles();
}

} // namespace webrtc_demo

#endif // _WIN32
