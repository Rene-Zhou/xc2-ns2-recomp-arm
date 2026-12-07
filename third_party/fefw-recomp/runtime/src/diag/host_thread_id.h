// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace nxrt {
inline uint64_t host_thread_id() {
#ifdef _WIN32
    return GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t id;
    pthread_threadid_np(nullptr, &id);
    return id;
#else
    return static_cast<uint64_t>(syscall(SYS_gettid));
#endif
}
}
