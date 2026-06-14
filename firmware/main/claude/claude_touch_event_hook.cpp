/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "claude_touch_event_hook.h"

#include "hal/hal.h"

#include <atomic>

namespace claude {
namespace {

std::atomic<bool> hook_enabled{false};
std::atomic<TouchEventSink> event_sink{nullptr};

bool convert_event(HeadPetGesture gesture, TouchEvent& event)
{
    switch (gesture) {
        case HeadPetGesture::Press:
            event = TouchEvent::Press;
            return true;
        case HeadPetGesture::Release:
            event = TouchEvent::Release;
            return true;
        case HeadPetGesture::SwipeForward:
            event = TouchEvent::SwipeForward;
            return true;
        case HeadPetGesture::SwipeBackward:
            event = TouchEvent::SwipeBackward;
            return true;
        case HeadPetGesture::None:
            return false;
    }
    return false;
}

}  // namespace

void init_touch_event_hook()
{
    static const size_t connection = GetHAL().onHeadPetGesture.connect([](HeadPetGesture gesture) {
        if (!hook_enabled.load(std::memory_order_relaxed)) {
            return;
        }

        const TouchEventSink sink = event_sink.load(std::memory_order_acquire);
        if (sink == nullptr) {
            return;
        }

        TouchEvent event = TouchEvent::Press;
        if (convert_event(gesture, event)) {
            sink(event);
        }
    });
    (void)connection;
}

void set_touch_event_hook_enabled(bool enabled)
{
    hook_enabled.store(enabled, std::memory_order_release);
}

void set_touch_event_sink(TouchEventSink sink)
{
    event_sink.store(sink, std::memory_order_release);
}

}  // namespace claude
