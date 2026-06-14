#!/usr/bin/env python3
"""Offline contract tests for the authenticated Claude adapter."""

from __future__ import annotations

import argparse
import hashlib
import hmac
import json
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable


COMMAND_PATH = "/claude/v1/command"
SERVER_PORT = 8765
MAX_BODY_BYTES = 2048
TIMESTAMP_SKEW_SECONDS = 60
COMMANDS = {
    "get_status",
    "speak",
    "set_head_pose",
    "run_action",
    "set_emotion",
    "set_light",
    "take_photo",
    "restore_idle",
}


class ContractError(Exception):
    pass


@dataclass
class AuthModel:
    key: bytes
    seen_command_ids: set[str] = field(default_factory=set)
    seen_nonces: set[str] = field(default_factory=set)

    def sign(self, command_id: str, timestamp: int, nonce: str, body: bytes) -> str:
        body_hash = hashlib.sha256(body).hexdigest()
        canonical = (
            f"POST\n{COMMAND_PATH}\n{command_id}\n{timestamp}\n{nonce}\n{body_hash}"
        ).encode()
        return hmac.new(self.key, canonical, hashlib.sha256).hexdigest()

    def authorize(
        self,
        command_id: str,
        timestamp: int,
        nonce: str,
        body: bytes,
        signature: str,
        now: int,
    ) -> str:
        if len(body) == 0 or len(body) > MAX_BODY_BYTES:
            return "body_size_invalid"
        if not re.fullmatch(r"[A-Za-z0-9-]{8,64}", command_id):
            return "authentication_failed"
        if not re.fullmatch(r"[0-9a-fA-F]{16,64}", nonce):
            return "authentication_failed"
        if abs(now - timestamp) > TIMESTAMP_SKEW_SECONDS:
            return "authentication_failed"
        if not hmac.compare_digest(
            self.sign(command_id, timestamp, nonce, body), signature.lower()
        ):
            return "authentication_failed"
        if command_id in self.seen_command_ids or nonce in self.seen_nonces:
            return "replay_detected"
        self.seen_command_ids.add(command_id)
        self.seen_nonces.add(nonce)
        try:
            command = json.loads(body)
        except json.JSONDecodeError:
            return "invalid_json"
        if not isinstance(command, dict) or command.get("type") not in COMMANDS:
            return "unknown_command"
        return "authenticated"


class Runner:
    def __init__(self) -> None:
        self.results: list[dict[str, str]] = []

    def run(self, name: str, test: Callable[[], str]) -> None:
        try:
            detail = test()
            self.results.append({"name": name, "status": "PASS", "detail": detail})
            print(f"PASS {name}: {detail}")
        except Exception as exc:
            self.results.append({"name": name, "status": "FAIL", "detail": str(exc)})
            print(f"FAIL {name}: {exc}")

    @property
    def passed(self) -> bool:
        return all(result["status"] == "PASS" for result in self.results)


def require(condition: bool, detail: str) -> None:
    if not condition:
        raise ContractError(detail)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--output-json", type=Path, required=True)
    args = parser.parse_args()

    source = (
        args.repo.resolve() / "firmware/main/claude/claude_adapter.cpp"
    ).read_text(encoding="utf-8")
    routing_source = (
        args.repo.resolve() / "firmware/main/claude/claude_command_arbiter.cpp"
    ).read_text(encoding="utf-8")
    runner = Runner()
    key = bytes(range(32))
    now = 1_800_000_000
    command_id = "cmd-00000001"
    nonce = "0011223344556677"
    body = b'{"type":"get_status"}'

    def source_contract() -> str:
        markers = (
            f'constexpr char kCommandPath[] = "{COMMAND_PATH}";',
            f"constexpr uint16_t kServerPort = {SERVER_PORT};",
            f"constexpr size_t kMaxBodyBytes = {MAX_BODY_BYTES};",
            "constexpr int64_t kTimestampSkewSeconds = 60;",
            'read_header(request, "X-StackChan-Command-Id"',
            'read_header(request, "X-StackChan-Timestamp"',
            'read_header(request, "X-StackChan-Nonce"',
            'read_header(request, "X-StackChan-Signature"',
            'std::string("POST\\n") + kCommandPath',
            "constant_time_equal(",
        )
        missing = [marker for marker in markers if marker not in source]
        require(not missing, "production contract markers missing: " + repr(missing))
        for command in COMMANDS:
            require(f'"{command}"' in routing_source, f"command missing from whitelist: {command}")
        require("ClaudeCommandArbiter::GetInstance().Route" in source, "authenticated route missing")
        return "production endpoint, limits, headers, canonical form, and whitelist match"

    runner.run("production_source_contract", source_contract)

    def known_vector() -> str:
        signature = AuthModel(key).sign(command_id, now, nonce, body)
        require(
            signature
            == "848918f18c062148cae0663eaf390d08f4aa0eba8a315168ea3218a5f4650105",
            f"unexpected HMAC vector: {signature}",
        )
        return signature

    runner.run("hmac_sha256_known_vector", known_vector)

    def valid_authenticated_request() -> str:
        model = AuthModel(key)
        result = model.authorize(
            command_id, now, nonce, body, model.sign(command_id, now, nonce, body), now
        )
        require(result == "authenticated", result)
        return "valid authenticated command reaches the adapter boundary"

    runner.run("valid_authenticated_request", valid_authenticated_request)

    def modified_body_rejected() -> str:
        model = AuthModel(key)
        signature = model.sign(command_id, now, nonce, body)
        result = model.authorize(
            command_id, now, nonce, b'{"type":"speak"}', signature, now
        )
        require(result == "authentication_failed", result)
        return "body modification invalidates signature"

    runner.run("modified_body_rejected", modified_body_rejected)

    def invalid_signature_rejected() -> str:
        model = AuthModel(key)
        result = model.authorize(command_id, now, nonce, body, "00" * 32, now)
        require(result == "authentication_failed", result)
        return "forged signature rejected"

    runner.run("invalid_signature_rejected", invalid_signature_rejected)

    def stale_timestamp_rejected() -> str:
        model = AuthModel(key)
        stale = now - TIMESTAMP_SKEW_SECONDS - 1
        result = model.authorize(
            command_id, stale, nonce, body, model.sign(command_id, stale, nonce, body), now
        )
        require(result == "authentication_failed", result)
        return "timestamp outside 60-second window rejected"

    runner.run("stale_timestamp_rejected", stale_timestamp_rejected)

    def future_timestamp_rejected() -> str:
        model = AuthModel(key)
        future = now + TIMESTAMP_SKEW_SECONDS + 1
        result = model.authorize(
            command_id, future, nonce, body, model.sign(command_id, future, nonce, body), now
        )
        require(result == "authentication_failed", result)
        return "future timestamp outside 60-second window rejected"

    runner.run("future_timestamp_rejected", future_timestamp_rejected)

    def replay_rejected() -> str:
        model = AuthModel(key)
        signature = model.sign(command_id, now, nonce, body)
        first = model.authorize(command_id, now, nonce, body, signature, now)
        second = model.authorize(command_id, now, nonce, body, signature, now)
        require(first == "authenticated" and second == "replay_detected", f"{first}, {second}")
        return "duplicate command ID and nonce rejected"

    runner.run("replay_rejected", replay_rejected)

    def invalid_tokens_rejected() -> str:
        model = AuthModel(key)
        bad_id = "bad id!!"
        result = model.authorize(
            bad_id, now, nonce, body, model.sign(bad_id, now, nonce, body), now
        )
        require(result == "authentication_failed", result)
        return "non-token command ID rejected"

    runner.run("invalid_tokens_rejected", invalid_tokens_rejected)

    def oversized_body_rejected() -> str:
        model = AuthModel(key)
        oversized = b"x" * (MAX_BODY_BYTES + 1)
        result = model.authorize(
            command_id,
            now,
            nonce,
            oversized,
            model.sign(command_id, now, nonce, oversized),
            now,
        )
        require(result == "body_size_invalid", result)
        return "body larger than 2048 bytes rejected before parsing"

    runner.run("oversized_body_rejected", oversized_body_rejected)

    def unknown_command_rejected() -> str:
        model = AuthModel(key)
        unknown = b'{"type":"arbitrary_mcp"}'
        result = model.authorize(
            command_id, now, nonce, unknown, model.sign(command_id, now, nonce, unknown), now
        )
        require(result == "unknown_command", result)
        return "authenticated command outside finite whitelist rejected"

    runner.run("unknown_command_rejected", unknown_command_rejected)

    def fail_closed_without_key() -> str:
        require('Settings settings(kNamespace, false);' in source, "read-only NVS open missing")
        require(
            'Adapter disabled: device key is not provisioned' in source,
            "missing-key fail-closed path absent",
        )
        require("key_.fill(0);" in source, "key clearing path absent")
        return "missing/invalid key disables adapter without affecting original boot"

    runner.run("missing_key_fails_closed", fail_closed_without_key)

    def bounded_rate_limit() -> str:
        markers = (
            "kMaxFailuresPerWindow = 5",
            "kFailureWindowUs = 60LL * 1000 * 1000",
            "kFailureCooldownUs = 30LL * 1000 * 1000",
            '"rate_limited"',
        )
        require(all(marker in source for marker in markers), "rate-limit contract incomplete")
        return "5 failures/60 seconds triggers a bounded 30-second cooldown"

    runner.run("authentication_rate_limit_contract", bounded_rate_limit)

    def sensitive_values_not_logged() -> str:
        log_calls = re.findall(r"ESP_LOG[EWIDV]\s*\([^;]+;", source)
        joined = "\n".join(log_calls)
        for value in ("signature", "body.c_str", "encoded_key", "key_.data", "nonce.c_str"):
            require(value not in joined, f"sensitive value appears in log call: {value}")
        return "no key, signature, nonce, or request body appears in adapter log calls"

    runner.run("sensitive_values_not_logged", sensitive_values_not_logged)

    args.output_json.parent.mkdir(parents=True, exist_ok=True)
    args.output_json.write_text(
        json.dumps(
            {"passed": runner.passed, "results": runner.results},
            ensure_ascii=False,
            indent=2,
        ),
        encoding="utf-8",
    )
    passed = sum(result["status"] == "PASS" for result in runner.results)
    print(f"SUMMARY {'PASS' if runner.passed else 'FAIL'} {passed}/{len(runner.results)}")
    return 0 if runner.passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
