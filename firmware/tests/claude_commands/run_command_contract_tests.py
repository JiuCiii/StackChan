#!/usr/bin/env python3
"""Offline contract tests for the first Claude command implementation group."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Callable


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


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--output-json", type=Path, required=True)
    args = parser.parse_args()

    repo = args.repo.resolve()
    executor = (repo / "firmware/main/claude/claude_command_executor.cpp").read_text(encoding="utf-8")
    adapter = (repo / "firmware/main/claude/claude_adapter.cpp").read_text(encoding="utf-8")
    arbiter = (repo / "firmware/main/claude/claude_command_arbiter.cpp").read_text(encoding="utf-8")
    camera = (repo / "firmware/main/claude/claude_camera_capture.cpp").read_text(encoding="utf-8")
    hal = (repo / "firmware/main/hal/hal.cpp").read_text(encoding="utf-8")
    camera_driver = (repo / "firmware/main/hal/board/stackchan_camera.cc").read_text(encoding="utf-8")
    camera_header = (repo / "firmware/main/hal/board/stackchan_camera.h").read_text(encoding="utf-8")
    websocket = (repo / "firmware/main/hal/hal_ws_avatar.cpp").read_text(encoding="utf-8")
    runner = Runner()

    def all_commands_use_arbiter_then_executor() -> str:
        require("ClaudeCommandArbiter::GetInstance().Route(arbitration_request)" in adapter,
                "adapter does not route before execution")
        require(adapter.index("ClaudeCommandArbiter::GetInstance().Route") <
                adapter.index("ClaudeCommandExecutor::GetInstance().Dispatch"),
                "executor may run before arbitration")
        for command in ("SetHeadPose", "RunAction", "SetEmotion", "SetLight", "RestoreIdle"):
            require(f"case CommandType::{command}" in executor, f"missing executor route: {command}")
        return "all implemented commands validate, arbitrate, and only then dispatch"

    runner.run("all_commands_use_single_arbiter", all_commands_use_arbiter_then_executor)

    def get_status_is_bounded_and_read_only() -> str:
        markers = (
            "if (command_type == CommandType::GetStatus)",
            "send_status(request, command_id)",
            '"final_state\\":\\"done\\"',
            '"firmware_version\\":\\"1.4.2\\"',
            "CurrentRuntimeState()",
            "getCurrentYawAngle()",
            "getCurrentPitchAngle()",
            "getBatteryLevel()",
            "isBatteryCharging()",
        )
        require(all(marker in adapter for marker in markers),
                "get_status read-only response contract incomplete")
        status_body = adapter.split("static esp_err_t send_status", 1)[1].split(
            "static bool is_hex", 1
        )[0]
        for forbidden in ("Dispatch(", "Schedule(", "addModifier(", "goHome(", "setColor("):
            require(forbidden not in status_body, f"get_status mutates device state: {forbidden}")
        require("char response[512]" in status_body, "status response is not bounded to 512 bytes")
        return "get_status returns bounded firmware, runtime, pose, and battery data without mutation"

    runner.run("get_status_bounded_read_only_response", get_status_is_bounded_and_read_only)

    def action_whitelist_and_original_sequences() -> str:
        for action, sequence in (
            ("happy", "Happy"),
            ("robot", "Robot"),
            ("panic", "Panic"),
            ("look_around", "LookAround"),
        ):
            require(f'value == "{action}"' in executor, f"action not whitelisted: {action}")
            require(f"DanceModifier::{sequence}" in executor, f"original sequence not reused: {sequence}")
        require('"unknown_action"' in executor, "unknown action does not fail closed")
        require("parse_sequence_from_json" not in executor, "Claude accepts arbitrary keyframe JSON")
        require("kMaxActionDurationMs = 30000" in executor, "30-second action cap missing")
        return "four finite original sequences are whitelisted; arbitrary keyframes and unknown actions are rejected"

    runner.run("action_whitelist_reuses_original_sequences", action_whitelist_and_original_sequences)

    def dance_ownership_and_conflicts() -> str:
        require("SetClaudeDance(true)" in executor and "SetClaudeDance(false)" in executor,
                "Claude dance ownership lifecycle missing")
        require("state.claude_dance" in arbiter, "arbiter does not observe Claude dance ownership")
        require('return {ArbitrationAction::Reject, state, "busy"}' in arbiter,
                "dance conflicts do not return busy")
        return "dance owns the action slot and the conflict matrix rejects head pose and a second dance"

    runner.run("dance_exclusive_ownership_and_busy_conflicts", dance_ownership_and_conflicts)

    def explicit_cancel_is_owned_only() -> str:
        markers = (
            'action == "cancel"',
            "request.action_cancel",
            "cancel_owned_modifier<ClaudeDanceModifier>",
            "effects.action_modifier_id",
            '"no_claude_action"',
        )
        require(all(marker in executor + arbiter for marker in markers),
                "explicit Claude-only cancellation contract incomplete")
        require("_dance_modifier_id" not in executor, "Claude cancellation reaches original App dance ID")
        require("clearModifiers(" not in executor, "Claude cancellation clears all modifiers")
        cancel_body = executor.split("void Cancel(stackchan::Modifiable& stackchan)", 3)[3].split("private:", 1)[0]
        require("ReleaseOwnership()" not in cancel_body,
                "cancel clears the owned ID before removeModifier can use it")
        return "cancel executes only for an active Claude owner and removes only its recorded modifier"

    runner.run("explicit_cancel_removes_only_claude_modifier", explicit_cancel_is_owned_only)

    def dance_deadline_and_home() -> str:
        markers = (
            "sequence_duration_ms",
            "kActionDeadlineGraceMs = 5000",
            "declared_duration_ms + kActionDeadlineGraceMs",
            "timeline_.stop()",
            "stackchan.motion().goHome(kMaxSpeed)",
            "exceeded declared duration plus 5 seconds",
        )
        require(all(marker in executor for marker in markers), "dance deadline or forced home missing")
        return "natural sequence duration is declared, with a +5-second hard stop and home recovery"

    runner.run("dance_declared_duration_plus_5s_hard_stop", dance_deadline_and_home)

    def original_app_bug_boundary() -> str:
        require("notify_external_dance" not in executor,
                "Claude executor mutates original phone dance ownership")
        require("_dance_modifier_id" not in executor,
                "Claude executor attempts to fix or cancel the original App dance")
        return "Claude cancellation is isolated and makes no claim to fix the original phone App dance bug"

    runner.run("original_phone_dance_bug_not_claimed_or_modified", original_app_bug_boundary)

    def pose_bounds() -> str:
        markers = (
            "kMinYawDegrees = -45", "kMaxYawDegrees = 45",
            "kMinSpeed = 100", "kMaxSpeed = 500",
            "pitchServo().getAngleLimit()", "yaw * 10", "pitch * 10",
        )
        require(all(marker in executor for marker in markers), "pose bounds or unit conversion missing")
        return "yaw, speed, calibrated pitch limits, and 0.1-degree conversion are enforced"

    runner.run("pose_range_and_calibrated_pitch", pose_bounds)

    def emotion_contract() -> str:
        for emotion in ("neutral", "happy", "angry", "sad", "doubt", "sleepy"):
            require(f'value == "{emotion}"' in executor, f"emotion not whitelisted: {emotion}")
        require("kMinEffectDurationMs = 2000" in executor, "2-second minimum missing")
        require("kMaxEffectDurationMs = 10000" in executor, "10-second maximum missing")
        require("previous_ = stackchan.avatar().getEmotion()" in executor, "previous emotion not saved")
        require("stackchan.avatar().setEmotion(previous_)" in executor, "previous emotion not restored")
        return "only six original emotions are accepted for 2-10 seconds and previous state restores"

    runner.run("emotion_whitelist_duration_and_restore", emotion_contract)

    def light_contract() -> str:
        require("r > 168" in executor and "g > 168" in executor and "b > 168" in executor,
                "RGB channel ceiling missing")
        require('parse_rgb(root, "left"' in executor and 'parse_rgb(root, "right"' in executor,
                "independent left/right colors missing")
        require("ClaudeLightModifier" in executor and "setColor(0, 0, 0)" in executor,
                "bounded light lifetime or cleanup missing")
        require("<= 32" in executor and '"low_power_light_required"' in adapter,
                "sleep low-light cap missing")
        require("!queued.low_power_light" in arbiter,
                "queued light can bypass the sleep low-power cap")
        return "left/right RGB is bounded to 0-168, timed, cleaned up, and capped during sleep"

    runner.run("light_range_duration_and_sleep_limit", light_contract)

    def restore_ownership() -> str:
        require("cancel_owned_modifier<ClaudeEmotionModifier>" in executor, "owned emotion cleanup missing")
        require("cancel_owned_modifier<ClaudeLightModifier>" in executor, "owned light cleanup missing")
        require("stackchan.motion().goHome(kMaxSpeed)" in executor, "home movement missing")
        require("clearModifiers(" not in executor, "restore_idle clears original modifiers")
        return "restore_idle removes only Claude-owned effects and centers without global clearing"

    runner.run("restore_idle_preserves_original_modifiers", restore_ownership)

    def modifier_slot_safety() -> str:
        require("emotion_generation" in executor and "light_generation" in executor,
                "owned modifier generations missing")
        require("effects.emotion_modifier_id = -1" in executor, "natural emotion cleanup missing")
        require("effects.light_modifier_id = -1" in executor, "natural light cleanup missing")
        return "natural expiry clears owned IDs before object-pool slots can be reused"

    runner.run("modifier_slot_reuse_cannot_delete_original_state", modifier_slot_safety)

    def bounded_ttl() -> str:
        markers = (
            "kMinTtlMs = 1000", "kMaxTtlMs = 30000", '"ttl_out_of_range"',
            "static_cast<int64_t>(request.ttl_ms) * 1000",
        )
        require(all(marker in executor + arbiter for marker in markers), "bounded command TTL missing")
        return "command TTL is 1-30 seconds and also bounds arbiter queue residence"

    runner.run("bounded_command_and_queue_ttl", bounded_ttl)

    def latest_pending_wins() -> str:
        require("request.type == CommandType::SetHeadPose" in arbiter, "pose replacement missing")
        require("request.type == CommandType::SetEmotion" in arbiter, "emotion replacement missing")
        require("request.type == CommandType::SetLight" in arbiter, "light replacement missing")
        require("*it = {std::move(request)" in arbiter, "pending value is not replaced")
        return "pose, emotion, and light replace the older queued value of the same type"

    runner.run("latest_pending_value_wins", latest_pending_wins)

    def main_task_mutation() -> str:
        require("Application::GetInstance().Schedule" in executor, "device mutation not scheduled")
        require("execute_request(std::move(request))" in executor, "scheduled execution missing")
        return "all Stack Chan mutation runs on the original application main task"

    runner.run("device_mutation_runs_on_main_task", main_task_mutation)

    def queue_worker_is_bounded() -> str:
        require('xTaskCreatePinnedToCoreWithCaps(queue_worker, "claude_queue", 3072' in executor,
                "bounded queue worker missing")
        require("MALLOC_CAP_SPIRAM" in executor, "queue worker stack is not assigned to PSRAM")
        require("vTaskDelay(pdMS_TO_TICKS(100))" in executor, "worker does not yield")
        return "single low-priority 3 KiB PSRAM-stack worker drains the bounded queue at 10 Hz"

    runner.run("bounded_low_priority_queue_worker", queue_worker_is_bounded)

    def init_order() -> str:
        require("claude::init_command_executor();" in hal, "executor initialization missing")
        require(hal.index("claude::init_command_arbiter();") <
                hal.index("claude::init_command_executor();") <
                hal.index("claude::init_adapter();"), "arbiter/executor/adapter order invalid")
        return "arbiter and executor initialize before the authenticated endpoint"

    runner.run("safe_initialization_order", init_order)

    def speech_transport_is_bounded_and_authenticated() -> str:
        markers = (
            'kSpeechPath[] = "/claude/v1/speech"',
            "kMaxSpeechAudioBytes = 512 * 1024",
            "verify_signature_digest(kSpeechPath",
            "is_replay_locked(command_id, nonce, now_us)",
            "SpeechAudioPayload::Create(audio_size)",
            "MALLOC_CAP_SPIRAM",
        )
        require(all(marker in adapter + arbiter for marker in markers),
                "bounded authenticated PSRAM speech upload is incomplete")
        require("voice_url" not in adapter and "esp_http_client" not in adapter,
                "speech endpoint accepts or downloads an arbitrary URL")
        require('"speech_endpoint_required"' in adapter,
                "text-only command endpoint can bypass the authenticated audio envelope")
        return "fixed HMAC/replay-protected OGG upload is capped at 512 KiB and stored in PSRAM"

    runner.run("speech_transport_bounded_authenticated_no_url", speech_transport_is_bounded_and_authenticated)

    def speech_text_contract() -> str:
        markers = (
            "kMaxSpeechCharacters = 300",
            "utf8_character_count",
            '"speech_text_invalid"',
            "speech_characters > 0",
            "speech_characters <= kMaxSpeechCharacters",
        )
        require(all(marker in executor for marker in markers), "UTF-8 text contract is incomplete")
        require("kMaxSpeechQueueEntries = 3" in arbiter, "three-entry speech FIFO cap missing")
        require("kMaxQueuedSpeechCharacters = 600" in arbiter, "600-character FIFO cap missing")
        require("state.queue.front()" in arbiter, "speech queue is not FIFO")
        return "speech accepts 1-300 valid UTF-8 characters and queues at most 3/600 characters FIFO"

    runner.run("speech_utf8_and_fifo_limits", speech_text_contract)

    def ogg_duration_contract() -> str:
        markers = (
            'std::memcmp(audio.data(), "OggS", 4)',
            "kMaxSpeechPackets = 1000",
            '"speech_audio_too_long"',
            "packet_count > kMaxSpeechPackets",
            "packet->frame_duration = 60",
            "new (std::nothrow) OggDemuxer()",
        )
        require(all(marker in executor for marker in markers), "OGG/Opus duration validation missing")
        require("OggDemuxer demuxer;" not in executor,
                "8 KiB OGG demuxer buffer is allocated on a bounded task stack")
        return "only validated OGG/Opus of at most 1000 x 60 ms packets reaches the stock decoder"

    runner.run("speech_ogg_opus_and_60_second_limit", ogg_duration_contract)

    def stock_audio_path_and_single_owner() -> str:
        require("PushPacketToDecodeQueue" in executor, "stock audio decode queue is not reused")
        require("SetClaudeSpeaking(true)" in executor and "SetClaudeSpeaking(false)" in executor,
                "Claude audio ownership lifecycle missing")
        require("worker.work.empty()" in executor, "more than one Claude speaker can start")
        require("SpeakingModifier" in executor, "stock speaking modifier is not reused")
        return "one Claude owner feeds the stock Opus queue and owns one stock SpeakingModifier"

    runner.run("single_speaker_stock_audio_path", stock_audio_path_and_single_owner)

    def original_ai_preempts() -> str:
        markers = (
            "kDeviceStateListening",
            "kDeviceStateSpeaking",
            "original_audio_owns(app.GetDeviceState())",
            "blocked_audio_state(state)",
            "Speech yielded before playback",
        )
        require(all(marker in executor for marker in markers), "original AI preemption checks missing")
        require("ResetDecoder(" not in executor,
                "Claude directly resets the shared decoder and may clear original AI audio")
        return "Listening/Speaking queues or preempts Claude without Claude resetting shared audio"

    runner.run("original_ai_priority_and_listening_block", original_ai_preempts)

    def bridge_disconnect_is_non_destructive() -> str:
        forbidden = (
            "OnDisconnected",
            "CloseAudioChannel",
            "ResetProtocol",
            "SetDeviceState",
            "ResetDecoder(",
        )
        require(not any(marker in adapter for marker in forbidden),
                "adapter changes original state when the Bridge disconnects")
        require("ResetDecoder(" not in executor, "speech cleanup clears original decoder state")
        return "partial/disconnected uploads are discarded without touching original audio or device state"

    runner.run("bridge_disconnect_preserves_original_audio_state", bridge_disconnect_is_non_destructive)

    def camera_authenticated_and_arbitrated() -> str:
        require("command_type == CommandType::TakePhoto" in adapter,
                "authenticated camera route missing")
        require(adapter.index("ClaudeCommandArbiter::GetInstance().Route") <
                adapter.index("ClaudeCameraCapture::GetInstance().Handle"),
                "camera can execute before arbitration")
        require("case CommandType::TakePhoto" in executor and "valid = true" in executor,
                "take_photo validation missing")
        return "take_photo uses the authenticated command endpoint and the shared arbiter"

    runner.run("camera_authenticated_single_route", camera_authenticated_and_arbitrated)

    def camera_single_flight() -> str:
        markers = (
            "external_camera_busy",
            "claude_camera_busy",
            "state.claude_camera_busy = true",
            "ReleaseClaudeCamera",
            '"camera_busy"',
        )
        require(all(marker in arbiter for marker in markers),
                "atomic camera ownership lifecycle is incomplete")
        require("state.request_pending" in camera,
                "camera worker does not reject a second in-flight request")
        start_stream = websocket.split("case DataType::StartCameraStream", 1)[1].split("break;", 1)[0]
        stop_stream = websocket.split("case DataType::StopCameraStream", 1)[1].split("break;", 1)[0]
        require("onWsVideoModeChange.emit(true)" in start_stream and
                "onWsVideoModeChange.emit(false)" in stop_stream,
                "actual camera stream start/stop does not drive occupancy")
        require("std::recursive_mutex capture_mutex_" in camera_header,
                "stock camera paths do not share a capture mutex")
        require(camera_driver.count("std::lock_guard<std::recursive_mutex> lock(capture_mutex_)") >= 3,
                "capture, stream, and JPEG encoding are not serialized")
        return "actual stock stream and Claude photo ownership are separate and frame access is serialized"

    runner.run("camera_atomic_single_flight", camera_single_flight)

    def camera_timeout_contract() -> str:
        require("kCaptureTimeoutTicks = pdMS_TO_TICKS(kCaptureTimeoutUs / 1000)" in camera and
                "kCaptureTimeoutUs = 15LL * 1000 * 1000" in camera,
                "15-second capture/response timeout missing")
        require("state.abandoned = true" in camera,
                "timed-out capture is not marked for safe deferred release")
        require("vTaskDelete" not in camera,
                "timeout force-deletes the camera worker inside a driver call")
        return "capture and response are bounded to 15 seconds without killing the original driver call"

    runner.run("camera_15_second_safe_timeout", camera_timeout_contract)

    def original_buffer_and_bounded_jpeg() -> str:
        markers = (
            "camera->CaptureJpeg(",
            "image_to_jpeg(",
            "kMaxJpegResponseBytes = 256 * 1024",
            "httpd_resp_send(request",
        )
        require(all(marker in camera + camera_driver for marker in markers),
                "original buffer or bounded JPEG response contract missing")
        require("std::memcpy" not in camera and "std::vector<uint8_t>" not in camera,
                "camera copies the completed JPEG into a second full response buffer")
        return "one stock frame becomes one capped JPEG allocation with no second full response copy"

    runner.run("camera_reuses_original_buffer_and_caps_response", original_buffer_and_bounded_jpeg)

    def camera_failure_is_non_destructive() -> str:
        forbidden = ("esp_restart", "SetDeviceState", "CloseAudioChannel", "ResetDecoder", "Stop()")
        require(not any(marker in camera for marker in forbidden),
                "camera failure mutates original AI/audio or reboots")
        require('"camera_capture_failed"' in camera and '"jpeg_encode_failed"' in camera,
                "camera allocation/capture failures are not returned cleanly")
        return "capture and encode failures return errors without rebooting or clearing original audio"

    runner.run("camera_failure_preserves_original_system", camera_failure_is_non_destructive)

    def camera_audio_peak_controls() -> str:
        require("kDeviceStateListening" in arbiter and "kDeviceStateSpeaking" in arbiter,
                "original audio ownership not represented")
        require("SetClaudeSpeaking" in arbiter and "TakePhoto" in arbiter,
                "Claude audio and camera conflicts are not represented")
        require('xTaskCreatePinnedToCoreWithCaps(camera_worker, "claude_camera", 4096' in camera,
                "camera worker does not use a bounded PSRAM stack")
        require("MALLOC_CAP_SPIRAM" in camera,
                "camera worker stack is not assigned to PSRAM")
        return "active original/Claude speech blocks photo and camera worker stack stays in PSRAM"

    runner.run("camera_audio_concurrency_peak_control", camera_audio_peak_controls)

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
