// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../src/services/fs_volume_host.h"
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <limits>

namespace nxrt::services::fs::volume_host {
namespace {
class HostFile final : public VFile {
public:
    HostFile(int fd, uint32_t mode) : fd_(fd), mode_(mode) {}
    ~HostFile() override { ::close(fd_); }

    uint32_t read(int64_t offset, void* dst, uint64_t size, uint64_t* got) override {
        *got = 0;
        if (offset < 0 || size > uint64_t(INT64_MAX - offset)) return rc::kOutOfRange;
        if (!(mode_ & kModeRead)) return rc::kReadNotPermitted;
        auto* data = static_cast<uint8_t*>(dst);
        while (*got < size) {
            ssize_t n = pread(fd_, data + *got, std::min<uint64_t>(size - *got, 1u << 30), offset + *got);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return rc::kGenericFailure;
            if (!n) break;
            *got += n;
        }
        return 0;
    }

    uint32_t write(int64_t offset, const void* src, uint64_t size) override {
        if (offset < 0 || size > uint64_t(INT64_MAX - offset)) return rc::kOutOfRange;
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        if (!(mode_ & kModeAppend)) {
            int64_t end = 0;
            if (get_size(&end)) return rc::kGenericFailure;
            if (uint64_t(offset) + size > uint64_t(end)) return rc::kNoAppend;
        }
        auto* data = static_cast<const uint8_t*>(src);
        while (size) {
            ssize_t n = pwrite(fd_, data, std::min<uint64_t>(size, 1u << 30), offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return rc::kGenericFailure;
            size -= n;
            data += n;
            offset += n;
        }
        return 0;
    }

    uint32_t flush() override {
        if (!(mode_ & kModeWrite)) return 0;
        int result;
        do { result = fsync(fd_); } while (result < 0 && errno == EINTR);
        return result ? rc::kGenericFailure : 0;
    }

    uint32_t get_size(int64_t* size) override {
        struct stat st;
        if (fstat(fd_, &st)) return rc::kGenericFailure;
        *size = st.st_size;
        return 0;
    }

    uint32_t set_size(int64_t size) override {
        if (size < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        int result;
        do { result = ftruncate(fd_, size); } while (result < 0 && errno == EINTR);
        return result ? rc::kGenericFailure : 0;
    }
private:
    int fd_;
    uint32_t mode_;
};
}

std::shared_ptr<VFile> open(const Path& path, uint32_t mode, bool create) {
    int flags = (mode & (kModeWrite | kModeAppend)) ? O_RDWR : O_RDONLY;
    if (create) flags |= O_CREAT | O_EXCL;
    int fd = ::open(path.c_str(), flags | O_CLOEXEC, 0666);
    return fd < 0 ? nullptr : std::make_shared<HostFile>(fd, mode);
}

uint32_t process_id() { return static_cast<uint32_t>(getpid()); }
bool pid_alive(uint32_t pid) {
    return pid && pid <= std::numeric_limits<pid_t>::max() && (kill(pid, 0) == 0 || errno == EPERM);
}

RootLock::RootLock(const std::string& root) {
    int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    int rc;
    do { rc = flock(fd, LOCK_EX); } while (rc < 0 && errno == EINTR);
    if (rc < 0) ::close(fd);
    else handle_ = fd;
}

RootLock::~RootLock() {
    if (held()) ::close(static_cast<int>(handle_));
}

bool times(const Path& path, FileTimes* out) {
    struct stat st;
    if (stat(path.c_str(), &st)) return false;
#ifdef __APPLE__
    out->created = st.st_birthtimespec.tv_sec;
#else
    out->created = 0;  // POSIX stat has no birth timestamp on Linux.
#endif
    out->modified = st.st_mtime;
    out->accessed = st.st_atime;
    out->valid = true;
    return true;
}

bool flush(const Path& path) {
    auto file = open(path, kModeWrite, false);
    return file && !file->flush();
}

bool publish_marker(const Path& journal, const Path& marker) {
    if (rename(journal.c_str(), marker.c_str())) return false;
    const auto parent = marker.has_parent_path() ? marker.parent_path() : Path(".");
    int fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    ::close(fd);
    return rc == 0;
}
}
