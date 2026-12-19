#pragma once

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprcapture {

template <typename Manager>
inline bool sessionLocked(Manager* manager) {
    return manager && manager->isSessionLocked();
}

inline std::optional<std::string> unlockedSessionGeneration(std::string_view state, std::string_view expected = {}) {
    if (state.size() > 64 || !state.starts_with("unlocked:")) return std::nullopt;
    state.remove_prefix(9);
    if (state.empty() || state.find('\0') != std::string_view::npos || (!expected.empty() && state != expected)) return std::nullopt;
    return std::string(state);
}

// Separate compositor instances must not share helper lock state.
inline std::string sessionLockSocketPath() {
    if (const char* runtime = std::getenv("XDG_RUNTIME_DIR"); runtime && runtime[0] == '/') {
        const std::string plasmaDir = std::string(runtime) + "/plasmacapture";
        struct stat st {};
        if (lstat(plasmaDir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0077) == 0)
            return plasmaDir + "/lock.sock";
    }
    const std::string uid = std::to_string(static_cast<unsigned long long>(geteuid()));
    for (const char* base : {"/dev/shm", "/tmp"}) {
        const std::string plasmaDir = std::string(base) + "/plasmacapture-" + uid;
        struct stat st {};
        if (lstat(plasmaDir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0077) == 0)
            return plasmaDir + "/lock.sock";
    }
    return {};
}

} // namespace hyprcapture
