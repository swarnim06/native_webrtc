#pragma once

#ifdef __APPLE__

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace webrtc_demo {

class MacWssClient {
public:
    using OnOpenFn = std::function<void()>;
    using OnMessageFn = std::function<void(const std::string& message)>;
    using OnCloseFn = std::function<void(int code, const std::string& reason, const std::string& error)>;

    MacWssClient(std::string url,
                 std::string origin,
                 std::vector<std::pair<std::string, std::string>> headers,
                 bool insecure_tls,
                 OnOpenFn on_open,
                 OnMessageFn on_message,
                 OnCloseFn on_close);
    ~MacWssClient();

    void Start();
    void SendText(const std::string& text);
    void Close(int code = 1000, const std::string& reason = "");

    struct Impl;
private:
    std::shared_ptr<Impl> impl_;
};

} // namespace webrtc_demo

#endif // __APPLE__
