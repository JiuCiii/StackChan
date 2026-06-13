/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace firmware_install {

enum class Role {
    Main,
    AppCenter,
};

struct Manifest {
    uint32_t schema = 0;
    uint32_t release_sequence = 0;
    size_t image_size = 0;
    std::string product;
    std::string role;
    std::string upstream_version;
    std::string upstream_commit;
    std::string extension_version;
    std::string image_url;
    std::string image_sha256;
};

const char* role_name(Role role);

bool fetch_and_verify_manifest(const std::string& manifest_url, Role expected_role, Manifest& manifest,
                               std::string& error);

bool stage_release_sequence(uint32_t release_sequence);
void confirm_pending_release();

}  // namespace firmware_install
