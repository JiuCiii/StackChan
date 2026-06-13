/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "firmware_install_policy.h"

#include <board.h>
#include <cJSON.h>
#include <esp_log.h>
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <settings.h>

#include <array>
#include <memory>

namespace firmware_install {
namespace {

constexpr char kTag[] = "FirmwarePolicy";
constexpr char kProduct[] = "m5stack-stack-chan";
constexpr uint32_t kManifestSchema = 1;
constexpr size_t kMaxManifestBytes = 8192;
constexpr char kSettingsNamespace[] = "ota_policy";
constexpr char kAcceptedSequenceKey[] = "accepted_seq";
constexpr char kPendingSequenceKey[] = "pending_seq";

// Development-only Stage 4 key. It must be replaced before candidate release.
constexpr char kManifestPublicKey[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MIIBojANBgkqhkiG9w0BAQEFAAOCAY8AMIIBigKCAYEAqqjgaO+HY96kVcPhR0X9\n"
    "OnaNF8BV66L/5Z8vZ6GXKa0S7nYvn+p7xZBNTsDcoS/9V8MLTT8eoXMApcFgf4iY\n"
    "d/XRXL48s5jG+xnI0UAZSW9l4Uqxppvj9nzavqkA2Ru7fNZlunM85dXLSS702QRz\n"
    "Knbs2M1l6imaMwygy5wXAlTFSfh1noZLycI1aG7xPZjUgiP2k92bXWDnWXuBy4K8\n"
    "HNT3xhD8QZyFGtckd+rzJcZY+yca7pYwvlqheyvrbeKJF7qxgu5pCbHM0SHthDtc\n"
    "vrc5eqYP9ioU1ojXFSBfESLwQ6foRIfjwQw8FEnbfbcrIT0IsvC5CtXChagNQbIM\n"
    "o1X+JUOnHn4z949yGLDQEZE/GgZ/SJiyFuHAZiqPnguc2bXuzn8kQsK4uNlpUr3o\n"
    "K+V3SN2GJCZ4rHfhj99XAzyiVbU+lCmJn69T6ZBlg+Rr32FSxPto0oVyVAEpHOwi\n"
    "DQeUz5+b3HGKMrLiEQcqBOCje1yStk/esypsu907vE0LAgMBAAE=\n"
    "-----END PUBLIC KEY-----\n";

struct JsonDeleter {
    void operator()(cJSON* value) const
    {
        cJSON_Delete(value);
    }
};

using JsonPtr = std::unique_ptr<cJSON, JsonDeleter>;

bool get_string(cJSON* root, const char* key, std::string& output)
{
    cJSON* value = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(value) || value->valuestring == nullptr) {
        return false;
    }
    output = value->valuestring;
    return true;
}

bool get_uint32(cJSON* root, const char* key, uint32_t& output)
{
    cJSON* value = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(value) || value->valuedouble < 0 || value->valuedouble > UINT32_MAX) {
        return false;
    }
    output = static_cast<uint32_t>(value->valuedouble);
    return value->valuedouble == static_cast<double>(output);
}

std::string canonical_payload(const Manifest& manifest)
{
    return "schema=" + std::to_string(manifest.schema) + "\n" +
           "product=" + manifest.product + "\n" +
           "role=" + manifest.role + "\n" +
           "upstream_version=" + manifest.upstream_version + "\n" +
           "upstream_commit=" + manifest.upstream_commit + "\n" +
           "extension_version=" + manifest.extension_version + "\n" +
           "release_sequence=" + std::to_string(manifest.release_sequence) + "\n" +
           "image_url=" + manifest.image_url + "\n" +
           "image_size=" + std::to_string(manifest.image_size) + "\n" +
           "image_sha256=" + manifest.image_sha256 + "\n";
}

bool verify_signature(const Manifest& manifest, const std::string& encoded_signature)
{
    std::array<unsigned char, 512> signature{};
    size_t signature_length = 0;
    if (mbedtls_base64_decode(signature.data(), signature.size(), &signature_length,
                              reinterpret_cast<const unsigned char*>(encoded_signature.data()),
                              encoded_signature.size()) != 0) {
        return false;
    }

    const std::string payload = canonical_payload(manifest);
    std::array<unsigned char, 32> digest{};
    if (mbedtls_sha256(reinterpret_cast<const unsigned char*>(payload.data()), payload.size(), digest.data(), 0) != 0) {
        return false;
    }

    mbedtls_pk_context public_key;
    mbedtls_pk_init(&public_key);
    const int parse_result = mbedtls_pk_parse_public_key(
        &public_key, reinterpret_cast<const unsigned char*>(kManifestPublicKey), sizeof(kManifestPublicKey));
    const int verify_result =
        parse_result == 0
            ? mbedtls_pk_verify(&public_key, MBEDTLS_MD_SHA256, digest.data(), digest.size(), signature.data(),
                                signature_length)
            : parse_result;
    mbedtls_pk_free(&public_key);
    return verify_result == 0;
}

bool is_https_url(const std::string& url)
{
    return url.rfind("https://", 0) == 0;
}

}  // namespace

const char* role_name(Role role)
{
    return role == Role::Main ? "main" : "appcenter";
}

bool fetch_and_verify_manifest(const std::string& manifest_url, Role expected_role, Manifest& manifest,
                               std::string& error)
{
    if (!is_https_url(manifest_url)) {
        error = "manifest_url_must_use_https";
        return false;
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (!http->Open("GET", manifest_url)) {
        error = "manifest_connection_failed";
        return false;
    }
    if (http->GetStatusCode() != 200) {
        error = "manifest_http_status_" + std::to_string(http->GetStatusCode());
        http->Close();
        return false;
    }
    if (http->GetBodyLength() == 0 || http->GetBodyLength() > kMaxManifestBytes) {
        error = "manifest_size_invalid";
        http->Close();
        return false;
    }

    std::string body = http->ReadAll();
    http->Close();
    if (body.empty() || body.size() > kMaxManifestBytes) {
        error = "manifest_size_invalid";
        return false;
    }

    JsonPtr root(cJSON_ParseWithLength(body.data(), body.size()));
    if (!root || !cJSON_IsObject(root.get())) {
        error = "manifest_json_invalid";
        return false;
    }

    uint32_t image_size = 0;
    std::string signature;
    if (!get_uint32(root.get(), "schema", manifest.schema) ||
        !get_string(root.get(), "product", manifest.product) ||
        !get_string(root.get(), "role", manifest.role) ||
        !get_string(root.get(), "upstream_version", manifest.upstream_version) ||
        !get_string(root.get(), "upstream_commit", manifest.upstream_commit) ||
        !get_string(root.get(), "extension_version", manifest.extension_version) ||
        !get_uint32(root.get(), "release_sequence", manifest.release_sequence) ||
        !get_string(root.get(), "image_url", manifest.image_url) ||
        !get_uint32(root.get(), "image_size", image_size) ||
        !get_string(root.get(), "image_sha256", manifest.image_sha256) ||
        !get_string(root.get(), "signature", signature)) {
        error = "manifest_field_missing";
        return false;
    }
    manifest.image_size = image_size;

    if (manifest.schema != kManifestSchema || manifest.product != kProduct ||
        manifest.role != role_name(expected_role) || manifest.upstream_commit.size() != 40 ||
        manifest.image_sha256.size() != 64 || manifest.image_size == 0 || !is_https_url(manifest.image_url)) {
        error = "manifest_field_invalid";
        return false;
    }

    Settings settings(kSettingsNamespace, false);
    const uint32_t accepted_sequence = static_cast<uint32_t>(settings.GetInt(kAcceptedSequenceKey, 0));
    if (manifest.release_sequence <= accepted_sequence) {
        error = "release_sequence_not_newer";
        return false;
    }

    if (!verify_signature(manifest, signature)) {
        error = "manifest_signature_invalid";
        return false;
    }

    ESP_LOGI(kTag, "Authorized %s release %lu for upstream %s", manifest.role.c_str(),
             static_cast<unsigned long>(manifest.release_sequence), manifest.upstream_version.c_str());
    return true;
}

bool stage_release_sequence(uint32_t release_sequence)
{
    Settings settings(kSettingsNamespace, true);
    settings.SetInt(kPendingSequenceKey, static_cast<int>(release_sequence));
    return true;
}

void confirm_pending_release()
{
    Settings settings(kSettingsNamespace, true);
    const int pending_sequence = settings.GetInt(kPendingSequenceKey, 0);
    const int accepted_sequence = settings.GetInt(kAcceptedSequenceKey, 0);
    if (pending_sequence > accepted_sequence) {
        settings.SetInt(kAcceptedSequenceKey, pending_sequence);
    }
    if (pending_sequence != 0) {
        settings.EraseKey(kPendingSequenceKey);
    }
}

}  // namespace firmware_install
