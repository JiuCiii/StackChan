/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "claude_command_arbiter.h"

#include <application.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <hal/hal.h>

#include <array>
#include <algorithm>
#include <deque>
#include <mutex>
#include <utility>

namespace claude {
namespace {

constexpr char kTag[] = "ClaudeArbiter";
constexpr size_t kMaxQueueEntries = 6;
constexpr size_t kMaxSpeechQueueEntries = 3;
constexpr size_t kMaxQueuedSpeechCharacters = 600;
constexpr int64_t kDefaultQueueTtlUs = 30LL * 1000 * 1000;
constexpr int64_t kHeadPetQueueTtlUs = 5LL * 1000 * 1000;

enum class MatrixDecision : uint8_t {
    Execute,
    Queue,
    Merge,
    RejectBusy,
    RejectState,
    ExecuteWakeOnly,
    ExecuteLowLightOnly,
};

constexpr size_t kMatrixCommandCount = 6;
using MatrixRow = std::array<MatrixDecision, kMatrixCommandCount>;

// Columns: speak, head pose, action/dance, emotion, light, photo.
constexpr std::array<MatrixRow, 9> kConflictMatrix = {{
    {MatrixDecision::Execute, MatrixDecision::Execute, MatrixDecision::Execute, MatrixDecision::Execute,
     MatrixDecision::Execute, MatrixDecision::Execute},
    {MatrixDecision::Queue, MatrixDecision::RejectState, MatrixDecision::RejectState, MatrixDecision::Queue,
     MatrixDecision::Queue, MatrixDecision::Execute},
    {MatrixDecision::Queue, MatrixDecision::RejectState, MatrixDecision::RejectState, MatrixDecision::RejectState,
     MatrixDecision::Execute, MatrixDecision::RejectState},
    {MatrixDecision::Queue, MatrixDecision::RejectState, MatrixDecision::RejectState, MatrixDecision::Merge,
     MatrixDecision::RejectState, MatrixDecision::RejectState},
    {MatrixDecision::Queue, MatrixDecision::Execute, MatrixDecision::RejectState, MatrixDecision::Execute,
     MatrixDecision::Execute, MatrixDecision::RejectState},
    {MatrixDecision::Queue, MatrixDecision::RejectBusy, MatrixDecision::RejectBusy, MatrixDecision::RejectState,
     MatrixDecision::RejectState, MatrixDecision::RejectState},
    {MatrixDecision::Queue, MatrixDecision::RejectState, MatrixDecision::RejectState, MatrixDecision::RejectState,
     MatrixDecision::RejectState, MatrixDecision::Execute},
    {MatrixDecision::ExecuteWakeOnly, MatrixDecision::RejectState, MatrixDecision::RejectState,
     MatrixDecision::RejectState, MatrixDecision::ExecuteLowLightOnly, MatrixDecision::RejectState},
    {MatrixDecision::RejectState, MatrixDecision::RejectState, MatrixDecision::RejectState,
     MatrixDecision::RejectState, MatrixDecision::RejectState, MatrixDecision::RejectState},
}};

struct QueuedCommand {
    ArbitrationRequest request;
    int64_t expires_at_us = 0;
};

struct ArbiterData {
    std::mutex mutex;
    std::deque<QueuedCommand> queue;
    size_t queued_speech_bytes = 0;
    bool initialized = false;
    bool head_pet_active = false;
    int64_t head_pet_until_us = 0;
    bool claude_speaking = false;
    bool claude_dance = false;
    bool sleeping = false;
    bool external_dance = false;
    bool external_app_control = false;
    bool external_camera_busy = false;
    bool claude_camera_busy = false;
    int64_t external_dance_until_us = 0;
    int64_t external_app_control_until_us = 0;
    size_t head_touch_connection = 0;
    size_t video_mode_connection = 0;
};

ArbiterData& data()
{
    static ArbiterData instance;
    return instance;
}

size_t matrix_column(CommandType type)
{
    switch (type) {
        case CommandType::Speak:
            return 0;
        case CommandType::SetHeadPose:
            return 1;
        case CommandType::RunAction:
            return 2;
        case CommandType::SetEmotion:
            return 3;
        case CommandType::SetLight:
            return 4;
        case CommandType::TakePhoto:
            return 5;
        default:
            return kMatrixCommandCount;
    }
}

size_t matrix_row(RuntimeState state)
{
    return static_cast<size_t>(state);
}

void remove_expired_locked(ArbiterData& state, int64_t now_us)
{
    for (auto it = state.queue.begin(); it != state.queue.end();) {
        if (it->expires_at_us > now_us) {
            ++it;
            continue;
        }
        if (it->request.type == CommandType::Speak) {
            state.queued_speech_bytes -= it->request.speech_characters;
        }
        it = state.queue.erase(it);
    }
}

RuntimeState current_state_locked(ArbiterData& state, int64_t now_us)
{
    if (state.head_pet_active && state.head_pet_until_us > 0 && now_us >= state.head_pet_until_us) {
        state.head_pet_active = false;
        state.head_pet_until_us = 0;
    }
    if (state.external_dance && state.external_dance_until_us > 0 && now_us >= state.external_dance_until_us) {
        state.external_dance = false;
        state.external_dance_until_us = 0;
    }
    if (state.external_app_control && state.external_app_control_until_us > 0 &&
        now_us >= state.external_app_control_until_us) {
        state.external_app_control = false;
        state.external_app_control_until_us = 0;
    }

    const DeviceState device_state = Application::GetInstance().GetDeviceState();
    if (device_state == kDeviceStateUpgrading || device_state == kDeviceStateActivating ||
        device_state == kDeviceStateFatalError || device_state == kDeviceStateStarting ||
        device_state == kDeviceStateWifiConfiguring || device_state == kDeviceStateAudioTesting) {
        return RuntimeState::Critical;
    }
    if (state.head_pet_active) {
        return RuntimeState::HeadPet;
    }
    if (device_state == kDeviceStateListening) {
        return RuntimeState::AiListening;
    }
    if (device_state == kDeviceStateSpeaking) {
        return RuntimeState::AiSpeaking;
    }
    if (state.claude_speaking) {
        return RuntimeState::ClaudeSpeaking;
    }
    if (state.claude_dance || state.external_dance) {
        return RuntimeState::Dance;
    }
    if (state.sleeping) {
        return RuntimeState::Sleep;
    }
    if (state.external_app_control) {
        return RuntimeState::AppControl;
    }
    return RuntimeState::Idle;
}

ArbitrationResult enqueue_locked(ArbiterData& state, ArbitrationRequest request, RuntimeState runtime_state,
                                 int64_t now_us)
{
    remove_expired_locked(state, now_us);

    if (request.type == CommandType::SetHeadPose || request.type == CommandType::SetEmotion ||
        request.type == CommandType::SetLight) {
        for (auto it = state.queue.begin(); it != state.queue.end(); ++it) {
            if (it->request.type == request.type) {
                const int64_t requested_ttl_us = static_cast<int64_t>(request.ttl_ms) * 1000;
                *it = {std::move(request),
                       now_us + std::min<int64_t>(
                                    runtime_state == RuntimeState::HeadPet ? kHeadPetQueueTtlUs
                                                                          : kDefaultQueueTtlUs,
                                    requested_ttl_us)};
                return {ArbitrationAction::Queue, runtime_state, ""};
            }
        }
    }

    if (state.queue.size() >= kMaxQueueEntries) {
        return {ArbitrationAction::Reject, runtime_state, "queue_full"};
    }

    if (request.type == CommandType::Speak) {
        size_t speech_entries = 0;
        for (const auto& queued : state.queue) {
            if (queued.request.type == CommandType::Speak) {
                ++speech_entries;
            }
        }
        if (speech_entries >= kMaxSpeechQueueEntries ||
            state.queued_speech_bytes + request.speech_characters > kMaxQueuedSpeechCharacters) {
            return {ArbitrationAction::Reject, runtime_state, "speech_queue_full"};
        }
        state.queued_speech_bytes += request.speech_characters;
    }

    const int64_t ttl =
        std::min<int64_t>(runtime_state == RuntimeState::HeadPet ? kHeadPetQueueTtlUs : kDefaultQueueTtlUs,
                          static_cast<int64_t>(request.ttl_ms) * 1000);
    state.queue.push_back({std::move(request), now_us + ttl});
    return {ArbitrationAction::Queue, runtime_state, ""};
}

}  // namespace

ClaudeCommandArbiter& ClaudeCommandArbiter::GetInstance()
{
    static ClaudeCommandArbiter instance;
    return instance;
}

void ClaudeCommandArbiter::Init()
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.initialized) {
        return;
    }
    state.head_touch_connection = GetHAL().onHeadPetGesture.connect([](HeadPetGesture gesture) {
        auto& callback_state = data();
        std::lock_guard<std::mutex> callback_lock(callback_state.mutex);
        if (gesture == HeadPetGesture::Press || gesture == HeadPetGesture::SwipeForward ||
            gesture == HeadPetGesture::SwipeBackward) {
            callback_state.head_pet_active = true;
            callback_state.head_pet_until_us = 0;
        } else if (gesture == HeadPetGesture::Release) {
            callback_state.head_pet_active = true;
            callback_state.head_pet_until_us = esp_timer_get_time() + 3LL * 1000 * 1000;
        }
    });
    state.video_mode_connection = GetHAL().onWsVideoModeChange.connect([](bool enabled) {
        auto& callback_state = data();
        std::lock_guard<std::mutex> callback_lock(callback_state.mutex);
        callback_state.external_camera_busy = enabled;
    });
    state.initialized = true;
    ESP_LOGI(kTag, "Command arbiter ready");
}

ArbitrationResult ClaudeCommandArbiter::Route(ArbitrationRequest request)
{
    auto& state = data();
    const int64_t now_us = esp_timer_get_time();
    std::lock_guard<std::mutex> lock(state.mutex);
    const RuntimeState runtime_state = current_state_locked(state, now_us);
    const std::string command_id = request.command_id;
    ArbitrationResult result;
    if (request.type == CommandType::RunAction && request.action_cancel) {
        if (runtime_state == RuntimeState::Critical) {
            result = {ArbitrationAction::Reject, runtime_state, "device_state_blocked"};
        } else if (state.claude_dance) {
            result = {ArbitrationAction::Execute, runtime_state, ""};
        } else {
            result = {ArbitrationAction::Reject, runtime_state, "no_claude_action"};
        }
    } else {
        result = Evaluate(runtime_state, request.type, request.wake,
                          state.external_camera_busy || state.claude_camera_busy);
    }
    if (result.action == ArbitrationAction::Queue) {
        result = enqueue_locked(state, std::move(request), runtime_state, now_us);
    } else if (result.action == ArbitrationAction::Execute && request.type == CommandType::TakePhoto) {
        state.claude_camera_busy = true;
    }
    ESP_LOGI(kTag, "Route id=%s state=%s action=%s", command_id.c_str(),
             runtime_state_name(runtime_state), arbitration_action_name(result.action));
    return result;
}

bool ClaudeCommandArbiter::PopNextReady(ArbitrationRequest& request)
{
    auto& state = data();
    const int64_t now_us = esp_timer_get_time();
    std::lock_guard<std::mutex> lock(state.mutex);
    remove_expired_locked(state, now_us);
    if (state.queue.empty()) {
        return false;
    }

    const RuntimeState runtime_state = current_state_locked(state, now_us);
    const ArbitrationRequest& queued = state.queue.front().request;
    const ArbitrationResult result =
        Evaluate(runtime_state, queued.type, queued.wake,
                 state.external_camera_busy || state.claude_camera_busy);
    if (result.action != ArbitrationAction::Execute && result.action != ArbitrationAction::Merge) {
        return false;
    }
    if (std::string_view(result.error_code) == "low_power_limited" && !queued.low_power_light) {
        return false;
    }

    if (queued.type == CommandType::Speak) {
        state.queued_speech_bytes -= queued.speech_characters;
    }
    request = std::move(state.queue.front().request);
    state.queue.pop_front();
    return true;
}

ArbitrationResult ClaudeCommandArbiter::Evaluate(RuntimeState state, CommandType type, bool wake, bool camera_busy)
{
    if (type == CommandType::Unknown) {
        return {ArbitrationAction::Reject, state, "unknown_command"};
    }
    if (type == CommandType::GetStatus) {
        return {ArbitrationAction::Execute, state, ""};
    }
    if (type == CommandType::RestoreIdle) {
        if (state == RuntimeState::Critical) {
            return {ArbitrationAction::Reject, state, "device_state_blocked"};
        }
        return {ArbitrationAction::Execute, state, ""};
    }
    if (type == CommandType::TakePhoto && camera_busy) {
        return {ArbitrationAction::Reject, state, "camera_busy"};
    }

    const size_t column = matrix_column(type);
    const size_t row = matrix_row(state);
    if (column >= kMatrixCommandCount || row >= kConflictMatrix.size()) {
        return {ArbitrationAction::Reject, state, "unknown_command"};
    }

    switch (kConflictMatrix[row][column]) {
        case MatrixDecision::Execute:
            return {ArbitrationAction::Execute, state, ""};
        case MatrixDecision::Queue:
            return {ArbitrationAction::Queue, state, ""};
        case MatrixDecision::Merge:
            return {ArbitrationAction::Merge, state, ""};
        case MatrixDecision::RejectBusy:
            return {ArbitrationAction::Reject, state, "busy"};
        case MatrixDecision::ExecuteWakeOnly:
            return wake ? ArbitrationResult{ArbitrationAction::Execute, state, ""}
                        : ArbitrationResult{ArbitrationAction::Reject, state, "wake_required"};
        case MatrixDecision::ExecuteLowLightOnly:
            return {ArbitrationAction::Execute, state, "low_power_limited"};
        case MatrixDecision::RejectState:
        default:
            return {ArbitrationAction::Reject, state, "device_state_blocked"};
    }
}

void ClaudeCommandArbiter::SetClaudeSpeaking(bool active)
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.claude_speaking = active;
}

void ClaudeCommandArbiter::SetClaudeDance(bool active)
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.claude_dance = active;
}

void ClaudeCommandArbiter::ReleaseClaudeCamera()
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.claude_camera_busy = false;
}

void ClaudeCommandArbiter::SetExternalDance(bool active, uint32_t timeout_ms)
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.external_dance = active;
    state.external_dance_until_us =
        active && timeout_ms > 0 ? esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000 : 0;
}

void ClaudeCommandArbiter::SetExternalAppControl(bool active, uint32_t timeout_ms)
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.external_app_control = active;
    state.external_app_control_until_us =
        active && timeout_ms > 0 ? esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000 : 0;
}

void ClaudeCommandArbiter::SetSleeping(bool active)
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.sleeping = active;
}

RuntimeState ClaudeCommandArbiter::CurrentRuntimeState()
{
    auto& state = data();
    std::lock_guard<std::mutex> lock(state.mutex);
    return current_state_locked(state, esp_timer_get_time());
}

CommandType parse_command_type(std::string_view type)
{
    if (type == "get_status") return CommandType::GetStatus;
    if (type == "speak") return CommandType::Speak;
    if (type == "set_head_pose") return CommandType::SetHeadPose;
    if (type == "run_action") return CommandType::RunAction;
    if (type == "set_emotion") return CommandType::SetEmotion;
    if (type == "set_light") return CommandType::SetLight;
    if (type == "take_photo") return CommandType::TakePhoto;
    if (type == "restore_idle") return CommandType::RestoreIdle;
    return CommandType::Unknown;
}

const char* arbitration_action_name(ArbitrationAction action)
{
    switch (action) {
        case ArbitrationAction::Execute:
            return "execute";
        case ArbitrationAction::Queue:
            return "queue";
        case ArbitrationAction::Merge:
            return "merge";
        case ArbitrationAction::Reject:
        default:
            return "reject";
    }
}

const char* runtime_state_name(RuntimeState state)
{
    constexpr std::array<const char*, 9> names = {
        "idle", "head_pet", "ai_listening", "ai_speaking", "claude_speaking",
        "dance", "app_control", "sleep", "critical",
    };
    const size_t index = static_cast<size_t>(state);
    return index < names.size() ? names[index] : "critical";
}

void init_command_arbiter()
{
    ClaudeCommandArbiter::GetInstance().Init();
}

void notify_external_dance(bool active, uint32_t timeout_ms)
{
    ClaudeCommandArbiter::GetInstance().SetExternalDance(active, timeout_ms);
}

void notify_external_app_control(bool active, uint32_t timeout_ms)
{
    ClaudeCommandArbiter::GetInstance().SetExternalAppControl(active, timeout_ms);
}

void notify_sleep_state(bool active)
{
    ClaudeCommandArbiter::GetInstance().SetSleeping(active);
}

std::shared_ptr<SpeechAudioPayload> SpeechAudioPayload::Create(size_t size)
{
    auto* buffer = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buffer == nullptr) {
        return {};
    }
    return std::shared_ptr<SpeechAudioPayload>(new SpeechAudioPayload(buffer, size));
}

SpeechAudioPayload::~SpeechAudioPayload()
{
    heap_caps_free(data_);
}

}  // namespace claude
