// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/diag.h"
#include "host_thread_id.h"
#include <cstdio>
#include <mutex>
namespace nxrt {
namespace {
constexpr size_t kRing = 32;
std::mutex g_files_lock;
std::string g_files[kRing];
size_t g_files_next = 0, g_files_count = 0;

}  // namespace

void diag_note_file(const char* what, const char* path) {
    char buf[600];
    snprintf(buf, sizeof buf, "[%lu] %s %s", static_cast<unsigned long>(host_thread_id()), what ? what : "?", path ? path : "(null)");
    std::lock_guard<std::mutex> lk(g_files_lock);
    g_files[g_files_next] = buf;
    g_files_next = (g_files_next + 1) % kRing;
    if (g_files_count < kRing) g_files_count++;
}

std::vector<std::string> diag_recent_files() {
    std::lock_guard<std::mutex> lk(g_files_lock);
    std::vector<std::string> out;
    size_t start = (g_files_next + kRing - g_files_count) % kRing;
    for (size_t i = 0; i < g_files_count; i++) out.push_back(g_files[(start + i) % kRing]);
    return out;
}

void diag_clear_recent_files() {
    std::lock_guard<std::mutex> lk(g_files_lock);
    g_files_next = g_files_count = 0;
}

}  // namespace nxrt
