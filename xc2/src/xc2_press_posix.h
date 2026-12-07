// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "nxrt/input_source.h"
#include "nxrt/log.h"
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace xc2::play_posix {
namespace press {
struct Control {
    const char* name;
    uint64_t button = 0;
    nxrt::hid::StickValue left{}, right{};
    SDL_EventType event = SDL_EVENT_FIRST;
};

inline constexpr Control controls[] = {
    {"A", nxrt::hid::btn(nxrt::hid::kBtnA)}, {"B", nxrt::hid::btn(nxrt::hid::kBtnB)},
    {"X", nxrt::hid::btn(nxrt::hid::kBtnX)}, {"Y", nxrt::hid::btn(nxrt::hid::kBtnY)},
    {"PLUS", nxrt::hid::btn(nxrt::hid::kBtnPlus)}, {"MINUS", nxrt::hid::btn(nxrt::hid::kBtnMinus)},
    {"L", nxrt::hid::btn(nxrt::hid::kBtnL)}, {"R", nxrt::hid::btn(nxrt::hid::kBtnR)},
    {"ZL", nxrt::hid::btn(nxrt::hid::kBtnZL)}, {"ZR", nxrt::hid::btn(nxrt::hid::kBtnZR)},
    {"DPU", nxrt::hid::btn(nxrt::hid::kBtnUp)}, {"DPD", nxrt::hid::btn(nxrt::hid::kBtnDown)},
    {"DPL", nxrt::hid::btn(nxrt::hid::kBtnLeft)}, {"DPR", nxrt::hid::btn(nxrt::hid::kBtnRight)},
    {"LS", nxrt::hid::btn(nxrt::hid::kBtnStickL)}, {"LSTICK", nxrt::hid::btn(nxrt::hid::kBtnStickL)},
    {"RS", nxrt::hid::btn(nxrt::hid::kBtnStickR)}, {"RSTICK", nxrt::hid::btn(nxrt::hid::kBtnStickR)},
    {"LSU", 0, {0, 32767}}, {"LSD", 0, {0, -32767}}, {"LSL", 0, {-32767, 0}}, {"LSR", 0, {32767, 0}},
    {"RSU", 0, {}, {0, 32767}}, {"RSD", 0, {}, {0, -32767}}, {"RSL", 0, {}, {-32767, 0}}, {"RSR", 0, {}, {32767, 0}},
    {"F1", 0, {}, {}, SDL_EVENT_KEY_DOWN}, {"QUIT", 0, {}, {}, SDL_EVENT_QUIT},
};

using Clock = std::chrono::steady_clock;
using Seconds = std::chrono::duration<double>;
struct Edge {
    Clock::duration at;
    const Control* control;
    size_t id;
    bool release;
};

inline bool read_number(const char*& cursor, double& value) {
    if (!(*cursor >= '0' && *cursor <= '9') && *cursor != '.') return false;
    char* end;
    value = std::strtod(cursor, &end);
    if (end == cursor || !std::isfinite(value)) return false;
    cursor = end;
    return true;
}

inline std::vector<Edge> parse(std::string_view spec) {
    std::vector<Edge> edges;
    constexpr auto separators = ",; \t\r\n\v\f";
    const double max_seconds = Seconds(Clock::time_point::max() - Clock::now()).count();
    for (size_t i = spec.find_first_not_of(separators); i != spec.npos; i = spec.find_first_not_of(separators, i)) {
        const size_t end = spec.find_first_of(separators, i);
        const std::string item(spec.substr(i, end - i));
        i += item.size();
        const size_t at = item.find_first_of("@#");
        if (at == item.npos) continue;
        std::string name = item.substr(0, at);
        for (char& c : name) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        const auto* control = std::find_if(std::begin(controls), std::end(controls),
                                           [&](const Control& c) { return name == c.name; });
        if (control == std::end(controls)) continue;

        const char* cursor = item.c_str() + at + 1;
        double when, hold = 0.12;
        if (!read_number(cursor, when)) continue;
        if (*cursor == '+') {
            ++cursor;
            if (!read_number(cursor, hold)) continue;
        }
        if (*cursor) continue;
        if (item[at] == '#') when /= 60.0;
        if (when + hold >= max_seconds) continue;
        edges.push_back({std::chrono::duration_cast<Clock::duration>(Seconds(when)), control, i, false});
        if (control->event == SDL_EVENT_FIRST)
            edges.push_back({std::chrono::duration_cast<Clock::duration>(Seconds(when + hold)), control, i, true});
    }
    std::stable_sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.at < b.at; });
    return edges;
}

inline void push_event(SDL_EventType type) {
    SDL_Event event{};
    event.type = type;
    if (type == SDL_EVENT_KEY_DOWN || type == SDL_EVENT_KEY_UP) {
        event.key.scancode = SDL_SCANCODE_F1;
        event.key.key = SDLK_F1;
        event.key.down = type == SDL_EVENT_KEY_DOWN;
    }
    if (!SDL_PushEvent(&event)) NXLOG_W("input", "SDL_PushEvent failed: %s", SDL_GetError());
}
}  // namespace press

class ScriptedInput {
public:
    explicit ScriptedInput(const char* spec) {
        if (!spec || !*spec) return;
        const auto start = press::Clock::now();
        auto edges = press::parse(spec);
        NXLOG_I("input", "scripted input armed: %s", spec);
        if (edges.empty()) return;
        worker_ = std::thread([this, edges = std::move(edges), start] {
            for (const auto& edge : edges) {
                {
                    std::unique_lock lock(mutex_);
                    if (wake_.wait_until(lock, start + edge.at, [this] { return stopped_; })) return;
                    if (edge.release)
                        std::erase_if(active_, [&](const auto& held) { return held.id == edge.id; });
                    else if (edge.control->event == SDL_EVENT_FIRST)
                        active_.push_back(edge);
                }
                const auto event = edge.control->event;
                if (event != SDL_EVENT_FIRST) press::push_event(event);
                if (event == SDL_EVENT_KEY_DOWN) press::push_event(SDL_EVENT_KEY_UP);
                NXLOG_I("input", "%s %s at %.3fs", edge.control->name, edge.release ? "released" : "fired",
                        press::Seconds(edge.at).count());
            }
        });
    }
    ~ScriptedInput() { stop(); }

    void stop() {
        if (!worker_.joinable()) return;
        {
            std::lock_guard lock(mutex_);
            stopped_ = true;
            active_.clear();
        }
        wake_.notify_one();
        worker_.join();
    }

    void merge(nxrt::hid::NpadInput& pad) const {
        std::lock_guard lock(mutex_);
        // Later holds win on the same axis. Releasing one restores the remaining scripted or live input.
        for (const auto& held : active_) {
            const auto& c = *held.control;
            pad.buttons |= c.button;
            if (c.left.x) pad.left.x = c.left.x;
            if (c.left.y) pad.left.y = c.left.y;
            if (c.right.x) pad.right.x = c.right.x;
            if (c.right.y) pad.right.y = c.right.y;
        }
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stopped_ = false;
    std::vector<press::Edge> active_;
    std::thread worker_;
};
}  // namespace xc2::play_posix
