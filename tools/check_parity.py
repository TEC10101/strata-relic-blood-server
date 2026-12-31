"""CPU-only Python parity gate:
Compares strata-blood's /apply-template output byte-for-byte against stock strata-relic's
real Qwen4 chat_template.jinja (via Jinja2) across multi-turn conversations, effort levels,
preserve_thinking=true/false, tool definitions, historical XML tool calls, and out-of-order
tool_call_id tool results.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

from jinja2 import Environment

_REPO_PARENT = Path(__file__).resolve().parents[2]
JINJA_PATH = _REPO_PARENT / "strata-relic" / "models" / "qwen4-q4ks" / "pack" / "tokenizer" / "chat_template.jinja"
STRATA_TERMINAL_DIR = _REPO_PARENT / "strata-relic" / "upstream" / "terminal"

_CACHED_TPL = None


def render_jinja(messages: list[dict], tools: list[dict] | None = None, **kwargs) -> str:
    global _CACHED_TPL
    if _CACHED_TPL is None:
        if STRATA_TERMINAL_DIR.is_dir():
            if str(STRATA_TERMINAL_DIR) not in sys.path:
                sys.path.insert(0, str(STRATA_TERMINAL_DIR))
            from serve.frontend import ChatTemplate
            _CACHED_TPL = ("strata", ChatTemplate(JINJA_PATH))
        else:
            env = Environment(trim_blocks=True, lstrip_blocks=True, extensions=["jinja2.ext.loopcontrols"])
            env.filters["tojson"] = lambda x, ensure_ascii=False, indent=None, separators=None, sort_keys=False: json.dumps(
                x, ensure_ascii=ensure_ascii, indent=indent, separators=separators, sort_keys=sort_keys
            )
            src = JINJA_PATH.read_text(encoding="utf-8")
            src = src.replace("{%- generation -%}", "").replace("{%- endgeneration -%}", "")
            src = src.replace("{% generation %}", "").replace("{% endgeneration %}", "")
            def _raise(msg):
                raise ValueError(msg)
            env.globals["raise_exception"] = _raise
            _CACHED_TPL = ("env", env.from_string(src))
    kind, tpl = _CACHED_TPL
    return tpl.render(messages=messages, tools=tools or None, add_generation_prompt=True, **kwargs)


def post_template(base: str, payload: dict) -> str:
    r = urllib.request.Request(
        f"{base}/apply-template",
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(r, timeout=10) as resp:
        return json.loads(resp.read().decode("utf-8"))["prompt"]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--port", type=int, default=8091)
    args = ap.parse_args()

    if not JINJA_PATH.is_file():
        print(f"ERROR: missing {JINJA_PATH}", file=sys.stderr)
        return 1

    base = f"http://127.0.0.1:{args.port}"
    proc = subprocess.Popen(
        [args.exe, "--sim", "--port", str(args.port)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        for _ in range(80):
            try:
                with urllib.request.urlopen(f"{base}/health", timeout=2) as resp:
                    if resp.status == 200:
                        break
            except Exception:
                time.sleep(0.05)

        tools_schema = [
            {
                "type": "function",
                "function": {
                    "name": "read",
                    "description": "Read a file",
                    "parameters": {
                        "type": "object",
                        "properties": {"path": {"type": "string"}, "limit": {"type": "integer"}},
                        "required": ["path"],
                    },
                },
            }
        ]

        cases = [
            (
                "simple_high",
                {"messages": [{"role": "user", "content": "Hello!"}]},
                dict(messages=[{"role": "user", "content": "Hello!"}]),
            ),
            (
                "effort_off",
                {"messages": [{"role": "user", "content": "2+2?"}], "reasoning_effort": "off"},
                dict(messages=[{"role": "user", "content": "2+2?"}], enable_thinking=False),
            ),
            (
                "effort_low_system",
                {
                    "messages": [
                        {"role": "system", "content": "You are concise."},
                        {"role": "user", "content": "Explain SIMD."},
                    ],
                    "reasoning_effort": "low",
                },
                dict(
                    messages=[
                        {"role": "system", "content": "You are concise."},
                        {"role": "user", "content": "Explain SIMD."},
                    ],
                    reasoning_effort="low",
                ),
            ),
            (
                "effort_xhigh_tools_history_reordered",
                {
                    "messages": [
                        {"role": "user", "content": "Read a and b"},
                        {
                            "role": "assistant",
                            "content": "",
                            "reasoning_content": "Need both files.",
                            "tool_calls": [
                                {"id": "c1", "type": "function", "function": {"name": "read", "arguments": "{\"path\":\"a.txt\",\"limit\":10}"}},
                                {"id": "c2", "type": "function", "function": {"name": "read", "arguments": "{\"path\":\"b.txt\"}"}},
                            ],
                        },
                        {"role": "tool", "tool_call_id": "c2", "content": "content-b"},
                        {"role": "tool", "tool_call_id": "c1", "content": "content-a"},
                        {"role": "user", "content": "Summarize"},
                    ],
                    "tools": tools_schema,
                    "reasoning_effort": "xhigh",
                },
                dict(
                    messages=[
                        {"role": "user", "content": "Read a and b"},
                        {
                            "role": "assistant",
                            "content": "",
                            "reasoning_content": "Need both files.",
                            "tool_calls": [
                                {"id": "c1", "type": "function", "function": {"name": "read", "arguments": {"path": "a.txt", "limit": 10}}},
                                {"id": "c2", "type": "function", "function": {"name": "read", "arguments": {"path": "b.txt"}}},
                            ],
                        },
                        {"role": "tool", "tool_call_id": "c2", "content": "content-b"},
                        {"role": "tool", "tool_call_id": "c1", "content": "content-a"},
                        {"role": "user", "content": "Summarize"},
                    ],
                    tools=tools_schema,
                    reasoning_effort="xhigh",
                ),
            ),
            (
                "preserve_thinking_false",
                {
                    "messages": [
                        {"role": "user", "content": "Turn 1"},
                        {"role": "assistant", "reasoning_content": "old thought", "content": "Answer 1"},
                        {"role": "user", "content": "Turn 2"},
                    ],
                    "chat_template_kwargs": {"preserve_thinking": False},
                },
                dict(
                    messages=[
                        {"role": "user", "content": "Turn 1"},
                        {"role": "assistant", "reasoning_content": "old thought", "content": "Answer 1"},
                        {"role": "user", "content": "Turn 2"},
                    ],
                    preserve_thinking=False,
                ),
            ),
        ]

        failures = 0
        for name, api_payload, jinja_kw in cases:
            expected = render_jinja(**jinja_kw)
            actual = post_template(base, api_payload)
            if expected != actual:
                print(f"FAIL template parity [{name}]:")
                print(f"  EXPECTED:\n{expected!r}")
                print(f"  ACTUAL:\n{actual!r}")
                failures += 1

        if failures:
            print(f"FAILED: {failures}/{len(cases)} template parity cases diverged", file=sys.stderr)
            return 1
        print(f"PASS: {len(cases)}/{len(cases)} Qwen4 chat_template.jinja cases matched 100% byte-for-byte!")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
