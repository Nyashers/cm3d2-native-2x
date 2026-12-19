#pragma once

#include <cstdint>
#include <string>

namespace cm3d2::internal {

#ifdef CM3D2_ENABLE_PROFILER

bool profilerEnabled();
std::uint64_t profileNowTicks();
void recordProfileSpan(const char* name, std::uint64_t elapsed_ticks);
void recordProfileCount(const char* name);
void recordWarpFailure(const std::wstring& archive_path, const std::string& reason);
void flushProfilerReport();

class ProfileScope {
public:
    explicit ProfileScope(const char* name)
        : name_(name), enabled_(profilerEnabled()), start_(enabled_ ? profileNowTicks() : 0) {}

    ~ProfileScope() {
        if (enabled_) {
            recordProfileSpan(name_, profileNowTicks() - start_);
        }
    }

    ProfileScope(const ProfileScope&) = delete;
    ProfileScope& operator=(const ProfileScope&) = delete;

private:
    const char* name_;
    bool enabled_;
    std::uint64_t start_;
};

#else

inline bool profilerEnabled() { return false; }
inline std::uint64_t profileNowTicks() { return 0; }
inline void recordProfileSpan(const char*, std::uint64_t) {}
inline void recordProfileCount(const char*) {}
inline void recordWarpFailure(const std::wstring&, const std::string&) {}
inline void flushProfilerReport() {}

class ProfileScope {
public:
    explicit ProfileScope(const char*) {}
    ProfileScope(const ProfileScope&) = delete;
    ProfileScope& operator=(const ProfileScope&) = delete;
};

#endif

} // namespace cm3d2::internal
