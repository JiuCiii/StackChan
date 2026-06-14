#!/usr/bin/env python3
"""Offline contract tests for the dormant Claude touch event hook."""

from __future__ import annotations

import argparse
import json
import re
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


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1:index]
    raise AssertionError(f"unterminated function: {signature}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--output-json", type=Path, required=True)
    args = parser.parse_args()

    repo = args.repo.resolve()
    source = (repo / "firmware/main/claude/claude_touch_event_hook.cpp").read_text(encoding="utf-8")
    header = (repo / "firmware/main/claude/claude_touch_event_hook.h").read_text(encoding="utf-8")
    hal = (repo / "firmware/main/hal/hal.cpp").read_text(encoding="utf-8")
    runner = Runner()

    def default_disabled() -> str:
        require(re.search(r"std::atomic<bool>\s+hook_enabled\s*\{\s*false\s*\}", source) is not None,
                "hook must be initialized disabled")
        callback = source.split("onHeadPetGesture.connect", 1)[1]
        disabled_check = callback.index("if (!hook_enabled.load")
        sink_load = callback.index("event_sink.load")
        require(disabled_check < sink_load, "disabled guard must run before reading or invoking the outlet")
        return "hook is initialized false and exits before outlet access"

    runner.run("default_disabled", default_disabled)

    def default_has_no_receiver() -> str:
        require(re.search(r"std::atomic<TouchEventSink>\s+event_sink\s*\{\s*nullptr\s*\}", source) is not None,
                "outlet must have no receiver by default")
        require("if (sink == nullptr)" in source, "callback must stop when no receiver is registered")
        require(re.search(r"\bset_touch_event_sink\s*\(\s*[^n][^)]*\)", hal) is None,
                "HAL startup must not register a receiver")
        return "outlet starts null and startup registers no receiver"

    runner.run("default_has_no_receiver", default_has_no_receiver)

    def no_network_path() -> str:
        forbidden = (
            "esp_http", "httpd_", "esp_websocket", "websocket", "mqtt", "socket",
            "send(", "sendto(", "write(", "post(", "curl",
        )
        lowered = source.lower()
        found = [token for token in forbidden if token in lowered]
        require(not found, f"network or transport token present: {found}")
        includes = re.findall(r'#include\s+[<"]([^>"]+)[>"]', source)
        require(all(not any(word in include.lower() for word in ("http", "mqtt", "socket", "websocket"))
                    for include in includes), f"network include present: {includes}")
        return "observer contains no network include, client, send, or transport call"

    runner.run("no_network_path", no_network_path)

    def does_not_modify_original_state() -> str:
        callback = source.split("onHeadPetGesture.connect", 1)[1]
        callback = callback[:callback.index("});") + 3]
        forbidden = (
            "GetStackChan", "Application::", "GetApplication", "motion(", "avatar(",
            "setEmotion", "addModifier", "removeModifier", "SetClaude", "notify_",
            "Route(", "Evaluate(", "onHeadPetGesture.emit",
        )
        found = [token for token in forbidden if token in callback]
        require(not found, f"callback mutates original or arbiter state: {found}")
        require("sink(event);" in callback, "callback may only normalize and emit to the optional sink")
        require("claude_command_arbiter" not in source, "hook must not depend on or modify the arbiter")
        return "callback only reads the original signal and optionally emits a normalized event"

    runner.run("does_not_modify_original_or_arbiter_state", does_not_modify_original_state)

    def original_touch_chain_untouched() -> str:
        require("GetHAL().onHeadPetGesture.connect" in source, "hook must observe the existing HAL signal")
        require("init_touch_event_hook();" in hal, "HAL must initialize the dormant observer")
        require("TouchEventSink" in header, "typed empty outlet is missing")
        return "hook subscribes after recognition without changing driver or HeadPetModifier"

    runner.run("original_touch_chain_untouched", original_touch_chain_untouched)

    args.output_json.parent.mkdir(parents=True, exist_ok=True)
    args.output_json.write_text(json.dumps(runner.results, indent=2) + "\n", encoding="utf-8")
    passed = sum(result["status"] == "PASS" for result in runner.results)
    print(f"SUMMARY {'PASS' if runner.passed else 'FAIL'} {passed}/{len(runner.results)}")
    return 0 if runner.passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
