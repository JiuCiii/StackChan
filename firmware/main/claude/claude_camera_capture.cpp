/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "claude_camera_capture.h"

#include "claude_command_arbiter.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <hal/board/hal_bridge.h>
#include <image_to_jpeg.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace claude {
namespace {

constexpr char kTag[] = "ClaudeCamera";
constexpr int64_t kCaptureTimeoutUs = 15LL * 1000 * 1000;
constexpr TickType_t kCaptureTimeoutTicks = pdMS_TO_TICKS(kCaptureTimeoutUs / 1000);
constexpr size_t kMaxJpegResponseBytes = 256 * 1024;
constexpr uint8_t kJpegQuality = 80;

enum class CaptureResult : uint8_t {
    None,
    CaptureFailed,
    FrameInvalid,
    EncodeFailed,
    ResponseTooLarge,
    Success,
};

struct CameraWorkerState {
    std::mutex mutex;
    TaskHandle_t task = nullptr;
    SemaphoreHandle_t done = nullptr;
    bool request_pending = false;
    bool capture_finished = false;
    bool abandoned = false;
    CaptureResult result = CaptureResult::None;
    uint8_t* jpeg_data = nullptr;
    size_t jpeg_size = 0;
};

CameraWorkerState& worker_state()
{
    static CameraWorkerState state;
    return state;
}

esp_err_t send_error(httpd_req_t* request, const std::string& command_id, const char* error_code,
                     const char* status)
{
    char response[224];
    const int length =
        std::snprintf(response, sizeof(response),
                      "{\"command_id\":\"%s\",\"final_state\":\"error\",\"error_code\":\"%s\"}",
                      command_id.c_str(), error_code);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_status(request, status);
    return httpd_resp_send(request, response, std::max(length, 0));
}

const char* capture_error(CaptureResult result)
{
    switch (result) {
        case CaptureResult::CaptureFailed:
            return "camera_capture_failed";
        case CaptureResult::FrameInvalid:
            return "camera_frame_invalid";
        case CaptureResult::ResponseTooLarge:
            return "camera_response_too_large";
        case CaptureResult::EncodeFailed:
        default:
            return "jpeg_encode_failed";
    }
}

void camera_worker(void*)
{
    auto& state = worker_state();
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        StackChanCamera* camera = hal_bridge::board_get_camera();
        CaptureResult result = CaptureResult::CaptureFailed;
        uint8_t* jpeg_data = nullptr;
        size_t jpeg_size = 0;
        if (camera != nullptr) {
            if (!camera->CaptureJpeg(kJpegQuality, &jpeg_data, &jpeg_size)) {
                result = CaptureResult::EncodeFailed;
            } else if (jpeg_data == nullptr || jpeg_size == 0) {
                result = CaptureResult::FrameInvalid;
            } else if (jpeg_size > kMaxJpegResponseBytes) {
                result = CaptureResult::ResponseTooLarge;
            } else {
                result = CaptureResult::Success;
            }
        }
        bool release_ownership = false;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.result = result;
            state.jpeg_data = jpeg_data;
            state.jpeg_size = jpeg_size;
            state.capture_finished = true;
            state.request_pending = false;
            release_ownership = state.abandoned;
            if (release_ownership || result != CaptureResult::Success) {
                free(state.jpeg_data);
                state.jpeg_data = nullptr;
                state.jpeg_size = 0;
            }
        }
        xSemaphoreGive(state.done);
        if (release_ownership) {
            ClaudeCommandArbiter::GetInstance().ReleaseClaudeCamera();
        }
    }
}

}  // namespace

ClaudeCameraCapture& ClaudeCameraCapture::GetInstance()
{
    static ClaudeCameraCapture instance;
    return instance;
}

void ClaudeCameraCapture::Init()
{
    auto& state = worker_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.task != nullptr) {
        return;
    }
    if (state.done == nullptr) {
        state.done = xSemaphoreCreateBinary();
    }
    if (state.done == nullptr ||
        xTaskCreatePinnedToCoreWithCaps(camera_worker, "claude_camera", 4096, nullptr, 1,
                                        &state.task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        state.task = nullptr;
        ESP_LOGE(kTag, "Camera worker unavailable");
        return;
    }
    ESP_LOGI(kTag, "Single-flight camera worker ready");
}

esp_err_t ClaudeCameraCapture::Handle(httpd_req_t* request, const std::string& command_id)
{
    auto& state = worker_state();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.task == nullptr || state.done == nullptr || state.request_pending) {
            ClaudeCommandArbiter::GetInstance().ReleaseClaudeCamera();
            return send_error(request, command_id, "camera_unavailable", "503 Service Unavailable");
        }
        while (xSemaphoreTake(state.done, 0) == pdTRUE) {
        }
        state.request_pending = true;
        state.capture_finished = false;
        state.abandoned = false;
        state.result = CaptureResult::None;
        state.jpeg_data = nullptr;
        state.jpeg_size = 0;
    }

    xTaskNotifyGive(state.task);
    bool capture_finished = xSemaphoreTake(state.done, kCaptureTimeoutTicks) == pdTRUE;
    CaptureResult result = CaptureResult::None;
    uint8_t* jpeg_data = nullptr;
    size_t jpeg_size = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        capture_finished = capture_finished || state.capture_finished;
        if (!capture_finished) {
            state.abandoned = true;
        } else {
            result = state.result;
            jpeg_data = state.jpeg_data;
            jpeg_size = state.jpeg_size;
            state.jpeg_data = nullptr;
            state.jpeg_size = 0;
        }
    }
    if (!capture_finished) {
        ESP_LOGW(kTag, "Capture timed out: id=%s", command_id.c_str());
        return send_error(request, command_id, "camera_timeout", "504 Gateway Timeout");
    }
    if (result != CaptureResult::Success) {
        ClaudeCommandArbiter::GetInstance().ReleaseClaudeCamera();
        return send_error(request, command_id, capture_error(result), "503 Service Unavailable");
    }

    httpd_resp_set_status(request, "200 OK");
    httpd_resp_set_type(request, "image/jpeg");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-StackChan-Command-Id", command_id.c_str());
    const esp_err_t sent =
        httpd_resp_send(request, reinterpret_cast<const char*>(jpeg_data), jpeg_size);
    free(jpeg_data);
    ClaudeCommandArbiter::GetInstance().ReleaseClaudeCamera();

    if (sent != ESP_OK) {
        ESP_LOGE(kTag, "JPEG response failed: id=%s bytes=%u", command_id.c_str(),
                 static_cast<unsigned>(jpeg_size));
        return sent;
    }
    ESP_LOGI(kTag, "Photo complete: id=%s jpeg_bytes=%u", command_id.c_str(),
             static_cast<unsigned>(jpeg_size));
    return ESP_OK;
}

void init_camera_capture()
{
    ClaudeCameraCapture::GetInstance().Init();
}

}  // namespace claude
