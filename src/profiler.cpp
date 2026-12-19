#include "profiler.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cm3d2::internal {
namespace {

struct StatEntry {
    std::uint64_t calls = 0;
    std::uint64_t total_ticks = 0;
    std::uint64_t max_ticks = 0;
};

struct WarpFailEntry {
    std::wstring path;
    std::string reason;
};

std::string wideToUtf8Local(const std::wstring& text) {
    if (text.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring moduleDirectory() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&moduleDirectory), &self) ||
        self == nullptr) {
        return {};
    }
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(self, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) return {};
        if (len < path.size()) {
            path.resize(len);
            break;
        }
        path.resize(path.size() * 2);
    }
    const auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    return path.substr(0, slash + 1);
}

class ProfilerState {
public:
    static ProfilerState& instance() {
        static ProfilerState state;
        return state;
    }

    bool enabled() const {
        return enabled_.load(std::memory_order_relaxed);
    }

    void recordSpan(const char* name, std::uint64_t ticks) {
        if (!enabled() || name == nullptr) return;
        const std::uint64_t now = profileNowTicks();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (first_tick_ == 0) {
                first_tick_ = now;
                next_flush_tick_.store(now + freq_ * 12ULL, std::memory_order_relaxed);
            }
            auto& entry = stats_[std::string(name)];
            ++entry.calls;
            entry.total_ticks += ticks;
            if (ticks > entry.max_ticks) entry.max_ticks = ticks;
        }
        maybeAutoFlush(now);
    }

    void recordCount(const char* name) {
        if (!enabled() || name == nullptr) return;
        const std::uint64_t now = profileNowTicks();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (first_tick_ == 0) {
                first_tick_ = now;
                next_flush_tick_.store(now + freq_ * 12ULL, std::memory_order_relaxed);
            }
            auto& entry = stats_[std::string(name)];
            ++entry.calls;
        }
        maybeAutoFlush(now);
    }

    void recordWarpFail(const std::wstring& path, const std::string& reason) {
        if (!enabled()) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (warp_failures_.size() < 512) {
            warp_failures_.push_back(WarpFailEntry{path, reason});
        }
    }

    void flush() {
        if (!enabled()) return;
        writeReport();
    }

private:
    void maybeAutoFlush(std::uint64_t now) {
        std::uint64_t due = next_flush_tick_.load(std::memory_order_relaxed);
        if (due == 0 || now < due) return;
        if (next_flush_tick_.compare_exchange_strong(due, now + freq_ * 10ULL, std::memory_order_acq_rel)) {
            writeReport();
        }
    }

    void writeReport() {
        struct Row {
            std::string name;
            StatEntry stat;
        };
        std::vector<Row> rows;
        std::vector<WarpFailEntry> warp_copy;
        std::uint64_t first_tick = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stats_.empty() && warp_failures_.empty()) return;
            first_tick = first_tick_;
            rows.reserve(stats_.size());
            for (const auto& kv : stats_) {
                rows.push_back(Row{kv.first, kv.second});
            }
            warp_copy = warp_failures_;
        }

        const std::uint64_t now = profileNowTicks();
        const double freq = freq_ > 0 ? static_cast<double>(freq_) : 1.0;
        const double elapsed_s = first_tick != 0 && now >= first_tick
            ? static_cast<double>(now - first_tick) / freq
            : 0.0;

        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
            if (a.stat.total_ticks != b.stat.total_ticks) return a.stat.total_ticks > b.stat.total_ticks;
            return a.stat.calls > b.stat.calls;
        });

        std::string report;
        report.reserve(16384);
        char line[512];
        std::snprintf(line, sizeof(line), "cm3d2_native call profile, %.1f s since the first call\r\n", elapsed_s);
        report += line;
        report += "total_ms      calls     avg_us     max_ms  export\r\n";

        for (const auto& row : rows) {
            const double total_ms = (static_cast<double>(row.stat.total_ticks) * 1000.0) / freq;
            const double avg_us = row.stat.calls > 0
                ? (static_cast<double>(row.stat.total_ticks) * 1000000.0) / (freq * static_cast<double>(row.stat.calls))
                : 0.0;
            const double max_ms = (static_cast<double>(row.stat.max_ticks) * 1000.0) / freq;
            std::snprintf(line, sizeof(line), "%8.1f %10llu %10.2f %10.2f  %s\r\n",
                          total_ms,
                          static_cast<unsigned long long>(row.stat.calls),
                          avg_us,
                          max_ms,
                          row.name.c_str());
            report += line;
        }

        if (!warp_copy.empty()) {
            report += "\r\nWarpOutcome.Failed details (";
            report += std::to_string(warp_copy.size());
            report += "):\r\n";
            for (const auto& wf : warp_copy) {
                report += "  ";
                report += wf.reason;
                report += "\t";
                report += wideToUtf8Local(wf.path);
                report += "\r\n";
            }
        }

        std::lock_guard<std::mutex> flush_lock(flush_mutex_);
        const std::wstring out_path = dll_dir_ + L"cm3d2_profile.txt";
        const std::wstring tmp_path = dll_dir_ + L"cm3d2_profile.txt.tmp";
        HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, report.data(), static_cast<DWORD>(report.size()), &written, nullptr);
            CloseHandle(h);
            MoveFileExW(tmp_path.c_str(), out_path.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    ProfilerState() {
        LARGE_INTEGER f{};
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            freq_ = static_cast<std::uint64_t>(f.QuadPart);
        }
        dll_dir_ = moduleDirectory();
        if (!dll_dir_.empty()) {
            const std::wstring flag = dll_dir_ + L"cm3d2_profile.enable";
            const DWORD attrs = GetFileAttributesW(flag.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                // No atexit here: it would run after ~ProfilerState (LIFO) on a dead object; the destructor flushes.
                enabled_.store(true, std::memory_order_relaxed);
            }
        }
    }

    ~ProfilerState() {
        flush();
    }

    std::atomic<bool> enabled_{false};
    std::atomic<std::uint64_t> next_flush_tick_{0};
    std::uint64_t freq_ = 1;
    std::wstring dll_dir_;
    std::mutex mutex_;
    std::mutex flush_mutex_;
    std::uint64_t first_tick_ = 0;
    std::unordered_map<std::string, StatEntry> stats_;
    std::vector<WarpFailEntry> warp_failures_;
};

} // namespace

bool profilerEnabled() {
    return ProfilerState::instance().enabled();
}

std::uint64_t profileNowTicks() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart);
}

void recordProfileSpan(const char* name, std::uint64_t elapsed_ticks) {
    ProfilerState::instance().recordSpan(name, elapsed_ticks);
}

void recordProfileCount(const char* name) {
    ProfilerState::instance().recordCount(name);
}

void recordWarpFailure(const std::wstring& archive_path, const std::string& reason) {
    ProfilerState::instance().recordWarpFail(archive_path, reason);
}

void flushProfilerReport() {
    ProfilerState::instance().flush();
}

} // namespace cm3d2::internal
