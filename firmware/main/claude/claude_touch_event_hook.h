/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>

namespace claude {

enum class TouchEvent : uint8_t {
    Press,
    Release,
    SwipeForward,
    SwipeBackward,
};

using TouchEventSink = void (*)(TouchEvent event);

void init_touch_event_hook();
void set_touch_event_hook_enabled(bool enabled);
void set_touch_event_sink(TouchEventSink sink);

}  // namespace claude
