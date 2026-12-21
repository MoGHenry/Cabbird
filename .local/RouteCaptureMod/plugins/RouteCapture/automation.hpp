#pragma once

#include "cabbird/sdk/cpp.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>

namespace azur {

// This child is launched only by the Worker callback. The job owns descendants too.
class AutomationProcess final {
public:
    ~AutomationProcess() { Cancel(); }
    AutomationProcess() = default;
    AutomationProcess(const AutomationProcess&) = delete;
    AutomationProcess& operator=(const AutomationProcess&) = delete;

    void Cancel() noexcept {
        if (job_) { TerminateJobObject(job_, 1); CloseHandle(std::exchange(job_, nullptr)); }
        if (process_) CloseHandle(std::exchange(process_, nullptr));
    }
    bool Exited() const noexcept { return process_ && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0; }
    bool Running() const noexcept { return process_ != nullptr; }

    bool Start(std::wstring command, const std::filesystem::path& directory,
               const std::filesystem::path& log, DWORD& error) {
        Cancel();
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (!job_) { error = GetLastError(); return false; }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            error = GetLastError(); Cancel(); return false;
        }
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        const auto output = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (output == INVALID_HANDLE_VALUE) { error = GetLastError(); Cancel(); return false; }
        const auto input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      &attributes, OPEN_EXISTING, 0, nullptr);
        if (input == INVALID_HANDLE_VALUE) { error = GetLastError(); CloseHandle(output); Cancel(); return false; }
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = input;
        startup.hStdOutput = startup.hStdError = output;
        PROCESS_INFORMATION child{};
        const bool created = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, directory.c_str(), &startup, &child) != FALSE;
        error = created ? 0 : GetLastError();
        CloseHandle(input);
        CloseHandle(output);
        if (!created) { Cancel(); return false; }
        process_ = child.hProcess;
        if (!AssignProcessToJobObject(job_, process_) || ResumeThread(child.hThread) == DWORD(-1)) {
            error = GetLastError();
            TerminateProcess(process_, 1);
            CloseHandle(child.hThread);
            Cancel();
            return false;
        }
        CloseHandle(child.hThread);
        return true;
    }

private:
    HANDLE process_{}, job_{};
};

enum class AutomationState { Idle, Pending, Running, Complete, Failed, ConfigurationError };

struct AutomationResult {
    std::uint64_t revision{};
    AutomationState state{};
    std::uint32_t system_error{};
    std::string detail;
};

// Game submits intent and reads a snapshot; only Worker/Lifecycle touches processes and files.
// Host scheduler leases are drained before Stop, so no native child survives plugin unload.
class AutomationTask final {
public:
    void Bind(const CabbirdSchedulerServiceV1* scheduler, std::filesystem::path state_directory) {
        scheduler_ = scheduler;
        directory_ = std::move(state_directory);
        result_path_ = directory_ / L"automation-result.txt";
    }

    bool Request(std::string command, std::string talents) {
        std::scoped_lock guard(mutex_);
        request_ = {true, std::move(command), std::move(talents)};
        ++revision_;
        snapshot_ = {revision_, AutomationState::Pending};
        if (ScheduleLocked(0)) return true;
        snapshot_.state = AutomationState::Failed;
        return false;
    }

    void Cancel() noexcept {
        try {
            std::scoped_lock guard(mutex_);
            request_ = {};
            ++revision_;
            snapshot_ = {revision_, AutomationState::Idle};
            static_cast<void>(ScheduleLocked(0));
        } catch (...) {}
    }

    AutomationResult Snapshot() const {
        std::scoped_lock guard(mutex_);
        return snapshot_;
    }

    // Lifecycle, after the generation's Game/Worker callbacks have drained.
    // Game stop cleanup uses this before any fallible managed restoration. It only revokes
    // owned kernel handles, so quarantine cannot leave a helper controlling the window.
    void StopProcess() noexcept { process_.Cancel(); }

    void Stop() noexcept {
        StopProcess();
        std::error_code ignored;
        if (!result_path_.empty()) std::filesystem::remove(result_path_, ignored);
    }

private:
    using Clock = std::chrono::steady_clock;
    struct RequestData {
        bool start{};
        std::string command, talents;
    };

    static std::wstring Widen(std::string_view text) {
        const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                            static_cast<int>(text.size()), nullptr, 0);
        std::wstring wide(static_cast<std::size_t>(size), L'\0');
        if (size) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                    static_cast<int>(text.size()), wide.data(), size);
        return wide;
    }

    static void Replace(std::wstring& value, std::wstring_view marker, std::wstring_view replacement) {
        std::size_t at{};
        while ((at = value.find(marker, at)) != std::wstring::npos) {
            value.replace(at, marker.size(), replacement);
            at += replacement.size();
        }
    }

    bool ScheduleLocked(std::uint32_t delay) {
        if (scheduled_ || working_) return true;
        CabbirdGenerationHandleV1 handle{};
        scheduled_ = scheduler_ && cabbird::sdk::Succeeded(scheduler_->schedule(
            scheduler_->user, delay, Tick, this, &handle)) && handle.id != 0;
        return scheduled_;
    }

    void Publish(std::uint64_t revision, AutomationState state, DWORD error = 0, std::string detail = {}) {
        std::scoped_lock guard(mutex_);
        if (revision_ == revision) snapshot_ = {revision, state, error, std::move(detail)};
    }

    void Start(std::uint64_t revision, const RequestData& request) {
        process_.Cancel();
        auto command = Widen(request.command);
        if (command.find_first_not_of(L" \t\r\n") == std::wstring::npos) {
            Publish(revision, AutomationState::ConfigurationError, ERROR_INVALID_PARAMETER,
                    "An external automation command is required");
            return;
        }
        std::error_code file_error;
        std::filesystem::create_directories(directory_, file_error);
        if (file_error) { Publish(revision, AutomationState::Failed, file_error.value()); return; }
        std::filesystem::remove(result_path_, file_error);
        Replace(command, L"{result}", L"\"" + result_path_.wstring() + L"\"");
        Replace(command, L"{talents}", Widen(request.talents.empty() ? "t1,t2" : request.talents));
        if (command.find(L"--pid") == std::wstring::npos)
            command += L" --pid " + std::to_wstring(GetCurrentProcessId());
        if (command.find(L"--delay") == std::wstring::npos) command += L" --delay 3";
        DWORD error{};
        if (!process_.Start(std::move(command), directory_, directory_ / L"automation-output.log", error)) {
            Publish(revision, AutomationState::Failed, error);
            return;
        }
        started_ = Clock::now();
        Publish(revision, AutomationState::Running);
    }

    void Poll(std::uint64_t revision) {
        std::string line;
        std::ifstream stream(result_path_, std::ios::binary);
        if (stream) std::getline(stream, line);
        if (!line.empty()) {
            process_.Cancel();
            const auto state = line.starts_with("ok") ? AutomationState::Complete :
                line.starts_with("fail|config:") ? AutomationState::ConfigurationError : AutomationState::Failed;
            Publish(revision, state, 0, line);
        } else if (process_.Exited() || Clock::now() - started_ >= std::chrono::minutes(5)) {
            process_.Cancel();
            Publish(revision, AutomationState::Failed, WAIT_TIMEOUT);
        }
    }

    static void CABBIRD_CALL Tick(void* raw, CabbirdGenerationHandleV1) noexcept {
        auto& self = *static_cast<AutomationTask*>(raw);
        RequestData request;
        std::uint64_t revision{};
        try {
            {
                std::scoped_lock guard(self.mutex_);
                self.scheduled_ = false;
                self.working_ = true;
                revision = self.revision_;
                request = std::move(self.request_);
                if (self.worker_revision_ == revision) request.start = false;
            }
            if (self.worker_revision_ != revision) {
                self.worker_revision_ = revision;
                if (request.start) self.Start(revision, request);
                else self.process_.Cancel();
            } else if (self.process_.Running()) self.Poll(revision);
        } catch (...) {
            self.process_.Cancel();
            try { self.Publish(revision, AutomationState::Failed); } catch (...) {}
        }
        try {
            std::scoped_lock guard(self.mutex_);
            self.working_ = false;
            if (self.worker_revision_ != self.revision_ || self.process_.Running())
                static_cast<void>(self.ScheduleLocked(500));
        } catch (...) {}
    }

    const CabbirdSchedulerServiceV1* scheduler_{};
    std::filesystem::path directory_, result_path_;
    mutable std::mutex mutex_;
    RequestData request_;
    AutomationResult snapshot_;
    std::uint64_t revision_{}, worker_revision_{};
    bool scheduled_{}, working_{};
    AutomationProcess process_;
    Clock::time_point started_{};
};

}  // namespace azur
