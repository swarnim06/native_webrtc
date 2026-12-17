#ifdef __APPLE__

#include "signaling_macos.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <atomic>
#include <mutex>

namespace webrtc_demo {
struct MacWssClient::Impl : public std::enable_shared_from_this<MacWssClient::Impl> {
    std::string url;
    std::string origin;
    std::vector<std::pair<std::string, std::string>> headers;
    bool insecure_tls{false};

    OnOpenFn on_open;
    OnMessageFn on_message;
    OnCloseFn on_close;

    std::mutex mutex;
    bool closed{false};
    NSURLSession* session{nil};
    NSURLSessionWebSocketTask* task{nil};
    id delegate_obj{nil};

    void NotifyClose(int code, const std::string& reason, const std::string& error);
    void ReceiveNext();
};
} // namespace webrtc_demo

@interface RoccWsDelegate : NSObject <NSURLSessionWebSocketDelegate, NSURLSessionDelegate>
@property (nonatomic, assign) std::weak_ptr<webrtc_demo::MacWssClient::Impl> weakImpl;
@end

@implementation RoccWsDelegate

- (void)URLSession:(NSURLSession*)session
    didReceiveChallenge:(NSURLAuthenticationChallenge*)challenge
      completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential*))completionHandler {
    auto impl = self.weakImpl.lock();
    if (impl && impl->insecure_tls &&
        [challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust] &&
        challenge.protectionSpace.serverTrust != nullptr) {
        completionHandler(NSURLSessionAuthChallengeUseCredential,
                          [NSURLCredential credentialForTrust:challenge.protectionSpace.serverTrust]);
        return;
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}

- (void)URLSession:(NSURLSession*)session
       webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didOpenWithProtocol:(NSString*)protocol {
    (void)session;
    (void)webSocketTask;
    (void)protocol;
    auto impl = self.weakImpl.lock();
    if (!impl) return;
    webrtc_demo::MacWssClient::OnOpenFn open_cb;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (impl->closed) return;
        open_cb = impl->on_open;
    }
    impl->ReceiveNext();
    if (open_cb) {
        open_cb();
    }
}

- (void)URLSession:(NSURLSession*)session
       webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
              reason:(NSData*)reason {
    (void)session;
    (void)webSocketTask;
    auto impl = self.weakImpl.lock();
    if (!impl) return;
    std::string reason_str;
    if (reason && reason.length > 0) {
        NSString* s = [[NSString alloc] initWithData:reason encoding:NSUTF8StringEncoding];
        if (s) reason_str = [s UTF8String];
    }
    impl->NotifyClose(static_cast<int>(closeCode), reason_str, "");
}

- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
    (void)session;
    (void)task;
    auto impl = self.weakImpl.lock();
    if (!impl) return;
    if (error) {
        std::string err_str = [[error localizedDescription] UTF8String] ?: "NSURLSession error";
        impl->NotifyClose(0, "", err_str);
    } else {
        impl->NotifyClose(static_cast<int>(task ? 1000 : 0), "", "");
    }
}

@end

namespace webrtc_demo {

void MacWssClient::Impl::NotifyClose(int code, const std::string& reason, const std::string& error) {
    OnCloseFn cb;
    NSURLSession* sess_to_invalidate = nil;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed) return;
        closed = true;
        cb = std::move(on_close);
        on_open = nullptr;
        on_message = nullptr;
        task = nil;
        sess_to_invalidate = session;
        session = nil;
        delegate_obj = nil;
    }
    if (sess_to_invalidate) {
        [sess_to_invalidate invalidateAndCancel];
    }
    if (cb) {
        cb(code, reason, error);
    }
}

void MacWssClient::Impl::ReceiveNext() {
    NSURLSessionWebSocketTask* current_task = nil;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || !task) return;
        current_task = task;
    }
    std::weak_ptr<Impl> weak_self = weak_from_this();
    [current_task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* _Nullable message,
                                                        NSError* _Nullable error) {
        auto self = weak_self.lock();
        if (!self) return;
        if (error) {
            std::string err_str = [[error localizedDescription] UTF8String] ?: "WebSocket receive error";
            self->NotifyClose(0, "", err_str);
            return;
        }
        if (message) {
            std::string text;
            if (message.type == NSURLSessionWebSocketMessageTypeString && message.string) {
                text = [message.string UTF8String] ?: "";
            } else if (message.type == NSURLSessionWebSocketMessageTypeData && message.data) {
                text.assign(reinterpret_cast<const char*>(message.data.bytes), message.data.length);
            }
            OnMessageFn msg_cb;
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                if (!self->closed) {
                    msg_cb = self->on_message;
                }
            }
            if (msg_cb && !text.empty()) {
                msg_cb(text);
            }
        }
        self->ReceiveNext();
    }];
}

MacWssClient::MacWssClient(std::string url,
                           std::string origin,
                           std::vector<std::pair<std::string, std::string>> headers,
                           bool insecure_tls,
                           OnOpenFn on_open,
                           OnMessageFn on_message,
                           OnCloseFn on_close) {
    impl_ = std::make_shared<Impl>();
    impl_->url = std::move(url);
    impl_->origin = std::move(origin);
    impl_->headers = std::move(headers);
    impl_->insecure_tls = insecure_tls;
    impl_->on_open = std::move(on_open);
    impl_->on_message = std::move(on_message);
    impl_->on_close = std::move(on_close);
}

MacWssClient::~MacWssClient() {
    Close(1000, "Client shutdown");
}

void MacWssClient::Start() {
    @autoreleasepool {
        NSString* ns_url = [NSString stringWithUTF8String:impl_->url.c_str()];
        NSURL* url_obj = [NSURL URLWithString:ns_url];
        if (!url_obj) {
            impl_->NotifyClose(0, "", "Invalid WebSocket URL");
            return;
        }

        auto has_crlf = [](const std::string& s) {
            return s.find('\r') != std::string::npos || s.find('\n') != std::string::npos;
        };
        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:url_obj];
        if (!impl_->origin.empty() && !has_crlf(impl_->origin)) {
            NSString* orig = [NSString stringWithUTF8String:impl_->origin.c_str()];
            if (orig) [req setValue:orig forHTTPHeaderField:@"Origin"];
        }
        for (const auto& [k, v] : impl_->headers) {
            if (has_crlf(k) || has_crlf(v)) continue;
            NSString* nk = [NSString stringWithUTF8String:k.c_str()];
            NSString* nv = [NSString stringWithUTF8String:v.c_str()];
            if (nk && nv) {
                [req setValue:nv forHTTPHeaderField:nk];
            }
        }

        RoccWsDelegate* delegate = [[RoccWsDelegate alloc] init];
        delegate.weakImpl = impl_;

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        NSOperationQueue* queue = [[NSOperationQueue alloc] init];
        queue.maxConcurrentOperationCount = 1;

        NSURLSession* sess = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:queue];
        NSURLSessionWebSocketTask* ws_task = [sess webSocketTaskWithRequest:req];
        ws_task.maximumMessageSize = 1024 * 1024; // 1 MB max frame buffer

        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->closed) {
                [sess invalidateAndCancel];
                return;
            }
            impl_->delegate_obj = delegate;
            impl_->session = sess;
            impl_->task = ws_task;
        }

        [ws_task resume];
    }
}

void MacWssClient::SendText(const std::string& text) {
    NSURLSessionWebSocketTask* current_task = nil;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->closed || !impl_->task) return;
        current_task = impl_->task;
    }
    @autoreleasepool {
        NSString* s = [[NSString alloc] initWithBytes:text.data()
                                               length:text.size()
                                             encoding:NSUTF8StringEncoding];
        if (!s) return;
        NSURLSessionWebSocketMessage* msg = [[NSURLSessionWebSocketMessage alloc] initWithString:s];
        std::weak_ptr<Impl> weak_self = impl_;
        [current_task sendMessage:msg completionHandler:^(NSError* _Nullable error) {
            if (error) {
                if (auto self = weak_self.lock()) {
                    std::string err_str = [[error localizedDescription] UTF8String] ?: "WebSocket send error";
                    self->NotifyClose(0, "", err_str);
                }
            }
        }];
    }
}

void MacWssClient::Close(int code, const std::string& reason) {
    NSURLSessionWebSocketTask* task_to_close = nil;
    NSURLSession* sess_to_invalidate = nil;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->closed) return;
        impl_->closed = true;
        impl_->on_open = nullptr;
        impl_->on_message = nullptr;
        impl_->on_close = nullptr;
        task_to_close = impl_->task;
        impl_->task = nil;
        sess_to_invalidate = impl_->session;
        impl_->session = nil;
        impl_->delegate_obj = nil;
    }
    @autoreleasepool {
        if (task_to_close) {
            NSData* rdata = reason.empty()
                                ? nil
                                : [NSData dataWithBytes:reason.data() length:reason.size()];
            [task_to_close cancelWithCloseCode:static_cast<NSURLSessionWebSocketCloseCode>(code)
                                        reason:rdata];
        }
        if (sess_to_invalidate) {
            [sess_to_invalidate invalidateAndCancel];
        }
    }
}

} // namespace webrtc_demo

#endif // __APPLE__
