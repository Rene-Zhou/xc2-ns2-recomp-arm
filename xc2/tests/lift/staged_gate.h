// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gfx/nvn_app.h"
#include <chrono>
#include <thread>

namespace staged_test {
using namespace nxrt;
using namespace std::chrono_literals;

// A queue dependency the test releases explicitly. This keeps both snapshots
// live even on a driver fast enough to complete every draw between host calls.
struct QueueGate {
    gfx::Device& dev;
    VkSemaphore sem{};
    bool pending = false;

    bool close() {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        if (vkCreateSemaphore(dev.device(), &ci, nullptr, &sem) != VK_SUCCESS) return false;
        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wait.semaphore = sem;
        wait.value = 1;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submit.waitSemaphoreInfoCount = 1;
        submit.pWaitSemaphoreInfos = &wait;
        std::lock_guard lock(dev.queue_mutex());
        pending = vkQueueSubmit2(dev.queue(), 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS;
        return pending;
    }
    void open() {
        if (!pending) return;
        VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        signal.semaphore = sem;
        signal.value = 1;
        CHECK(vkSignalSemaphore(dev.device(), &signal) == VK_SUCCESS);
        pending = false;
    }
    ~QueueGate() {
        open();
        dev.wait_idle();
        if (sem) vkDestroySemaphore(dev.device(), sem, nullptr);
    }
};

inline bool until(auto predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    return predicate();
}
} // namespace staged_test
