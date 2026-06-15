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
#include <audio_service.h>
#include <ogg_demuxer.h>
#include <stackchan/modifiers/dance.h>
#include <stackchan/modifiers/speaking.h>
#include <stackchan/modifiers/timed.h>
#include <stackchan/stackchan.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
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
constexpr size_t kMaxSpeechCharacters = 300;
constexpr size_t kMaxSpeechPackets = 1000;
constexpr uint32_t kMaxSpeechPlaybackMs = 60000;
constexpr uint32_t kMaxActionDurationMs = 30000;
constexpr uint32_t kActionDeadlineGraceMs = 5000;

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct OwnedEffects {
    int emotion_modifier_id = -1;
    int light_modifier_id = -1;
    int speech_modifier_id = -1;
    int action_modifier_id = -1;
    uint32_t emotion_generation = 0;
    uint32_t light_generation = 0;
    uint32_t action_generation = 0;
};

struct SpeechWorkerState {
    std::mutex mutex;
    std::deque<ArbitrationRequest> work;
    TaskHandle_t task = nullptr;
};

OwnedEffects& owned_effects()
{
    static OwnedEffects effects;
    return effects;
}

SpeechWorkerState& speech_worker_state()
{
    static SpeechWorkerState state;
    return state;
}

bool utf8_character_count(std::string_view text, size_t& character_count)
{
    character_count = 0;
    for (size_t index = 0; index < text.size();) {
        const uint8_t first = static_cast<uint8_t>(text[index]);
        size_t width = 0;
        uint32_t codepoint = 0;
        if (first <= 0x7f) {
            width = 1;
            codepoint = first;
        } else if ((first & 0xe0) == 0xc0) {
            width = 2;
            codepoint = first & 0x1f;
        } else if ((first & 0xf0) == 0xe0) {
            width = 3;
            codepoint = first & 0x0f;
        } else if ((first & 0xf8) == 0xf0) {
            width = 4;
            codepoint = first & 0x07;
        } else {
            return false;
        }
        if (index + width > text.size()) {
            return false;
        }
        for (size_t offset = 1; offset < width; ++offset) {
            const uint8_t continuation = static_cast<uint8_t>(text[index + offset]);
            if ((continuation & 0xc0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6) | (continuation & 0x3f);
        }
        if ((width == 2 && codepoint < 0x80) || (width == 3 && codepoint < 0x800) ||
            (width == 4 && codepoint < 0x10000) || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
            return false;
        }
        index += width;
        ++character_count;
    }
    return true;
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

const stackchan::animation::KeyframeSequence* parse_action_sequence(std::string_view value)
{
    if (value == "happy") return &stackchan::DanceModifier::Happy;
    if (value == "robot") return &stackchan::DanceModifier::Robot;
    if (value == "panic") return &stackchan::DanceModifier::Panic;
    if (value == "look_around") return &stackchan::DanceModifier::LookAround;
    return nullptr;
}

uint32_t sequence_duration_ms(const stackchan::animation::KeyframeSequence& sequence)
{
    uint32_t duration_ms = 0;
    for (const auto& keyframe : sequence) {
        if (keyframe.durationMs > kMaxActionDurationMs - duration_ms) {
            return kMaxActionDurationMs + 1;
        }
        duration_ms += keyframe.durationMs;
    }
    return duration_ms;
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

class ClaudeDanceModifier : public stackchan::Modifier {
public:
    ClaudeDanceModifier(const stackchan::animation::KeyframeSequence& sequence, uint32_t declared_duration_ms,
                        uint32_t generation)
        : timeline_(sequence, false),
          deadline_us_(esp_timer_get_time() +
                       static_cast<int64_t>(declared_duration_ms + kActionDeadlineGraceMs) * 1000),
          generation_(generation)
    {
        timeline_.start();
    }

    void _update(stackchan::Modifiable& stackchan) override
    {
        timeline_.update();
        if (timeline_.isFinished()) {
            Finish(stackchan, false);
        } else if (esp_timer_get_time() >= deadline_us_) {
            Finish(stackchan, true);
        }
    }

    void Cancel(stackchan::Modifiable& stackchan)
    {
        timeline_.stop();
        stackchan.motion().goHome(kMaxSpeed);
    }

private:
    void Finish(stackchan::Modifiable& stackchan, bool timed_out)
    {
        timeline_.stop();
        stackchan.motion().goHome(kMaxSpeed);
        if (timed_out) {
            ESP_LOGW(kTag, "Claude action exceeded declared duration plus 5 seconds");
        }
        ReleaseOwnership();
        requestDestroy();
    }

    void ReleaseOwnership()
    {
        auto& effects = owned_effects();
        if (effects.action_generation == generation_) {
            effects.action_modifier_id = -1;
            ClaudeCommandArbiter::GetInstance().SetClaudeDance(false);
        }
    }

    stackchan::animation::Timeline timeline_;
    int64_t deadline_us_ = 0;
    uint32_t generation_ = 0;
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
        case CommandType::RunAction: {
            if (request.action_cancel) {
                cancel_owned_modifier<ClaudeDanceModifier>(effects.action_modifier_id, stackchan);
                ClaudeCommandArbiter::GetInstance().SetClaudeDance(false);
                break;
            }
            cJSON* value = cJSON_GetObjectItemCaseSensitive(root, "action");
            const auto* sequence = parse_action_sequence(value->valuestring);
            const uint32_t declared_duration_ms = sequence_duration_ms(*sequence);
            ++effects.action_generation;
            effects.action_modifier_id =
                stackchan.addModifier(std::make_unique<ClaudeDanceModifier>(
                    *sequence, declared_duration_ms, effects.action_generation));
            break;
        }
        case CommandType::RestoreIdle:
            cancel_owned_modifier<ClaudeEmotionModifier>(effects.emotion_modifier_id, stackchan);
            cancel_owned_modifier<ClaudeLightModifier>(effects.light_modifier_id, stackchan);
            cancel_owned_modifier<ClaudeDanceModifier>(effects.action_modifier_id, stackchan);
            ClaudeCommandArbiter::GetInstance().SetClaudeDance(false);
            stackchan.motion().goHome(kMaxSpeed);
            break;
        default:
            break;
    }

    ESP_LOGI(kTag, "Command dispatched: id=%s", request.command_id.c_str());
    cJSON_Delete(root);
}

bool original_audio_owns(DeviceState state)
{
    return state == kDeviceStateListening || state == kDeviceStateSpeaking;
}

bool blocked_audio_state(DeviceState state)
{
    return original_audio_owns(state) || state == kDeviceStateUpgrading ||
           state == kDeviceStateActivating || state == kDeviceStateFatalError ||
           state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring ||
           state == kDeviceStateAudioTesting;
}

void start_speech_modifier()
{
    Application::GetInstance().Schedule([]() {
        auto& effects = owned_effects();
        auto& stackchan = GetStackChan();
        if (effects.speech_modifier_id >= 0) {
            stackchan.removeModifier(effects.speech_modifier_id);
        }
        effects.speech_modifier_id =
            stackchan.addModifier(std::make_unique<stackchan::SpeakingModifier>(kMaxSpeechPlaybackMs));
    });
}

void stop_speech_modifier()
{
    Application::GetInstance().Schedule([]() {
        auto& effects = owned_effects();
        auto& stackchan = GetStackChan();
        if (effects.speech_modifier_id >= 0) {
            stackchan.removeModifier(effects.speech_modifier_id);
            effects.speech_modifier_id = -1;
        }
        if (stackchan.hasAvatar()) {
            stackchan.avatar().mouth().setWeight(0);
        }
    });
}

void speech_worker(void*)
{
    auto& worker = speech_worker_state();
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        ArbitrationRequest request;
        {
            std::lock_guard<std::mutex> lock(worker.mutex);
            if (worker.work.empty()) {
                continue;
            }
            request = std::move(worker.work.front());
            worker.work.pop_front();
        }

        auto& app = Application::GetInstance();
        if (original_audio_owns(app.GetDeviceState())) {
            ClaudeCommandArbiter::GetInstance().SetClaudeSpeaking(false);
            const ArbitrationResult rerouted =
                ClaudeCommandArbiter::GetInstance().Route(std::move(request));
            ESP_LOGI(kTag, "Speech yielded before playback: action=%s",
                     arbitration_action_name(rerouted.action));
            continue;
        }

        if (!request.speech_audio) {
            ClaudeCommandArbiter::GetInstance().SetClaudeSpeaking(false);
            ESP_LOGE(kTag, "Speech payload missing: id=%s", request.command_id.c_str());
            continue;
        }

        start_speech_modifier();
        bool preempted = false;
        const int64_t started_at_us = esp_timer_get_time();
        auto demuxer = std::unique_ptr<OggDemuxer>(new (std::nothrow) OggDemuxer());
        if (!demuxer) {
            stop_speech_modifier();
            ClaudeCommandArbiter::GetInstance().SetClaudeSpeaking(false);
            ESP_LOGE(kTag, "Speech demuxer allocation failed: id=%s", request.command_id.c_str());
            continue;
        }
        demuxer->OnDemuxerFinished([&](const uint8_t* data, int sample_rate, size_t size) {
            if (preempted) {
                return;
            }
            const DeviceState state = app.GetDeviceState();
            if (blocked_audio_state(state) ||
                esp_timer_get_time() - started_at_us >
                    static_cast<int64_t>(kMaxSpeechPlaybackMs) * 1000) {
                preempted = true;
                return;
            }

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = 60;
            packet->payload.resize(size);
            std::memcpy(packet->payload.data(), data, size);
            if (!app.GetAudioService().PushPacketToDecodeQueue(std::move(packet), true)) {
                preempted = true;
            }
        });
        demuxer->Process(request.speech_audio->data(), request.speech_audio->size());
        if (!preempted && !original_audio_owns(app.GetDeviceState())) {
            app.GetAudioService().WaitForPlaybackQueueEmpty();
        }

        stop_speech_modifier();
        ClaudeCommandArbiter::GetInstance().SetClaudeSpeaking(false);
        ESP_LOGI(kTag, "Speech finished: id=%s preempted=%d", request.command_id.c_str(), preempted);
    }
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
    auto& worker = speech_worker_state();
    if (xTaskCreatePinnedToCoreWithCaps(speech_worker, "claude_speech", 4096, nullptr, 2,
                                        &worker.task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        worker.task = nullptr;
        ESP_LOGE(kTag, "Speech worker unavailable");
    }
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
    size_t speech_characters = 0;
    bool action_cancel = false;
    switch (type) {
        case CommandType::GetStatus:
            valid = true;
            break;
        case CommandType::Speak: {
            cJSON* text = cJSON_GetObjectItemCaseSensitive(root, "text");
            valid = cJSON_IsString(text) && text->valuestring != nullptr &&
                    utf8_character_count(text->valuestring, speech_characters) &&
                    speech_characters > 0 && speech_characters <= kMaxSpeechCharacters;
            error = valid ? "" : "speech_text_invalid";
            break;
        }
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
        case CommandType::RunAction: {
            cJSON* value = cJSON_GetObjectItemCaseSensitive(root, "action");
            const std::string_view action =
                cJSON_IsString(value) && value->valuestring != nullptr ? value->valuestring : "";
            const auto* sequence = parse_action_sequence(action);
            const uint32_t declared_duration_ms =
                sequence != nullptr ? sequence_duration_ms(*sequence) : 0;
            const bool cancel = action == "cancel";
            valid = cancel || (sequence != nullptr && declared_duration_ms > 0 &&
                               declared_duration_ms <= kMaxActionDurationMs);
            error = valid ? "" : "unknown_action";
            action_cancel = cancel;
            break;
        }
        case CommandType::TakePhoto:
            valid = true;
            break;
        case CommandType::RestoreIdle:
            valid = true;
            break;
        default:
            error = "command_not_implemented";
            break;
    }

    cJSON_Delete(root);
    return {valid, valid ? "" : error, ttl_ms, speech_characters, action_cancel};
}

bool ClaudeCommandExecutor::ValidateSpeechAudio(const SpeechAudioPayload& audio,
                                                const char*& error_code) const
{
    if (audio.size() < 64 || std::memcmp(audio.data(), "OggS", 4) != 0) {
        error_code = "speech_audio_invalid";
        return false;
    }

    size_t packet_count = 0;
    bool invalid_packet = false;
    auto demuxer = std::unique_ptr<OggDemuxer>(new (std::nothrow) OggDemuxer());
    if (!demuxer) {
        error_code = "speech_audio_allocation_failed";
        return false;
    }
    demuxer->OnDemuxerFinished([&](const uint8_t*, int sample_rate, size_t size) {
        if (size == 0 || size > 8192 || (sample_rate != 16000 && sample_rate != 24000 &&
                                         sample_rate != 48000)) {
            invalid_packet = true;
            return;
        }
        ++packet_count;
    });
    const size_t processed = demuxer->Process(audio.data(), audio.size());
    if (processed != audio.size() || invalid_packet || packet_count == 0 ||
        packet_count > kMaxSpeechPackets) {
        error_code = packet_count > kMaxSpeechPackets ? "speech_audio_too_long"
                                                       : "speech_audio_invalid";
        return false;
    }
    error_code = "";
    return true;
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
        case CommandType::Speak: {
            if (!request.speech_audio) {
                return false;
            }
            auto& worker = speech_worker_state();
            if (worker.task == nullptr) {
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(worker.mutex);
                if (!worker.work.empty()) {
                    return false;
                }
                ClaudeCommandArbiter::GetInstance().SetClaudeSpeaking(true);
                worker.work.push_back(std::move(request));
            }
            xTaskNotifyGive(worker.task);
            return true;
        }
        case CommandType::SetHeadPose:
        case CommandType::RunAction:
        case CommandType::SetEmotion:
        case CommandType::SetLight:
        case CommandType::RestoreIdle:
            if (request.type == CommandType::RunAction && !request.action_cancel) {
                ClaudeCommandArbiter::GetInstance().SetClaudeDance(true);
            }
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
