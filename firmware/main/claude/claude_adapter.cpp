/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "claude_adapter.h"
#include "claude_camera_capture.h"
#include "claude_command_arbiter.h"
#include "claude_command_executor.h"
#include "hal/hal.h"

#include <cJSON.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <settings.h>
#include <stackchan/stackchan.h>

#include <array>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>

namespace claude {
namespace {

constexpr char kTag[] = "ClaudeAdapter";
constexpr char kNamespace[] = "claude";
constexpr char kDeviceKey[] = "device_key";
constexpr char kCommandPath[] = "/claude/v1/command";
constexpr char kSpeechPath[] = "/claude/v1/speech";
constexpr uint16_t kServerPort = 8765;
constexpr size_t kKeyHexLength = 64;
constexpr size_t kMaxBodyBytes = 2048;
constexpr size_t kMaxSpeechAudioBytes = 512 * 1024;
constexpr size_t kMinSpeechAudioBytes = 64;
constexpr size_t kMaxCommandIdBytes = 64;
constexpr size_t kMaxNonceBytes = 64;
constexpr int64_t kTimestampSkewSeconds = 60;
constexpr int64_t kReplayWindowUs = 120LL * 1000 * 1000;
constexpr int64_t kFailureWindowUs = 60LL * 1000 * 1000;
constexpr int64_t kFailureCooldownUs = 30LL * 1000 * 1000;
constexpr uint8_t kMaxFailuresPerWindow = 5;
constexpr size_t kReplayEntryCount = 16;

struct ReplayEntry {
    std::array<char, kMaxNonceBytes + 1> nonce{};
    std::array<char, kMaxCommandIdBytes + 1> command_id{};
    int64_t seen_at_us = 0;
};

class Adapter {
public:
    static Adapter& GetInstance()
    {
        static Adapter instance;
        return instance;
    }

    void Start()
    {
        if (server_ != nullptr) {
            return;
        }

        Settings settings(kNamespace, false);
        const std::string encoded_key = settings.GetString(kDeviceKey);
        if (!decode_hex(encoded_key, key_.data(), key_.size())) {
            ESP_LOGW(kTag, "Adapter disabled: device key is not provisioned");
            return;
        }
        init_camera_capture();

        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.max_uri_handlers = 3;
        config.server_port = kServerPort;
        config.stack_size = 6144;
        config.lru_purge_enable = true;

        if (httpd_start(&server_, &config) != ESP_OK) {
            server_ = nullptr;
            key_.fill(0);
            ESP_LOGE(kTag, "Adapter disabled: HTTP server failed to start");
            return;
        }

        httpd_uri_t command_uri = {
            .uri = kCommandPath,
            .method = HTTP_POST,
            .handler = handle_command,
            .user_ctx = this,
        };
        if (httpd_register_uri_handler(server_, &command_uri) != ESP_OK) {
            httpd_stop(server_);
            server_ = nullptr;
            key_.fill(0);
            ESP_LOGE(kTag, "Adapter disabled: command endpoint registration failed");
            return;
        }

        httpd_uri_t speech_uri = {
            .uri = kSpeechPath,
            .method = HTTP_POST,
            .handler = handle_speech,
            .user_ctx = this,
        };
        if (httpd_register_uri_handler(server_, &speech_uri) != ESP_OK) {
            httpd_stop(server_);
            server_ = nullptr;
            key_.fill(0);
            ESP_LOGE(kTag, "Adapter disabled: speech endpoint registration failed");
            return;
        }

        ESP_LOGI(kTag, "Authenticated local adapter ready");
    }

private:
    static esp_err_t handle_command(httpd_req_t* request)
    {
        return static_cast<Adapter*>(request->user_ctx)->HandleCommand(request);
    }

    static esp_err_t handle_speech(httpd_req_t* request)
    {
        return static_cast<Adapter*>(request->user_ctx)->HandleSpeech(request);
    }

    esp_err_t HandleCommand(httpd_req_t* request)
    {
        const int64_t now_us = esp_timer_get_time();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (blocked_until_us_ > now_us) {
                return send_result(request, "", "rejected", "rate_limited", "429 Too Many Requests");
            }
        }

        if (request->content_len <= 0 || request->content_len > kMaxBodyBytes) {
            return send_result(request, "", "rejected", "body_size_invalid", "400 Bad Request");
        }

        std::string command_id;
        std::string timestamp_text;
        std::string nonce;
        std::string signature;
        if (!read_header(request, "X-StackChan-Command-Id", kMaxCommandIdBytes, command_id) ||
            !read_header(request, "X-StackChan-Timestamp", 20, timestamp_text) ||
            !read_header(request, "X-StackChan-Nonce", kMaxNonceBytes, nonce) ||
            !read_header(request, "X-StackChan-Signature", 64, signature) ||
            !valid_token(command_id, 8, kMaxCommandIdBytes, false) ||
            !valid_token(nonce, 16, kMaxNonceBytes, true)) {
            record_auth_failure(now_us);
            return send_result(request, command_id, "rejected", "authentication_failed", "401 Unauthorized");
        }

        std::string body(static_cast<size_t>(request->content_len), '\0');
        size_t received = 0;
        while (received < body.size()) {
            const int result = httpd_req_recv(request, body.data() + received, body.size() - received);
            if (result <= 0) {
                return send_result(request, command_id, "error", "body_read_failed",
                                   "500 Internal Server Error");
            }
            received += static_cast<size_t>(result);
        }

        int64_t timestamp = 0;
        const std::time_t now = std::time(nullptr);
        if (!parse_timestamp(timestamp_text, timestamp) || now < 1704067200 ||
            std::llabs(static_cast<int64_t>(now) - timestamp) > kTimestampSkewSeconds) {
            record_auth_failure(now_us);
            return send_result(request, command_id, "rejected", "authentication_failed", "401 Unauthorized");
        }

        if (!verify_signature(command_id, timestamp_text, nonce, signature, body)) {
            record_auth_failure(now_us);
            return send_result(request, command_id, "rejected", "authentication_failed", "401 Unauthorized");
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (is_replay_locked(command_id, nonce, now_us)) {
                return send_result(request, command_id, "rejected", "replay_detected", "409 Conflict");
            }
            remember_locked(command_id, nonce, now_us);
            failure_count_ = 0;
            failure_window_started_us_ = 0;
        }

        cJSON* root = cJSON_ParseWithLength(body.data(), body.size());
        if (root == nullptr || !cJSON_IsObject(root)) {
            cJSON_Delete(root);
            return send_result(request, command_id, "rejected", "invalid_json", "400 Bad Request");
        }
        cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");
        const CommandType command_type =
            cJSON_IsString(type) && type->valuestring != nullptr ? parse_command_type(type->valuestring)
                                                                 : CommandType::Unknown;
        cJSON* wake = cJSON_GetObjectItemCaseSensitive(root, "wake");
        const bool wake_requested = cJSON_IsTrue(wake);
        cJSON_Delete(root);
        if (command_type == CommandType::Unknown) {
            return send_result(request, command_id, "rejected", "unknown_command", "400 Bad Request");
        }
        if (command_type == CommandType::Speak) {
            return send_result(request, command_id, "rejected", "speech_endpoint_required",
                               "400 Bad Request");
        }
        const CommandValidationResult validation =
            ClaudeCommandExecutor::GetInstance().Validate(command_type, body);
        if (!validation.valid) {
            const char* status = std::strcmp(validation.error_code, "command_not_implemented") == 0
                                     ? "503 Service Unavailable"
                                     : "400 Bad Request";
            return send_result(request, command_id, "rejected", validation.error_code, status);
        }

        ESP_LOGI(kTag, "Command authenticated: id=%s", command_id.c_str());
        ArbitrationRequest arbitration_request = {
            .command_id = command_id,
            .type = command_type,
            .body = body,
            .action_cancel = validation.action_cancel,
            .wake = wake_requested,
            .low_power_light = command_type == CommandType::SetLight &&
                               ClaudeCommandExecutor::GetInstance().IsLowPowerLight(body),
            .ttl_ms = validation.ttl_ms,
        };
        const ArbitrationResult arbitration =
            ClaudeCommandArbiter::GetInstance().Route(arbitration_request);
        if (arbitration.action == ArbitrationAction::Queue) {
            return send_result(request, command_id, "queued", "", "202 Accepted");
        }
        if (arbitration.action == ArbitrationAction::Reject) {
            return send_result(request, command_id, "rejected", arbitration.error_code, "409 Conflict");
        }
        if (std::strcmp(arbitration.error_code, "low_power_limited") == 0 &&
            !arbitration_request.low_power_light) {
            return send_result(request, command_id, "rejected", "low_power_light_required",
                               "409 Conflict");
        }
        if (command_type == CommandType::TakePhoto) {
            return ClaudeCameraCapture::GetInstance().Handle(request, command_id);
        }
        if (command_type == CommandType::GetStatus) {
            return send_status(request, command_id);
        }
        if (!ClaudeCommandExecutor::GetInstance().Dispatch(std::move(arbitration_request))) {
            return send_result(request, command_id, "rejected", "command_not_implemented",
                               "503 Service Unavailable");
        }
        return send_result(request, command_id, "accepted", "", "202 Accepted");
    }

    esp_err_t HandleSpeech(httpd_req_t* request)
    {
        const int64_t now_us = esp_timer_get_time();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (blocked_until_us_ > now_us) {
                return send_result(request, "", "rejected", "rate_limited", "429 Too Many Requests");
            }
        }

        const size_t content_length = request->content_len > 0
                                          ? static_cast<size_t>(request->content_len)
                                          : 0;
        if (content_length < 4 + kMinSpeechAudioBytes ||
            content_length > 4 + kMaxBodyBytes + kMaxSpeechAudioBytes) {
            return send_result(request, "", "rejected", "body_size_invalid", "400 Bad Request");
        }

        std::string command_id;
        std::string timestamp_text;
        std::string nonce;
        std::string signature;
        if (!read_header(request, "X-StackChan-Command-Id", kMaxCommandIdBytes, command_id) ||
            !read_header(request, "X-StackChan-Timestamp", 20, timestamp_text) ||
            !read_header(request, "X-StackChan-Nonce", kMaxNonceBytes, nonce) ||
            !read_header(request, "X-StackChan-Signature", 64, signature) ||
            !valid_token(command_id, 8, kMaxCommandIdBytes, false) ||
            !valid_token(nonce, 16, kMaxNonceBytes, true)) {
            record_auth_failure(now_us);
            return send_result(request, command_id, "rejected", "authentication_failed", "401 Unauthorized");
        }

        std::array<uint8_t, 4> metadata_size_bytes{};
        if (!recv_exact(request, metadata_size_bytes.data(), metadata_size_bytes.size())) {
            return send_result(request, command_id, "error", "body_read_failed",
                               "500 Internal Server Error");
        }
        const size_t metadata_size =
            (static_cast<size_t>(metadata_size_bytes[0]) << 24) |
            (static_cast<size_t>(metadata_size_bytes[1]) << 16) |
            (static_cast<size_t>(metadata_size_bytes[2]) << 8) |
            static_cast<size_t>(metadata_size_bytes[3]);
        if (metadata_size == 0 || metadata_size > kMaxBodyBytes ||
            metadata_size + 4 + kMinSpeechAudioBytes > content_length) {
            return send_result(request, command_id, "rejected", "speech_envelope_invalid",
                               "400 Bad Request");
        }
        const size_t audio_size = content_length - 4 - metadata_size;
        if (audio_size > kMaxSpeechAudioBytes) {
            return send_result(request, command_id, "rejected", "speech_audio_too_large",
                               "400 Bad Request");
        }

        std::string metadata(metadata_size, '\0');
        auto audio = SpeechAudioPayload::Create(audio_size);
        if (!audio) {
            return send_result(request, command_id, "error", "speech_audio_allocation_failed",
                               "503 Service Unavailable");
        }

        mbedtls_sha256_context hash_context;
        mbedtls_sha256_init(&hash_context);
        mbedtls_sha256_starts(&hash_context, 0);
        mbedtls_sha256_update(&hash_context, metadata_size_bytes.data(), metadata_size_bytes.size());
        if (!recv_exact(request, reinterpret_cast<uint8_t*>(metadata.data()), metadata.size())) {
            mbedtls_sha256_free(&hash_context);
            return send_result(request, command_id, "error", "body_read_failed",
                               "500 Internal Server Error");
        }
        mbedtls_sha256_update(&hash_context,
                              reinterpret_cast<const unsigned char*>(metadata.data()), metadata.size());
        if (!recv_exact(request, audio->data(), audio->size())) {
            mbedtls_sha256_free(&hash_context);
            return send_result(request, command_id, "error", "body_read_failed",
                               "500 Internal Server Error");
        }
        mbedtls_sha256_update(&hash_context, audio->data(), audio->size());
        std::array<unsigned char, 32> body_digest{};
        mbedtls_sha256_finish(&hash_context, body_digest.data());
        mbedtls_sha256_free(&hash_context);

        int64_t timestamp = 0;
        const std::time_t now = std::time(nullptr);
        if (!parse_timestamp(timestamp_text, timestamp) || now < 1704067200 ||
            std::llabs(static_cast<int64_t>(now) - timestamp) > kTimestampSkewSeconds ||
            !verify_signature_digest(kSpeechPath, command_id, timestamp_text, nonce, signature,
                                     body_digest)) {
            record_auth_failure(now_us);
            return send_result(request, command_id, "rejected", "authentication_failed", "401 Unauthorized");
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (is_replay_locked(command_id, nonce, now_us)) {
                return send_result(request, command_id, "rejected", "replay_detected", "409 Conflict");
            }
            remember_locked(command_id, nonce, now_us);
            failure_count_ = 0;
            failure_window_started_us_ = 0;
        }

        cJSON* root = cJSON_ParseWithLength(metadata.data(), metadata.size());
        cJSON* type = root != nullptr ? cJSON_GetObjectItemCaseSensitive(root, "type") : nullptr;
        if (!cJSON_IsObject(root) || !cJSON_IsString(type) || type->valuestring == nullptr ||
            std::strcmp(type->valuestring, "speak") != 0) {
            cJSON_Delete(root);
            return send_result(request, command_id, "rejected", "speech_envelope_invalid",
                               "400 Bad Request");
        }
        cJSON* wake = cJSON_GetObjectItemCaseSensitive(root, "wake");
        const bool wake_requested = cJSON_IsTrue(wake);
        cJSON_Delete(root);

        const CommandValidationResult validation =
            ClaudeCommandExecutor::GetInstance().Validate(CommandType::Speak, metadata);
        if (!validation.valid) {
            return send_result(request, command_id, "rejected", validation.error_code, "400 Bad Request");
        }
        const char* audio_error = "";
        if (!ClaudeCommandExecutor::GetInstance().ValidateSpeechAudio(*audio, audio_error)) {
            return send_result(request, command_id, "rejected", audio_error, "400 Bad Request");
        }

        ArbitrationRequest arbitration_request = {
            .command_id = command_id,
            .type = CommandType::Speak,
            .body = metadata,
            .speech_audio = std::move(audio),
            .speech_characters = validation.speech_characters,
            .wake = wake_requested,
            .ttl_ms = validation.ttl_ms,
        };
        const ArbitrationResult arbitration =
            ClaudeCommandArbiter::GetInstance().Route(arbitration_request);
        if (arbitration.action == ArbitrationAction::Queue) {
            return send_result(request, command_id, "queued", "", "202 Accepted");
        }
        if (arbitration.action == ArbitrationAction::Reject) {
            return send_result(request, command_id, "rejected", arbitration.error_code, "409 Conflict");
        }
        if (!ClaudeCommandExecutor::GetInstance().Dispatch(std::move(arbitration_request))) {
            return send_result(request, command_id, "rejected", "speech_busy", "409 Conflict");
        }
        return send_result(request, command_id, "accepted", "", "202 Accepted");
    }

    static bool recv_exact(httpd_req_t* request, uint8_t* output, size_t size)
    {
        size_t received = 0;
        while (received < size) {
            const int result =
                httpd_req_recv(request, reinterpret_cast<char*>(output + received), size - received);
            if (result <= 0) {
                return false;
            }
            received += static_cast<size_t>(result);
        }
        return true;
    }

    static bool read_header(httpd_req_t* request, const char* name, size_t max_length, std::string& output)
    {
        const size_t length = httpd_req_get_hdr_value_len(request, name);
        if (length == 0 || length > max_length) {
            return false;
        }
        output.resize(length);
        std::array<char, kMaxNonceBytes + 1> buffer{};
        if (length >= buffer.size() ||
            httpd_req_get_hdr_value_str(request, name, buffer.data(), length + 1) != ESP_OK) {
            output.clear();
            return false;
        }
        output.assign(buffer.data(), length);
        return true;
    }

    static bool valid_token(std::string_view value, size_t min_length, size_t max_length, bool hex_only)
    {
        if (value.size() < min_length || value.size() > max_length) {
            return false;
        }
        for (const unsigned char ch : value) {
            if (hex_only) {
                if (!is_hex(ch)) {
                    return false;
                }
            } else if (!(std::isalnum(ch) || ch == '-')) {
                return false;
            }
        }
        return true;
    }

    static bool parse_timestamp(const std::string& value, int64_t& timestamp)
    {
        errno = 0;
        char* end = nullptr;
        const long long parsed = std::strtoll(value.c_str(), &end, 10);
        if (errno != 0 || end == value.c_str() || *end != '\0' || parsed <= 0) {
            return false;
        }
        timestamp = parsed;
        return true;
    }

    bool verify_signature(const std::string& command_id, const std::string& timestamp, const std::string& nonce,
                          const std::string& signature, const std::string& body) const
    {
        std::array<unsigned char, 32> body_digest{};
        if (mbedtls_sha256(reinterpret_cast<const unsigned char*>(body.data()), body.size(), body_digest.data(), 0) !=
            0) {
            return false;
        }
        const std::string body_hash = encode_hex(body_digest.data(), body_digest.size());
        const std::string canonical = std::string("POST\n") + kCommandPath + "\n" + command_id + "\n" + timestamp +
                                      "\n" + nonce + "\n" + body_hash;
        return verify_canonical_signature(canonical, signature);
    }

    bool verify_signature_digest(const char* path, const std::string& command_id,
                                 const std::string& timestamp, const std::string& nonce,
                                 const std::string& signature,
                                 const std::array<unsigned char, 32>& body_digest) const
    {
        const std::string body_hash = encode_hex(body_digest.data(), body_digest.size());
        const std::string canonical = std::string("POST\n") + path + "\n" + command_id + "\n" + timestamp +
                                      "\n" + nonce + "\n" + body_hash;
        return verify_canonical_signature(canonical, signature);
    }

    bool verify_canonical_signature(const std::string& canonical,
                                    const std::string& signature) const
    {
        std::array<unsigned char, 32> expected{};
        const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
        if (md == nullptr ||
            mbedtls_md_hmac(md, key_.data(), key_.size(),
                            reinterpret_cast<const unsigned char*>(canonical.data()), canonical.size(),
                            expected.data()) != 0) {
            return false;
        }

        std::array<unsigned char, 32> provided{};
        return decode_hex(signature, provided.data(), provided.size()) &&
               constant_time_equal(expected.data(), provided.data(), expected.size());
    }

    bool is_replay_locked(const std::string& command_id, const std::string& nonce, int64_t now_us)
    {
        for (auto& entry : replay_entries_) {
            if (entry.seen_at_us == 0 || now_us - entry.seen_at_us > kReplayWindowUs) {
                entry.seen_at_us = 0;
                continue;
            }
            if (command_id == entry.command_id.data() || nonce == entry.nonce.data()) {
                return true;
            }
        }
        return false;
    }

    void remember_locked(const std::string& command_id, const std::string& nonce, int64_t now_us)
    {
        ReplayEntry& entry = replay_entries_[next_replay_entry_++ % replay_entries_.size()];
        std::snprintf(entry.command_id.data(), entry.command_id.size(), "%s", command_id.c_str());
        std::snprintf(entry.nonce.data(), entry.nonce.size(), "%s", nonce.c_str());
        entry.seen_at_us = now_us;
    }

    void record_auth_failure(int64_t now_us)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failure_window_started_us_ == 0 || now_us - failure_window_started_us_ > kFailureWindowUs) {
            failure_window_started_us_ = now_us;
            failure_count_ = 0;
        }
        if (++failure_count_ >= kMaxFailuresPerWindow) {
            blocked_until_us_ = now_us + kFailureCooldownUs;
            failure_count_ = 0;
            failure_window_started_us_ = 0;
        }
    }

    static esp_err_t send_result(httpd_req_t* request, const std::string& command_id, const char* state,
                                 const char* error_code, const char* status)
    {
        char response[256];
        const std::string accepted_at = std::to_string(static_cast<int64_t>(std::time(nullptr)));
        const char* safe_state = state != nullptr ? state : "";
        const char* safe_error_code = error_code != nullptr ? error_code : "";
        const int length =
            std::snprintf(response, sizeof(response),
                          "{\"command_id\":\"%s\",\"accepted_at\":%s,\"final_state\":\"%s\","
                          "\"error_code\":\"%s\"}",
                          command_id.c_str(), accepted_at.c_str(), safe_state, safe_error_code);
        httpd_resp_set_type(request, "application/json");
        httpd_resp_set_status(request, status);
        return httpd_resp_send(request, response, length > 0 ? length : 0);
    }

    static esp_err_t send_status(httpd_req_t* request, const std::string& command_id)
    {
        auto& motion = GetStackChan().motion();
        const RuntimeState runtime_state =
            ClaudeCommandArbiter::GetInstance().CurrentRuntimeState();
        char response[512];
        const long long accepted_at = static_cast<long long>(std::time(nullptr));
        const int length = std::snprintf(
            response, sizeof(response),
            "{\"command_id\":\"%s\",\"accepted_at\":%lld,\"final_state\":\"done\","
            "\"error_code\":\"\",\"result\":{\"firmware_version\":\"1.4.2\","
            "\"runtime_state\":\"%s\",\"yaw\":%d,\"pitch\":%d,\"battery_percent\":%u,"
            "\"charging\":%s}}",
            command_id.c_str(), accepted_at, runtime_state_name(runtime_state),
            motion.getCurrentYawAngle() / 10, motion.getCurrentPitchAngle() / 10,
            static_cast<unsigned>(GetHAL().getBatteryLevel()),
            GetHAL().isBatteryCharging() ? "true" : "false");
        httpd_resp_set_type(request, "application/json");
        httpd_resp_set_status(request, "200 OK");
        return httpd_resp_send(request, response, length > 0 ? length : 0);
    }

    static bool is_hex(unsigned char value)
    {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') ||
               (value >= 'A' && value <= 'F');
    }

    static uint8_t hex_value(unsigned char value)
    {
        if (value >= '0' && value <= '9') {
            return value - '0';
        }
        if (value >= 'a' && value <= 'f') {
            return value - 'a' + 10;
        }
        return value - 'A' + 10;
    }

    static bool decode_hex(std::string_view encoded, unsigned char* output, size_t output_size)
    {
        if (encoded.size() != output_size * 2) {
            return false;
        }
        for (size_t i = 0; i < output_size; ++i) {
            const unsigned char high = encoded[i * 2];
            const unsigned char low = encoded[i * 2 + 1];
            if (!is_hex(high) || !is_hex(low)) {
                return false;
            }
            output[i] = static_cast<unsigned char>((hex_value(high) << 4) | hex_value(low));
        }
        return true;
    }

    static std::string encode_hex(const unsigned char* data, size_t size)
    {
        constexpr char digits[] = "0123456789abcdef";
        std::string encoded(size * 2, '0');
        for (size_t i = 0; i < size; ++i) {
            encoded[i * 2] = digits[data[i] >> 4];
            encoded[i * 2 + 1] = digits[data[i] & 0x0f];
        }
        return encoded;
    }

    static bool constant_time_equal(const unsigned char* left, const unsigned char* right, size_t size)
    {
        unsigned char difference = 0;
        for (size_t i = 0; i < size; ++i) {
            difference |= left[i] ^ right[i];
        }
        return difference == 0;
    }

    httpd_handle_t server_ = nullptr;
    std::array<unsigned char, 32> key_{};
    std::array<ReplayEntry, kReplayEntryCount> replay_entries_{};
    size_t next_replay_entry_ = 0;
    std::mutex mutex_;
    uint8_t failure_count_ = 0;
    int64_t failure_window_started_us_ = 0;
    int64_t blocked_until_us_ = 0;
};

}  // namespace

void init_adapter()
{
    Adapter::GetInstance().Start();
}

}  // namespace claude
