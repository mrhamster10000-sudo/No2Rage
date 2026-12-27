#include "mnm/infrastructure/instance_lock.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace mnm {
InstanceLock::~InstanceLock() {
    release();
}

void InstanceLock::release() noexcept {
#ifdef _WIN32
    if (handle_) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

InstanceLock::operator bool() const noexcept {
#ifdef _WIN32
    return handle_ != nullptr;
#else
    return fd_ >= 0;
#endif
}

bool InstanceLock::try_acquire(const std::filesystem::path& lock_file, bool& already_locked, std::string& error) {
    release();
    already_locked = false;
    error.clear();
#ifdef _WIN32
    const HANDLE handle = CreateFileW(lock_file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION) {
            already_locked = true;
            return false;
        }
        error = "cannot open lock file (Windows error " + std::to_string(code) + ")";
        return false;
    }
    handle_ = handle;
    return true;
#else
    const int fd = ::open(lock_file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        error = std::string("cannot open lock file: ") + std::strerror(errno);
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int code = errno;
        ::close(fd);
        if (code == EWOULDBLOCK || code == EAGAIN) {
            already_locked = true;
            return false;
        }
        error = std::string("cannot lock file: ") + std::strerror(code);
        return false;
    }
    fd_ = fd;
    return true;
#endif
}
}
