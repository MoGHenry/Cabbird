#pragma once

#include "cabbird/sdk/cpp.hpp"
#include <nlohmann/json.hpp>

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace azur {

inline constexpr std::size_t kServerChanKeyBytes = 128;

// The SendKey goes into the request path, so only letters and digits are taken. Empty means no push.
inline bool ServerChanKey(std::string_view key) noexcept {
    return key.size() <= kServerChanKeyBytes &&
        std::all_of(key.begin(), key.end(), [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); });
}

struct ServerChanResult {
    bool test{}, ok{};
    std::uint32_t system_error{}, http_status{};
    std::string message;  // the service's own reply message, if any
};

// Server酱 pushes: Game and Render queue a message, a Worker task sends one message at a time,
// so a stop waits for at most one request.
class ServerChan final {
public:
    void Bind(const CabbirdSchedulerServiceV1* scheduler) { scheduler_ = scheduler; }

    void Queue(std::string key, std::string title, std::string body, bool test = false) {
        std::scoped_lock guard(mutex_);
        if (pending_.size() >= kMaximumPending) return;
        pending_.push_back({std::move(key), std::move(title), std::move(body), test});
        if (test) { testing_ = true; last_test_.reset(); }
        if (!busy_) busy_ = ScheduleLocked();
    }
    std::vector<ServerChanResult> TakeResults() {
        std::scoped_lock guard(mutex_);
        return std::exchange(results_, {});
    }
    // For the test button: a test is on its way, and how the last one went.
    bool Testing() const {
        std::scoped_lock guard(mutex_);
        return testing_;
    }
    std::optional<ServerChanResult> LastTest() const {
        std::scoped_lock guard(mutex_);
        return last_test_;
    }

private:
    static constexpr std::size_t kMaximumPending = 16;
    struct Message {
        std::string key, title, body;
        bool test{};
    };
    struct HandleClose {
        void operator()(HINTERNET handle) const noexcept { WinHttpCloseHandle(handle); }
    };
    using Handle = std::unique_ptr<void, HandleClose>;

    bool ScheduleLocked() {
        CabbirdGenerationHandleV1 handle{};
        return cabbird::sdk::Succeeded(scheduler_->schedule(scheduler_->user, 0, Work, this, &handle));
    }

    static void CABBIRD_CALL Work(void* raw, CabbirdGenerationHandleV1) noexcept {
        auto& self = *static_cast<ServerChan*>(raw);
        try {
            Message message;
            {
                std::scoped_lock guard(self.mutex_);
                if (self.pending_.empty()) { self.busy_ = false; return; }
                message = std::move(self.pending_.front());
                self.pending_.pop_front();
            }
            auto result = Send(message);
            std::scoped_lock guard(self.mutex_);
            if (result.test) { self.testing_ = false; self.last_test_ = result; }
            if (self.results_.size() < kMaximumPending) self.results_.push_back(std::move(result));
            self.busy_ = !self.pending_.empty() && self.ScheduleLocked();
            if (!self.busy_) self.testing_ = false;
        } catch (...) {
            try {
                std::scoped_lock guard(self.mutex_);
                self.busy_ = self.testing_ = false;
            } catch (...) {}
        }
    }

    static std::string FormEncode(std::string_view text) {
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string out;
        for (const unsigned char ch : text) {
            if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
                out += static_cast<char>(ch);
            } else {
                out += '%';
                out += kHex[ch >> 4];
                out += kHex[ch & 15];
            }
        }
        return out;
    }

    static ServerChanResult Send(const Message& message) {
        ServerChanResult result;
        result.test = message.test;
        // Server酱³ keys (sctp<uid>t...) have a host of their own; Turbo keys go to sctapi.ftqq.com.
        std::wstring host = L"sctapi.ftqq.com";
        std::wstring path = L"/" + std::wstring(message.key.begin(), message.key.end()) + L".send";
        if (message.key.starts_with("sctp")) {
            const auto end = message.key.find('t', 4);
            const auto uid = message.key.substr(4, end == std::string::npos ? 0 : end - 4);
            if (uid.empty() || !std::all_of(uid.begin(), uid.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) {
                result.system_error = ERROR_INVALID_PARAMETER;
                return result;
            }
            host = std::wstring(uid.begin(), uid.end()) + L".push.ft07.com";
            path = L"/send" + path;
        }
        const auto fail = [&result] { result.system_error = GetLastError(); return result; };
        Handle session(WinHttpOpen(L"Cabbird", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session || !WinHttpSetTimeouts(session.get(), 5000, 5000, 10000, 10000)) return fail();
        Handle connection(WinHttpConnect(session.get(), host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0));
        if (!connection) return fail();
        Handle request(WinHttpOpenRequest(connection.get(), L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
        if (!request) return fail();
        auto body = "title=" + FormEncode(message.title) + "&desp=" + FormEncode(message.body);
        static constexpr wchar_t kHeaders[] = L"Content-Type: application/x-www-form-urlencoded\r\n";
        if (!WinHttpSendRequest(request.get(), kHeaders, static_cast<DWORD>(-1L), body.data(),
                                static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) ||
            !WinHttpReceiveResponse(request.get(), nullptr))
            return fail();
        DWORD status{}, size = sizeof(status);
        if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
            return fail();
        result.http_status = status;
        std::string reply;
        for (;;) {
            char buffer[4096];
            DWORD read{};
            if (!WinHttpReadData(request.get(), buffer, sizeof(buffer), &read)) return fail();
            if (read == 0 || reply.size() >= 64 * 1024) break;
            reply.append(buffer, read);
        }
        // The reply is {"code":0,...} when the push was accepted.
        const auto document = nlohmann::json::parse(reply, nullptr, false);
        if (document.is_object()) {
            if (const auto found = document.find("message"); found != document.end() && found->is_string())
                result.message = found->get<std::string>().substr(0, 200);
            const auto code = document.find("code");
            result.ok = status == 200 && code != document.end() && code->is_number_integer() && code->get<std::int64_t>() == 0;
        }
        return result;
    }

    const CabbirdSchedulerServiceV1* scheduler_{};
    mutable std::mutex mutex_;
    bool busy_{}, testing_{};
    std::deque<Message> pending_;
    std::vector<ServerChanResult> results_;
    std::optional<ServerChanResult> last_test_;
};

}  // namespace azur
