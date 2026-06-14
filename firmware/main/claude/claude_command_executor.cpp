/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "claude_command_executor.h"

#include <application.h>
#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <stackchan/modifiers/timed.h>
#include <stackchan/stackchan.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace claude {
namespace {

constexpr char kTag[] = "ClaudeExecutor";
constexpr uint32_t kDefaultTtlMs = 30000;
constexpr uint32_t kMinTtlMs = 1000;
constexpr uint32_t kMaxTtlMs = 30000;
constexpr uint32_t kMinEffectDurationMs = 2000;
constexpr uint32_t kMaxEffectDurationMs = 10000;
constexpr uint32_t kDefaultEffectDurationMs = 4000;
constexpr int kMinYawDegrees = -45;
constexpr int kMaxYawDegrees = 45;
constexpr int kMinSpeed = 100;
constexpr int kMaxSpeed = 500;

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct OwnedEffects {
    int emotion_modifier_id = -1;
    int light_modifier_id = -1;
    uint32_t emotion_generation = 0;
    uint32_t light_generation = 0;
};

OwnedEffects& owned_effects()
{
    static OwnedEffects effects;
    return effects;
}

bool json_integer(cJSON* root, const char* name, int& value)
{
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsNumber(item) || item->valuedouble != static_cast<double>(item->valueint)) {
        return false;
    }
    value = item->valueint;
    return true;
}

uint32_t parse_ttl(cJSON* root, bool& valid)
{
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "ttl_ms");
    if (item == nullptr) {
        valid = true;
        return kDefaultTtlMs;
    }
    if (!cJSON_IsNumber(item) || item->valuedouble != static_cast<double>(item->valueint) ||
        item->valueint < static_cast<int>(kMinTtlMs) || item->valueint > static_cast<int>(kMaxTtlMs)) {
        valid = false;
        return 0;
    }
    valid = true;
    return static_cast<uint32_t>(item->valueint);
}

bool parse_duration(cJSON* root, uint32_t& duration_ms)
{
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "duration_ms");
    if (item == nullptr) {
        duration_ms = kDefaultEffectDurationMs;
        return true;
    }
    if (!cJSON_IsNumber(item) || item->valuedouble != static_cast<double>(item->valueint) ||
        item->valueint < static_cast<int>(kMinEffectDurationMs) ||
        item->valueint > static_cast<int>(kMaxEffectDurationMs)) {
        return false;
    }
    duration_ms = static_cast<uint32_t>(item->valueint);
    return true;
}

bool parse_rgb(cJSON* root, const char* name, Rgb& color)
{
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, name);
    if (!cJSON_IsObject(item)) {
        return false;
    }
    int r = 0;
    int g = 0;
    int b = 0;
    if (!json_integer(item, "r", r) || !json_integer(item, "g", g) || !json_integer(item, "b", b) ||
        r < 0 || r > 168 || g < 0 || g > 168 || b < 0 || b > 168) {
        return false;
    }
    color = {static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b)};
    return true;
}

bool parse_emotion(std::string_view value, stackchan::avatar::Emotion& emotion)
{
    if (value == "neutral") emotion = stackchan::avatar::Emotion::Neutral;
    else if (value == "happy") emotion = stackchan::avatar::Emotion::Happy;
    else if (value == "angry") emotion = stackchan::avatar::Emotion::Angry;
    else if (value == "sad") emotion = stackchan::avatar::Emotion::Sad;
    else if (value == "doubt") emotion = stackchan::avatar::Emotion::Doubt;
    else if (value == "sleepy") emotion = stackchan::avatar::Emotion::Sleepy;
    else return false;
    return true;
}

class ClaudeEmotionModifier : public stackchan::TimedEventModifier {
public:
    ClaudeEmotionModifier(stackchan::avatar::Emotion emotion, uint32_t duration_ms, uint32_t generation)
        : TimedEventModifier(duration_ms), target_(emotion), generation_(generation)
    {
    }

    void _on_start(stackchan::Modifiable& stackchan) override
    {
        if (!stackchan.hasAvatar()) {
            return;
        }
        started_ = true;
        previous_ = stackchan.avatar().getEmotion();
        stackchan.avatar().setEmotion(target_);
    }

    void _on_end(stackchan::Modifiable& stackchan) override
    {
        Restore(stackchan);
        auto& effects = owned_effects();
        if (effects.emotion_generation == generation_) {
            effects.emotion_modifier_id = -1;
        }
    }

    void Cancel(stackchan::Modifiable& stackchan)
    {
        Restore(stackchan);
    }

private:
    void Restore(stackchan::Modifiable& stackchan)
    {
        if (started_ && stackchan.hasAvatar()) {
            stackchan.avatar().setEmotion(previous_);
            started_ = false;
        }
    }

    stackchan::avatar::Emotion previous_ = stackchan::avatar::Emotion::Neutral;
    stackchan::avatar::Emotion target_ = stackchan::avatar::Emotion::Neutral;
    uint32_t generation_ = 0;
    bool started_ = false;
};

class ClaudeLightModifier : public stackchan::TimedEventModifier {
public:
    ClaudeLightModifier(Rgb left, Rgb right, uint32_t duration_ms, uint32_t generation)
        : TimedEventModifier(duration_ms), left_(left), right_(right), generation_(generation)
    {
    }

    void _on_start(stackchan::Modifiable& stackchan) override
    {
        started_ = true;
        stackchan.leftNeonLight().setColor(left_.r, left_.g, left_.b);
        stackchan.rightNeonLight().setColor(right_.r, right_.g, right_.b);
    }

    void _on_end(stackchan::Modifiable& stackchan) override
    {
        TurnOff(stackchan);
        auto& effects = owned_effects();
        if (effects.light_generation == generation_) {
            effects.light_modifier_id = -1;
        }
    }

    void Cancel(stackchan::Modifiable& stackchan)
    {
        TurnOff(stackchan);
    }

private:
    void TurnOff(stackchan::Modifiable& stackchan)
    {
        if (started_) {
            stackchan.leftNeonLight().setColor(0, 0, 0);
            stackchan.rightNeonLight().setColor(0, 0, 0);
            started_ = false;
        }
    }

    Rgb left_;
    Rgb right_;
    uint32_t generation_ = 0;
    bool started_ = false;
};

template <typename T>
void cancel_owned_modifier(int& modifier_id, stackchan::Modifiable& stackchan)
{
    if (modifier_id >= 0) {
        if (auto* modifier = GetStackChan().getModifier(modifier_id); modifier != nullptr) {
            static_cast<T*>(modifier)->Cancel(stackchan);
        }
        GetStackChan().removeModifier(modifier_id);
        modifier_id = -1;
    }
}

void execute_request(ArbitrationRequest request)
{
    cJSON* root = cJSON_ParseWithLength(request.body.data(), request.body.size());
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        ESP_LOGE(kTag, "Validated command could not be parsed: id=%s", request.command_id.c_str());
        return;
    }

    auto& effects = owned_effects();
    auto& stackchan = GetStackChan();
    switch (request.type) {
        case CommandType::SetHeadPose: {
            int yaw = 0;
            int pitch = 0;
            int speed = 0;
            json_integer(root, "yaw", yaw);
            json_integer(root, "pitch", pitch);
            json_integer(root, "speed", speed);
            const auto pitch_limit = stackchan.motion().pitchServo().getAngleLimit();
            const int pitch_internal = pitch * 10;
            if (pitch_internal < pitch_limit.x || pitch_internal > pitch_limit.y) {
                ESP_LOGW(kTag, "Pose expired against runtime pitch limits: id=%s", request.command_id.c_str());
                break;
            }
            stackchan.motion().moveWithSpeed(yaw * 10, pitch_internal, speed);
            break;
        }
        case CommandType::SetEmotion: {
            cJSON* value = cJSON_GetObjectItemCaseSensitive(root, "emotion");
            uint32_t duration_ms = 0;
            stackchan::avatar::Emotion emotion = stackchan::avatar::Emotion::Neutral;
            parse_duration(root, duration_ms);
            parse_emotion(value->valuestring, emotion);
            cancel_owned_modifier<ClaudeEmotionModifier>(effects.emotion_modifier_id, stackchan);
            ++effects.emotion_generation;
            effects.emotion_modifier_id = stackchan.addModifier(std::make_unique<ClaudeEmotionModifier>(
                emotion, duration_ms, effects.emotion_generation));
            break;
        }
        case CommandType::SetLight: {
            Rgb left;
            Rgb right;
            uint32_t duration_ms = 0;
            parse_rgb(root, "left", left);
            parse_rgb(root, "right", right);
            parse_duration(root, duration_ms);
            cancel_owned_modifier<ClaudeLightModifier>(effects.light_modifier_id, stackchan);
            ++effects.light_generation;
            effects.light_modifier_id = stackchan.addModifier(std::make_unique<ClaudeLightModifier>(
                left, right, duration_ms, effects.light_generation));
            break;
        }
        case CommandType::RestoreIdle:
            cancel_owned_modifier<ClaudeEmotionModifier>(effects.emotion_modifier_id, stackchan);
            cancel_owned_modifier<ClaudeLightModifier>(effects.light_modifier_id, stackchan);
            stackchan.motion().goHome(kMaxSpeed);
            break;
        default:
            break;
    }

    ESP_LOGI(kTag, "Command dispatched: id=%s", request.command_id.c_str());
    cJSON_Delete(root);
}

void queue_worker(void*)
{
    while (true) {
        ArbitrationRequest request;
        if (ClaudeCommandArbiter::GetInstance().PopNextReady(request)) {
            ClaudeCommandExecutor::GetInstance().Dispatch(std::move(request));
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

}  // namespace

ClaudeCommandExecutor& ClaudeCommandExecutor::GetInstance()
{
    static ClaudeCommandExecutor instance;
    return instance;
}

void ClaudeCommandExecutor::Init()
{
    static bool initialized = false;
    if (initialized) {
        return;
    }
    initialized = true;
    xTaskCreatePinnedToCoreWithCaps(queue_worker, "claude_queue", 3072, nullptr, 1, nullptr, 0,
                                    MALLOC_CAP_SPIRAM);
    ESP_LOGI(kTag, "Command executor ready");
}

CommandValidationResult ClaudeCommandExecutor::Validate(CommandType type, std::string_view body) const
{
    cJSON* root = cJSON_ParseWithLength(body.data(), body.size());
    if (root == nullptr || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return {false, "invalid_json", 0};
    }

    bool ttl_valid = false;
    const uint32_t ttl_ms = parse_ttl(root, ttl_valid);
    if (!ttl_valid) {
        cJSON_Delete(root);
        return {false, "ttl_out_of_range", 0};
    }

    bool valid = false;
    const char* error = "invalid_parameters";
    switch (type) {
        case CommandType::SetHeadPose: {
            int yaw = 0;
            int pitch = 0;
            int speed = 0;
            valid = json_integer(root, "yaw", yaw) && json_integer(root, "pitch", pitch) &&
                    json_integer(root, "speed", speed) && yaw >= kMinYawDegrees && yaw <= kMaxYawDegrees &&
                    speed >= kMinSpeed && speed <= kMaxSpeed;
            if (valid) {
                const auto limit = GetStackChan().motion().pitchServo().getAngleLimit();
                const int pitch_internal = pitch * 10;
                valid = pitch_internal >= limit.x && pitch_internal <= limit.y;
                error = "pitch_out_of_range";
            }
            break;
        }
        case CommandType::SetEmotion: {
            cJSON* value = cJSON_GetObjectItemCaseSensitive(root, "emotion");
            uint32_t duration_ms = 0;
            stackchan::avatar::Emotion emotion;
            valid = cJSON_IsString(value) && value->valuestring != nullptr &&
                    parse_emotion(value->valuestring, emotion) && parse_duration(root, duration_ms);
            break;
        }
        case CommandType::SetLight: {
            Rgb left;
            Rgb right;
            uint32_t duration_ms = 0;
            valid = parse_rgb(root, "left", left) && parse_rgb(root, "right", right) &&
                    parse_duration(root, duration_ms);
            break;
        }
        case CommandType::RestoreIdle:
            valid = true;
            break;
        default:
            error = "command_not_implemented";
            break;
    }

    cJSON_Delete(root);
    return {valid, valid ? "" : error, ttl_ms};
}

bool ClaudeCommandExecutor::IsLowPowerLight(std::string_view body) const
{
    cJSON* root = cJSON_ParseWithLength(body.data(), body.size());
    Rgb left;
    Rgb right;
    const bool valid = root != nullptr && cJSON_IsObject(root) && parse_rgb(root, "left", left) &&
                       parse_rgb(root, "right", right);
    cJSON_Delete(root);
    return valid && std::max({left.r, left.g, left.b, right.r, right.g, right.b}) <= 32;
}

bool ClaudeCommandExecutor::Dispatch(ArbitrationRequest request)
{
    switch (request.type) {
        case CommandType::SetHeadPose:
        case CommandType::SetEmotion:
        case CommandType::SetLight:
        case CommandType::RestoreIdle:
            Application::GetInstance().Schedule(
                [request = std::move(request)]() mutable { execute_request(std::move(request)); });
            return true;
        default:
            return false;
    }
}

void init_command_executor()
{
    ClaudeCommandExecutor::GetInstance().Init();
}

}  // namespace claude
