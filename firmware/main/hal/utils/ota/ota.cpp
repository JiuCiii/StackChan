/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "ota.h"

#include <ota.h>

extern "C" void start_ota_update(const char* url, void (*on_progress)(int progress))
{
    Ota::Upgrade(
        url,
        [on_progress](int progress, size_t) {
            if (on_progress != nullptr) {
                on_progress(progress);
            }
        },
        firmware_install::Role::AppCenter);
}
