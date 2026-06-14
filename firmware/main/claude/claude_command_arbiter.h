/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace claude {

enum class CommandType : uint8_t {
    GetStatus,
    Speak,
    SetHeadPose,
    RunAction,
    SetEmotion,
    SetLight,
    TakePhoto,
    RestoreIdle,
    Unknown,
};

enum class RuntimeState : uint8_t {
    Idle,
    HeadPet,
    AiListening,
    AiSpeaking,
    ClaudeSpeaking,
    Dance,
    AppControl,
    Sleep,
    Critical,
};

enum class ArbitrationAction : uint8_t {
    Execute,
    Queue,
    Merge,
    Reject,
};

struct ArbitrationRequest {
    std::string command_id;
    CommandType type = CommandType::Unknown;
    std::string body;
    bool wake = false;
    bool low_power_light = false;
    uint32_t ttl_ms = 30000;
};

struct ArbitrationResult {
    ArbitrationAction action = ArbitrationAction::Reject;
    RuntimeState state = RuntimeState::Critical;
    const char* error_code = "busy";
};

class ClaudeCommandArbiter {
public:
    static ClaudeCommandArbiter& GetInstance();

    void Init();
    ArbitrationResult Route(ArbitrationRequest request);
    bool PopNextReady(ArbitrationRequest& request);

    void SetClaudeSpeaking(bool active);
    void SetClaudeDance(bool active);
    void SetExternalDance(bool active, uint32_t timeout_ms = 0);
    void SetExternalAppControl(bool active, uint32_t timeout_ms = 0);
    void SetSleeping(bool active);

    static ArbitrationResult Evaluate(RuntimeState state, CommandType type, bool wake, bool camera_busy = false);

private:
    ClaudeCommandArbiter() = default;
};

CommandType parse_command_type(std::string_view type);
const char* arbitration_action_name(ArbitrationAction action);
const char* runtime_state_name(RuntimeState state);

void init_command_arbiter();
void notify_external_dance(bool active, uint32_t timeout_ms = 0);
void notify_external_app_control(bool active, uint32_t timeout_ms = 0);
void notify_sleep_state(bool active);

}  // namespace claude
