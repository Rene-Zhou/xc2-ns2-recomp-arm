// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "fs_volume.h"
#include <filesystem>

namespace nxrt::services::fs::volume_host {
using Path = std::filesystem::path;

class RootLock {
public:
    explicit RootLock(const std::string& root);
    ~RootLock();
    RootLock(const RootLock&) = delete;
    RootLock& operator=(const RootLock&) = delete;
    bool held() const { return handle_ != -1; }
private:
    intptr_t handle_ = -1;
};

uint32_t process_id();
bool pid_alive(uint32_t pid);
std::shared_ptr<VFile> open(const Path& path, uint32_t mode, bool create);
bool times(const Path& path, FileTimes* times);
bool flush(const Path& path);
bool publish_marker(const Path& journal, const Path& marker);
}
