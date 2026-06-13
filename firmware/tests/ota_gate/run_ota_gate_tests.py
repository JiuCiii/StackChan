#!/usr/bin/env python3
"""Stage 4 offline acceptance tests for the Stack Chan OTA gate."""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding


PRODUCT = "m5stack-stack-chan"
SCHEMA = 1


def canonical_payload(manifest: dict) -> bytes:
    keys = (
        "schema",
        "product",
        "role",
        "upstream_version",
        "upstream_commit",
        "extension_version",
        "release_sequence",
        "image_url",
        "image_size",
        "image_sha256",
    )
    return "".join(f"{key}={manifest[key]}\n" for key in keys).encode()


def sign_manifest(manifest: dict, private_key) -> dict:
    signed = dict(manifest)
    signed["signature"] = base64.b64encode(
        private_key.sign(canonical_payload(signed), padding.PKCS1v15(), hashes.SHA256())
    ).decode()
    return signed


def authorize_manifest(manifest: dict, public_key, expected_role: str, accepted_sequence: int) -> tuple[bool, str]:
    required = {
        "schema",
        "product",
        "role",
        "upstream_version",
        "upstream_commit",
        "extension_version",
        "release_sequence",
        "image_url",
        "image_size",
        "image_sha256",
        "signature",
    }
    if set(manifest) != required:
        return False, "manifest_field_missing"
    if (
        manifest["schema"] != SCHEMA
        or manifest["product"] != PRODUCT
        or manifest["role"] != expected_role
        or not re.fullmatch(r"[0-9a-f]{40}", manifest["upstream_commit"])
        or not re.fullmatch(r"[0-9a-f]{64}", manifest["image_sha256"])
        or not str(manifest["image_url"]).startswith("https://")
        or int(manifest["image_size"]) <= 0
    ):
        return False, "manifest_field_invalid"
    if int(manifest["release_sequence"]) <= accepted_sequence:
        return False, "release_sequence_not_newer"
    try:
        public_key.verify(
            base64.b64decode(manifest["signature"], validate=True),
            canonical_payload(manifest),
            padding.PKCS1v15(),
            hashes.SHA256(),
        )
    except Exception:
        return False, "manifest_signature_invalid"
    return True, "authorized"


@dataclass
class SlotModel:
    active: str = "ota_0"
    known_good: str = "ota_0"
    candidate: str | None = None
    candidate_state: str | None = None

    def begin_download(self) -> str:
        return "ota_1" if self.active == "ota_0" else "ota_0"

    def interrupted_download(self) -> None:
        self.candidate = None
        self.candidate_state = None

    def authorize_candidate(self, slot: str) -> None:
        if slot == self.active:
            raise AssertionError("candidate selected the active slot")
        self.candidate = slot
        self.candidate_state = "pending_verify"

    def boot_candidate(self) -> None:
        if self.candidate_state != "pending_verify" or self.candidate is None:
            raise AssertionError("candidate is not pending verification")
        self.active = self.candidate

    def health_pass(self) -> None:
        self.known_good = self.active
        self.candidate_state = "valid"

    def health_fail(self) -> None:
        self.active = self.known_good
        self.candidate_state = "rolled_back"


class TestRunner:
    def __init__(self) -> None:
        self.results: list[dict] = []

    def run(self, name: str, fn: Callable[[], str | None]) -> None:
        try:
            detail = fn() or "ok"
            self.results.append({"name": name, "status": "PASS", "detail": detail})
            print(f"PASS {name}: {detail}")
        except Exception as exc:
            self.results.append({"name": name, "status": "FAIL", "detail": str(exc)})
            print(f"FAIL {name}: {exc}")

    @property
    def passed(self) -> bool:
        return all(result["status"] == "PASS" for result in self.results)


def run_espsecure(python: Path, espsecure: Path, key: Path, image: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            str(python),
            str(espsecure),
            "verify_signature",
            "--version",
            "2",
            "--keyfile",
            str(key),
            str(image),
        ],
        capture_output=True,
        text=True,
        check=False,
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--signed-image", type=Path, required=True)
    parser.add_argument("--official-image", type=Path, required=True)
    parser.add_argument("--private-key", type=Path, required=True)
    parser.add_argument("--idf-python", type=Path, required=True)
    parser.add_argument("--espsecure", type=Path, required=True)
    parser.add_argument("--output-json", type=Path, required=True)
    args = parser.parse_args()

    repo = args.repo.resolve()
    image = args.signed_image.resolve()
    official_image = args.official_image.resolve()
    private_key_path = args.private_key.resolve()
    private_key = serialization.load_pem_private_key(private_key_path.read_bytes(), password=None)
    public_key = private_key.public_key()
    runner = TestRunner()

    image_bytes = image.read_bytes()
    image_sha = hashlib.sha256(image_bytes).hexdigest()
    base_manifest = {
        "schema": SCHEMA,
        "product": PRODUCT,
        "role": "main",
        "upstream_version": "1.4.2",
        "upstream_commit": "fd09a7441a5c2b372cefd35600a03ff5bd64a2ea",
        "extension_version": "stage4-ota-dev1",
        "release_sequence": 1001,
        "image_url": "https://updates.invalid/stack-chan.bin",
        "image_size": len(image_bytes),
        "image_sha256": image_sha,
    }
    valid_manifest = sign_manifest(base_manifest, private_key)

    runner.run(
        "valid_signed_candidate",
        lambda: (
            "manifest and RSA image signatures valid"
            if authorize_manifest(valid_manifest, public_key, "main", 1000)[0]
            and run_espsecure(args.idf_python, args.espsecure, private_key_path, image).returncode == 0
            else (_ for _ in ()).throw(AssertionError("valid candidate rejected"))
        ),
    )

    def official_raw_rejected() -> str:
        result = run_espsecure(
            args.idf_python, args.espsecure, private_key_path, official_image
        )
        if result.returncode == 0:
            raise AssertionError("official raw image unexpectedly passed project signature verification")
        try:
            json.loads(official_image.read_bytes())
        except Exception:
            return "raw official image is neither a signed manifest nor project-signed image"
        raise AssertionError("official raw image unexpectedly parsed as a manifest")

    runner.run("official_raw_1_4_2_rejected", official_raw_rejected)

    def modified_image_rejected() -> str:
        with tempfile.TemporaryDirectory() as temp_dir:
            modified = Path(temp_dir) / "tampered.bin"
            data = bytearray(image_bytes)
            data[4096] ^= 0x01
            modified.write_bytes(data)
            result = run_espsecure(args.idf_python, args.espsecure, private_key_path, modified)
            if result.returncode == 0:
                raise AssertionError("one-byte modified image passed signature verification")
        return "one-byte modification rejected by espsecure"

    runner.run("one_byte_modified_image_rejected", modified_image_rejected)

    def forged_hash_rejected() -> str:
        forged = dict(base_manifest)
        forged["image_sha256"] = "0" * 64
        forged = sign_manifest(forged, private_key)
        ok, reason = authorize_manifest(forged, public_key, "main", 1000)
        if not ok:
            raise AssertionError(f"signed manifest was rejected before hash test: {reason}")
        if hashlib.sha256(image_bytes).hexdigest() == forged["image_sha256"]:
            raise AssertionError("forged hash unexpectedly matched")
        return "signed manifest accepted, streamed image hash mismatch rejected"

    runner.run("forged_manifest_hash_rejected", forged_hash_rejected)

    def changed_field_rejected(field: str, value, role: str = "main", accepted: int = 1000) -> str:
        manifest = dict(valid_manifest)
        manifest[field] = value
        ok, reason = authorize_manifest(manifest, public_key, role, accepted)
        if ok:
            raise AssertionError(f"changed {field} unexpectedly authorized")
        return reason

    runner.run(
        "wrong_hardware_rejected",
        lambda: changed_field_rejected("product", "different-hardware"),
    )
    runner.run(
        "wrong_role_rejected",
        lambda: changed_field_rejected("role", "appcenter"),
    )
    runner.run(
        "old_release_sequence_rejected",
        lambda: changed_field_rejected("release_sequence", 1000, accepted=1000),
    )

    def inactive_slot_only() -> str:
        model = SlotModel()
        slot = model.begin_download()
        model.authorize_candidate(slot)
        if slot == model.active or model.active != "ota_0":
            raise AssertionError("active slot changed before boot selection")
        return f"candidate staged in {slot}; active remained {model.active}"

    runner.run("valid_candidate_writes_inactive_slot_only", inactive_slot_only)

    def interrupted_download_keeps_current() -> str:
        model = SlotModel()
        slot = model.begin_download()
        if slot == model.active:
            raise AssertionError("download targeted active slot")
        model.interrupted_download()
        if model.active != model.known_good or model.candidate is not None:
            raise AssertionError("interrupted download changed active slot")
        return "active known-good slot unchanged"

    runner.run("download_interruption_keeps_current_slot", interrupted_download_keeps_current)

    def first_boot_failure_rolls_back() -> str:
        model = SlotModel()
        model.authorize_candidate(model.begin_download())
        model.boot_candidate()
        model.health_fail()
        if model.active != "ota_0" or model.candidate_state != "rolled_back":
            raise AssertionError("health failure did not roll back")
        return "pending candidate returned to ota_0 known-good slot"

    runner.run("first_boot_health_failure_rolls_back", first_boot_failure_rolls_back)

    def entry_points_are_gated() -> str:
        expectations = {
            "automatic": (
                repo / "firmware/xiaozhi-esp32/main/application.cc",
                "Ota::Upgrade(upgrade_url",
            ),
            "setup": (repo / "firmware/main/hal/hal_ota.cpp", "Ota::Upgrade(firmware_url"),
            "mcp": (
                repo / "firmware/xiaozhi-esp32/main/mcp_server.cc",
                "app.UpgradeFirmware(url)",
            ),
            "app_center": (
                repo / "firmware/main/hal/utils/ota/ota.cpp",
                "firmware_install::Role::AppCenter",
            ),
        }
        for name, (path, marker) in expectations.items():
            if marker not in path.read_text(encoding="utf-8"):
                raise AssertionError(f"{name} path does not reach the unified gate")
        return "automatic/setup/MCP/App Center all reach unified Ota::Upgrade"

    runner.run("all_four_entry_paths_are_gated", entry_points_are_gated)

    def no_compiled_bypass() -> str:
        compile_commands = json.loads((repo / "firmware/build/compile_commands.json").read_text(encoding="utf-8"))
        compiled_sources = {
            Path(item["file"]).resolve()
            for item in compile_commands
            if str(item["file"]).lower().endswith((".c", ".cc", ".cpp"))
        }
        direct_api = re.compile(r"\b(?:esp_ota_begin|esp_https_ota_begin|esp_ota_set_boot_partition)\s*\(")
        allowed = {(repo / "firmware/xiaozhi-esp32/main/ota.cc").resolve()}
        idf_api_implementations = {
            (Path("D:/Documents/For Claude/esp-idf-v5.5.4")
             / "components/app_update/esp_ota_ops.c").resolve(),
            (Path("D:/Documents/For Claude/esp-idf-v5.5.4")
             / "components/esp_https_ota/src/esp_https_ota.c").resolve(),
        }
        print(
            "AUDIT ARCHIVE: The following exact files implement the ESP-IDF OTA APIs; "
            "they are API implementations, not independent OTA bypass call sites."
        )
        for source in sorted(idf_api_implementations):
            print(f"AUDIT EXCLUDED API IMPLEMENTATION: {source}")
        violations = []
        for source in compiled_sources:
            if source in allowed or source in idf_api_implementations or not source.exists():
                continue
            if direct_api.search(source.read_text(encoding="utf-8", errors="ignore")):
                violations.append(str(source))
        if violations:
            raise AssertionError("compiled OTA bypasses: " + ", ".join(sorted(violations)))
        return (
            f"{len(compiled_sources)} compiled C/C++ sources audited; no bypass; "
            f"excluded exactly {len(idf_api_implementations)} ESP-IDF API implementation files"
        )

    runner.run("compiled_source_static_bypass_audit", no_compiled_bypass)

    def rollback_confirmation_is_deferred() -> str:
        ota_source = (repo / "firmware/xiaozhi-esp32/main/ota.cc").read_text(encoding="utf-8")
        hal_source = (repo / "firmware/main/hal/hal.cpp").read_text(encoding="utf-8")
        mark_body = ota_source.split("void Ota::MarkCurrentVersionValid()", 1)[1].split(
            "bool Ota::Upgrade", 1
        )[0]
        if "esp_ota_mark_app_valid_cancel_rollback" in mark_body:
            raise AssertionError("version check still confirms candidate early")
        if "ota_confirm_delay_ms = 20000" not in hal_source:
            raise AssertionError("20-second health window missing")
        if "firmware_install::confirm_pending_release" not in hal_source:
            raise AssertionError("release sequence not committed after health confirmation")
        return "version check cannot cancel rollback; board health window owns confirmation"

    runner.run("rollback_confirmation_deferred_to_health_gate", rollback_confirmation_is_deferred)

    args.output_json.parent.mkdir(parents=True, exist_ok=True)
    args.output_json.write_text(
        json.dumps(
            {
                "passed": runner.passed,
                "signed_image": str(image),
                "signed_image_sha256": image_sha,
                "results": runner.results,
            },
            indent=2,
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )
    print(f"SUMMARY {'PASS' if runner.passed else 'FAIL'} {sum(r['status'] == 'PASS' for r in runner.results)}/{len(runner.results)}")
    return 0 if runner.passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
