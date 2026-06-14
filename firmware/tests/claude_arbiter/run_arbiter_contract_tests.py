#!/usr/bin/env python3
"""Offline contract tests for the Stage 3 section 6.1 command arbiter."""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path
from typing import Callable


STATES = (
    "Idle",
    "HeadPet",
    "AiListening",
    "AiSpeaking",
    "ClaudeSpeaking",
    "Dance",
    "AppControl",
    "Sleep",
    "Critical",
)
COMMANDS = (
    "Speak",
    "SetHeadPose",
    "RunAction",
    "SetEmotion",
    "SetLight",
    "TakePhoto",
)
EXPECTED = (
    ("Execute", "Execute", "Execute", "Execute", "Execute", "Execute"),
    ("Queue", "RejectState", "RejectState", "Queue", "Queue", "Execute"),
    ("Queue", "RejectState", "RejectState", "RejectState", "Execute", "RejectState"),
    ("Queue", "RejectState", "RejectState", "Merge", "RejectState", "RejectState"),
    ("Queue", "Execute", "RejectState", "Execute", "Execute", "RejectState"),
    ("Queue", "RejectBusy", "RejectBusy", "RejectState", "RejectState", "RejectState"),
    ("Queue", "RejectState", "RejectState", "RejectState", "RejectState", "Execute"),
    ("ExecuteWakeOnly", "RejectState", "RejectState", "RejectState", "ExecuteLowLightOnly", "RejectState"),
    ("RejectState", "RejectState", "RejectState", "RejectState", "RejectState", "RejectState"),
)


class Runner:
    def __init__(self) -> None:
        self.results: list[dict[str, str]] = []

    def run(self, name: str, fn: Callable[[], str]) -> None:
        try:
            detail = fn()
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
        raise AssertionError(detail)


def parse_matrix(source: str) -> tuple[tuple[str, ...], ...]:
    block = source.split("constexpr std::array<MatrixRow, 9> kConflictMatrix", 1)[1]
    block = block.split("struct QueuedCommand", 1)[0]
    rows = []
    for row in re.findall(r"\{([^{}]+)\}", block):
        decisions = tuple(re.findall(r"MatrixDecision::([A-Za-z]+)", row))
        if len(decisions) == 6:
            rows.append(decisions)
    return tuple(rows)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--output-json", type=Path, required=True)
    args = parser.parse_args()

    repo = args.repo.resolve()
    arbiter = (repo / "firmware/main/claude/claude_command_arbiter.cpp").read_text(encoding="utf-8")
    adapter = (repo / "firmware/main/claude/claude_adapter.cpp").read_text(encoding="utf-8")
    hal = (repo / "firmware/main/hal/hal.cpp").read_text(encoding="utf-8")
    board = (repo / "firmware/main/hal/board/stackchan.cc").read_text(encoding="utf-8")
    avatar = (repo / "firmware/main/apps/app_avatar/app_avatar.cpp").read_text(encoding="utf-8")
    dance = (repo / "firmware/main/apps/app_dance/app_dance.cpp").read_text(encoding="utf-8")
    espnow = (repo / "firmware/main/apps/app_espnow_ctrl/app_espnow_ctrl.cpp").read_text(encoding="utf-8")
    runner = Runner()

    def matrix_matches() -> str:
        actual = parse_matrix(arbiter)
        require(actual == EXPECTED, f"matrix mismatch: {actual!r}")
        return "all 54 section 6.1 state/command cells match the approved policy"

    runner.run("section_6_1_conflict_matrix_54_cells", matrix_matches)

    def every_command_routes() -> str:
        require("ClaudeCommandArbiter::GetInstance().Route" in adapter, "adapter does not call the arbiter")
        require("adapter_not_ready" not in adapter, "legacy direct adapter rejection remains")
        for command in (
            "get_status",
            "speak",
            "set_head_pose",
            "run_action",
            "set_emotion",
            "set_light",
            "take_photo",
            "restore_idle",
        ):
            require(f'type == "{command}"' in arbiter, f"missing command route: {command}")
        return "all eight authenticated commands map to the single Route entry point"

    runner.run("every_command_routes_through_arbiter", every_command_routes)

    def local_touch_priority() -> str:
        markers = (
            "onHeadPetGesture.connect",
            "HeadPetGesture::Press",
            "HeadPetGesture::Release",
            "3LL * 1000 * 1000",
            "kHeadPetQueueTtlUs = 5LL * 1000 * 1000",
        )
        require(all(marker in arbiter for marker in markers), "touch priority or restore delay missing")
        require(EXPECTED[1][1] == "RejectState", "head pose may preempt head pet")
        return "touch blocks head pose and retains priority through the 3-second restore delay"

    runner.run("head_pet_priority_and_restore_delay", local_touch_priority)

    def ai_audio_priority() -> str:
        require("kDeviceStateListening" in arbiter and "kDeviceStateSpeaking" in arbiter, "AI states not observed")
        require(EXPECTED[2][0] == "Queue" and EXPECTED[3][0] == "Queue", "Claude speech not queued")
        require(EXPECTED[2][2] == "RejectState", "action allowed during listening")
        require(EXPECTED[3][3] == "Merge", "short emotion merge missing during AI speech")
        return "Listening/Speaking states preserve original AI audio ownership"

    runner.run("original_ai_audio_priority", ai_audio_priority)

    def dance_exclusive() -> str:
        require(EXPECTED[5][1] == "RejectBusy" and EXPECTED[5][2] == "RejectBusy", "dance is not exclusive")
        require("notify_external_dance(true, 35000)" in avatar, "network dance deadline missing")
        require("notify_external_dance(false)" in avatar, "network dance cancellation missing")
        require("state.claude_dance || state.external_dance" in arbiter, "dance ownership not observed")
        return "dance rejects head/action conflicts and has a 30s+5s external deadline"

    runner.run("dance_ownership_and_deadline", dance_exclusive)

    def app_control_priority() -> str:
        require("notify_external_app_control(true);" in dance, "Dance app occupancy missing")
        require("notify_external_app_control(true);" in espnow, "ESP-NOW occupancy missing")
        require("notify_external_app_control(true, 2000)" in avatar, "phone control activity missing")
        require(EXPECTED[6][1:5] == ("RejectState",) * 4, "App control can be preempted")
        return "phone, Dance app, and ESP-NOW activity block conflicting Claude control"

    runner.run("phone_and_original_app_priority", app_control_priority)

    def sleep_policy() -> str:
        require("notify_sleep_state(true)" in board and "notify_sleep_state(false)" in board, "sleep callbacks missing")
        require(EXPECTED[7][0] == "ExecuteWakeOnly", "speech wake gate missing")
        require(EXPECTED[7][4] == "ExecuteLowLightOnly", "low-light hint missing")
        require(EXPECTED[7][1] == EXPECTED[7][2] == EXPECTED[7][5] == "RejectState", "sleep allows unsafe command")
        return "sleep requires wake=true for speech and otherwise permits only low-light hints"

    runner.run("sleep_and_power_saving_policy", sleep_policy)

    def critical_policy() -> str:
        for marker in (
            "kDeviceStateUpgrading",
            "kDeviceStateActivating",
            "kDeviceStateFatalError",
            "kDeviceStateStarting",
            "kDeviceStateWifiConfiguring",
            "kDeviceStateAudioTesting",
        ):
            require(marker in arbiter, f"critical state missing: {marker}")
        require(all(cell == "RejectState" for cell in EXPECTED[8]), "critical row is not deny-all")
        return "upgrade, activation, fatal, startup, setup, and audio-test states deny mutations"

    runner.run("critical_states_deny_mutations", critical_policy)

    def camera_single_flight() -> str:
        require("onWsVideoModeChange.connect" in arbiter, "camera occupancy signal missing")
        require('type == CommandType::TakePhoto && camera_busy' in arbiter, "camera busy rejection missing")
        require('"camera_busy"' in arbiter, "camera busy error missing")
        return "photo route rejects while original phone video mode owns the camera"

    runner.run("camera_single_flight_policy", camera_single_flight)

    def queue_bounds() -> str:
        markers = (
            "kMaxQueueEntries = 6",
            "kMaxSpeechQueueEntries = 3",
            "kMaxQueuedSpeechCharacters = 600",
            "kDefaultQueueTtlUs = 30LL * 1000 * 1000",
            '"queue_full"',
            '"speech_queue_full"',
            "remove_expired_locked",
            "PopNextReady",
            "state.queue.front()",
        )
        require(all(marker in arbiter for marker in markers), "bounded queue contract incomplete")
        require("request.speech_characters" in arbiter, "speech queue counts JSON bytes instead of characters")
        return "queue is bounded by count, speech count/characters, TTL, and FIFO ready-pop"

    runner.run("bounded_fifo_and_expiry", queue_bounds)

    def no_direct_execution() -> str:
        forbidden = (
            "GetStackChan().motion()",
            "setEmotion(",
            "DanceModifier",
            "PlaySound(",
            "TakePhoto(",
            "clearModifiers(",
        )
        require(not any(marker in arbiter for marker in forbidden), "arbiter performs concrete command work")
        require('"command_not_implemented"' in adapter, "execution boundary not closed")
        return "arbiter decides only; concrete command handlers remain closed"

    runner.run("no_concrete_command_execution_in_slice", no_direct_execution)

    def init_order() -> str:
        require("claude::init_command_arbiter();" in hal, "arbiter initialization missing")
        require(
            hal.index("claude::init_command_arbiter();") < hal.index("claude::init_adapter();"),
            "adapter starts before arbiter",
        )
        return "arbiter initializes before the authenticated HTTP adapter"

    runner.run("arbiter_initializes_before_adapter", init_order)

    args.output_json.parent.mkdir(parents=True, exist_ok=True)
    args.output_json.write_text(
        json.dumps({"passed": runner.passed, "results": runner.results}, indent=2, ensure_ascii=False),
        encoding="utf-8",
    )
    passed = sum(result["status"] == "PASS" for result in runner.results)
    print(f"SUMMARY {'PASS' if runner.passed else 'FAIL'} {passed}/{len(runner.results)}")
    return 0 if runner.passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
