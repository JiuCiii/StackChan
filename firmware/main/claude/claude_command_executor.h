/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "claude_command_arbiter.h"

#include <cstdint>
#include <string_view>

namespace claude {

struct CommandValidationResult {
    bool valid = false;
    const char* error_code = "invalid_command";
    uint32_t ttl_ms = 30000;
    size_t speech_characters = 0;
    bool action_cancel = false;
};

class ClaudeCommandExecutor {
public:
    static ClaudeCommandExecutor& GetInstance();

    void Init();
    CommandValidationResult Validate(CommandType type, std::string_view body) const;
    bool ValidateSpeechAudio(const SpeechAudioPayload& audio, const char*& error_code) const;
    bool IsLowPowerLight(std::string_view body) const;
    bool Dispatch(ArbitrationRequest request);

private:
    ClaudeCommandExecutor() = default;
};

void init_command_executor();

}  // namespace claude
