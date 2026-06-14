/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <esp_err.h>
#include <esp_http_server.h>

#include <string>

namespace claude {

class ClaudeCameraCapture {
public:
    static ClaudeCameraCapture& GetInstance();

    void Init();
    esp_err_t Handle(httpd_req_t* request, const std::string& command_id);

private:
    ClaudeCameraCapture() = default;
};

void init_camera_capture();

}  // namespace claude
