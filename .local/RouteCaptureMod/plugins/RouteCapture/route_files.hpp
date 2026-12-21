#pragma once

#include "cabbird/sdk/cpp.hpp"
#include <nlohmann/json.hpp>

#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace azur {

struct RouteFileResult {
    bool importing{};
    std::uint32_t code{};
    std::string document;
    std::string filename;
    std::optional<nlohmann::json> parsed;
};

// Route exchange uses host atomic storage from Worker; configuration remains the live source.
class RouteFiles final {
public:
    void Bind(const CabbirdStorageServiceV1* storage, const CabbirdSchedulerServiceV1* scheduler) {
        storage_ = storage;
        scheduler_ = scheduler;
    }
    bool Queue(bool importing, std::string document = {}, std::string filename = "spot-points-export.json") {
        std::scoped_lock guard(mutex_);
        if (busy_) return false;
        result_.reset();
        importing_ = importing;
        document_ = std::move(document);
        filename_ = std::move(filename);
        CabbirdGenerationHandleV1 handle{};
        busy_ = cabbird::sdk::Succeeded(scheduler_->schedule(scheduler_->user, 0, Work, this, &handle));
        return busy_;
    }
    std::optional<RouteFileResult> Take() {
        std::scoped_lock guard(mutex_);
        return std::exchange(result_, {});
    }
    bool Busy() const {
        std::scoped_lock guard(mutex_);
        return busy_;
    }

private:
    static void CABBIRD_CALL Work(void* raw, CabbirdGenerationHandleV1) noexcept {
        auto& self = *static_cast<RouteFiles*>(raw);
        RouteFileResult result;
        try {
            {
                std::scoped_lock guard(self.mutex_);
                result.importing = self.importing_;
                result.document = std::move(self.document_);
                result.filename = self.filename_;
            }
            const auto path = cabbird::sdk::StringView(result.filename);
            if (result.importing) {
                std::size_t size{};
                auto status = self.storage_->read(self.storage_->user, path, {nullptr, 0}, &size);
                if ((cabbird::sdk::Succeeded(status) || status.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) &&
                    size > 0 && size <= 1024 * 1024) {
                    result.document.resize(size);
                    status = self.storage_->read(self.storage_->user, path,
                        {reinterpret_cast<std::uint8_t*>(result.document.data()), result.document.size()}, &size);
                    if (cabbird::sdk::Succeeded(status)) result.document.resize(size);
                } else if (cabbird::sdk::Succeeded(status)) {
                    status.code = CABBIRD_STATUS_V1_INVALID_ARGUMENT;
                }
                result.code = status.code;
                if (cabbird::sdk::Succeeded(status)) {
                    result.parsed = nlohmann::json::parse(result.document);
                    result.document.clear();
                }
            } else {
                result.code = self.storage_->write_atomic(self.storage_->user, path,
                    {reinterpret_cast<const std::uint8_t*>(result.document.data()), result.document.size()}).code;
            }
        } catch (...) { result.code = CABBIRD_STATUS_V1_FAILED; }
        try {
            std::scoped_lock guard(self.mutex_);
            self.result_ = std::move(result);
            self.busy_ = false;
        } catch (...) {}
    }
    const CabbirdStorageServiceV1* storage_{};
    const CabbirdSchedulerServiceV1* scheduler_{};
    mutable std::mutex mutex_;
    bool busy_{}, importing_{};
    std::string document_, filename_;
    std::optional<RouteFileResult> result_;
};

}  // namespace azur
