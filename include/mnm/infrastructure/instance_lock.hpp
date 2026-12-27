#pragma once

#include <filesystem>
#include <string>

namespace mnm {
// Cross-process exclusive lock on a file, released on destruction.
class InstanceLock {
public:
    InstanceLock() = default;
    ~InstanceLock();
    InstanceLock(const InstanceLock&) = delete;
    InstanceLock& operator=(const InstanceLock&) = delete;

    // Acquires an exclusive lock without waiting. Returns false when another
    // process holds the lock (already_locked=true) or the OS call fails.
    bool try_acquire(const std::filesystem::path& lock_file, bool& already_locked, std::string& error);
    void release() noexcept;
    explicit operator bool() const noexcept;
private:
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};
}
