// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif defined(__linux__)
#include <algorithm>
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace nxrt::mem {

#ifdef __linux__
namespace detail {
// Some Linux sandboxes disable process_vm_readv even for the calling process.
// write() also checks source pages in the kernel and reports EFAULT. Keep
// each write within PIPE_BUF so that it fits in the drained, private pipe.
struct ReadPipe {
    int ends[2]{-1, -1};
    ~ReadPipe() {
        if (ends[0] != -1) { close(ends[0]); close(ends[1]); }
    }

    bool copy(char* dst, const char* src, size_t size) {
        if (ends[0] == -1 && pipe2(ends, O_CLOEXEC) == -1) return false;
        while (size) {
            const size_t chunk = std::min(size, static_cast<size_t>(PIPE_BUF));
            ssize_t n;
            do { n = write(ends[1], src, chunk); } while (n < 0 && errno == EINTR);
            if (n <= 0) return false;
            ssize_t received = 0;
            while (received < n) {
                ssize_t r = read(ends[0], dst + received, n - received);
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) {
                    close(ends[0]);
                    close(ends[1]);
                    ends[0] = ends[1] = -1;
                    return false;
                }
                received += r;
            }
            if (static_cast<size_t>(n) != chunk) return false;
            src += chunk;
            dst += chunk;
            size -= chunk;
        }
        return true;
    }
};
}  // namespace detail
#endif

// Copy from this process while another thread may unmap or reprotect the source.
inline bool read_mapped(void* dst, const void* src, size_t size) {
    if (!size) return true;
#if defined(__APPLE__)
    mach_vm_size_t copied = 0;
    return mach_vm_read_overwrite(mach_task_self(), reinterpret_cast<mach_vm_address_t>(src), size,
                                  reinterpret_cast<mach_vm_address_t>(dst), &copied) == KERN_SUCCESS && copied == size;
#elif defined(__linux__)
    thread_local bool use_pipe = false;
    if (!use_pipe) {
        iovec local{dst, size}, remote{const_cast<void*>(src), size};
        ssize_t copied;
        do {
            copied = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        } while (copied < 0 && errno == EINTR);
        if (copied >= 0) return static_cast<size_t>(copied) == size;
        if (errno != ENOSYS && errno != EPERM) return false;
        use_pipe = true;
    }
    thread_local detail::ReadPipe pipe;
    return pipe.copy(static_cast<char*>(dst), static_cast<const char*>(src), size);
#endif
}

}  // namespace nxrt::mem
