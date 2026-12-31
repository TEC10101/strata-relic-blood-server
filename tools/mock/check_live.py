"""CPU-only end-to-end live integration test for strata-blood.exe against mock_strata_capi.dll on port 8089."""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path


def req(url: str, method: str = "GET", body: dict | None = None, headers: dict | None = None) -> tuple[int, dict | str]:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    hdrs = dict(headers or {})
    if data is not None:
        hdrs.setdefault("Content-Type", "application/json")
    r = urllib.request.Request(url, data=data, headers=hdrs, method=method)
    try:
        with urllib.request.urlopen(r, timeout=15) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            ct = resp.headers.get("Content-Type", "")
            if "json" in ct:
                return resp.status, json.loads(raw)
            return resp.status, raw
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", errors="replace")
        try:
            return e.code, json.loads(raw)
        except Exception:
            return e.code, raw


def req_sse(url: str, body: dict, headers: dict | None = None) -> list[str]:
    hdrs = {"Content-Type": "application/json", **(headers or {})}
    r = urllib.request.Request(url, data=json.dumps(body).encode("utf-8"), headers=hdrs, method="POST")
    lines = []
    with urllib.request.urlopen(r, timeout=15) as resp:
        assert resp.status == 200
        for raw in resp:
            line = raw.decode("utf-8", errors="replace").strip()
            if line:
                lines.append(line)
    return lines


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--capi", required=True)
    ap.add_argument("--web-dir", required=True)
    ap.add_argument("--port", type=int, default=8089)
    args = ap.parse_args()

    # Create temp STRP v1 expert heat file & config
    with tempfile.TemporaryDirectory(prefix="strata_blood_live_") as td:
        heat_path = Path(td) / "heat.bin"
        heat_blob = b"STRP" + struct.pack("<5I", 1, 2, 4, 8, 2) + struct.pack("<HH", 1, 3) + struct.pack("<HH", 0, 1)
        heat_path.write_bytes(heat_blob)

        log_path = Path(td) / "mock-strata-blood.log"
        cfg_path = Path(td) / "mock-config.json"
        cfg_path.write_text(json.dumps({
            "model_name": "Qwen4-35B-A3B-Mock",
            "arch": "qwen4exp_q4_lite",
            "tokenizer": td,
            "web_dir": args.web_dir,
            "host": "127.0.0.1",
            "port": args.port,
            "log": str(log_path),
            "allowed_hosts": [".example.ts.net"],
            "expert_profile_save": str(heat_path),
            "expert_profile_save_every": 10,
            "aliases": ["qwen4-alias"],
            "args": ["--pack", td],
        }), encoding="utf-8")

        base = f"http://127.0.0.1:{args.port}"
        proc = subprocess.Popen(
            [args.exe, "--config", str(cfg_path), "--capi-dll", args.capi],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            # Wait for /health
            ready = False
            for _ in range(100):
                try:
                    code, h = req(f"{base}/health")
                    if code == 200 and isinstance(h, dict) and h.get("status") == "ok":
                        ready = True
                        break
                except Exception:
                    time.sleep(0.05)
            assert ready, f"server failed to start: stderr={proc.stderr.read().decode('utf-8', 'replace') if proc.poll() is not None else 'running'}"

            # 1. Health, DNS-rebinding allowed_hosts, models, props, slots, mcp, config, settings, expert-heat, WebUI static
            code, h = req(f"{base}/health")
            assert code == 200 and h["service"] == "strata" and h["family"] == "qwen4" and h["loaded"] is True
            code, h_ok = req(f"{base}/health", headers={"Host": "box.example.ts.net:8089"})
            assert code == 200 and h_ok["status"] == "ok", f"allowed_hosts suffix rejected: {code} {h_ok}"
            code, h_bad = req(f"{base}/health", headers={"Host": "evil.example.com:8089"})
            assert code == 403, f"expected 403 for disallowed Host, got {code} {h_bad}"

            code, m = req(f"{base}/v1/models")
            assert code == 200 and len(m["data"]) == 2 and m["data"][0]["id"] == "Qwen4-35B-A3B-Mock"
            code, m1 = req(f"{base}/v1/models/qwen4-alias")
            assert code == 200 and m1["alias_of"] == "Qwen4-35B-A3B-Mock"

            code, props = req(f"{base}/props")
            assert code == 200 and props["model_alias"] == "Qwen4-35B-A3B-Mock"

            code, slots = req(f"{base}/slots")
            assert code == 200 and len(slots) == 1 and slots[0]["n_ctx"] == 524288

            code, heat = req(f"{base}/api/expert-heat")
            assert code == 200 and heat["layers"] == 2 and heat["experts"] == 4 and heat["ranked"] == 2 and heat["rank"][7] == 0

            code, html = req(f"{base}/")
            assert code == 200 and "<html" in html.lower()
            code, js = req(f"{base}/web/app.js")
            assert code == 200 and "StrataExperts" in js
            code, mon_html = req(f"{base}/api-monitor")
            assert code == 200 and "<html" in mon_html.lower()

            # 2. Tokenize / detokenize / apply-template / count_tokens
            code, tok_r = req(f"{base}/tokenize", "POST", {"prompt": "Hello<|im_end|>", "parse_special": True})
            assert code == 200 and tok_r["tokens"][-1] == 257 and tok_r["count"] == 6
            code, detok_r = req(f"{base}/detokenize", "POST", {"tokens": tok_r["tokens"]})
            assert code == 200 and detok_r["content"] == "Hello<|im_end|>"
            code, tpl_r = req(f"{base}/apply-template", "POST", {"messages": [{"role": "user", "content": "hi"}], "reasoning_effort": "low"})
            assert code == 200 and "Reasoning effort is set to low." in tpl_r["prompt"]
            code, cnt_r = req(f"{base}/v1/messages/count_tokens", "POST", {"messages": [{"role": "user", "content": "hi"}]})
            assert code == 200 and cnt_r["input_tokens"] > 0

            # 3. OpenAI Chat Completions (non-stream + logprobs + logit_bias + by_id literal tag safety)
            code, chat = req(f"{base}/v1/chat/completions", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "mock_literal_tags"}],
                "logprobs": True,
                "top_logprobs": 2,
                "logit_bias": {"65": -5.0},
            })
            assert code == 200, f"chat failed: {code} {chat}"
            msg = chat["choices"][0]["message"]
            assert msg["reasoning_content"] == "Thinking with literal </think> text", f"got {msg}"
            assert msg["content"] == "Prose mentioning <tool_call> safely.", f"got {msg}"
            assert len(chat["choices"][0]["logprobs"]["content"]) > 0

            # 4. OpenAI Chat Completions streaming + stream_options.include_usage + INCREMENTAL XML tool call streaming
            sse = req_sse(f"{base}/v1/chat/completions", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "mock_tool"}],
                "tools": [{"type": "function", "function": {"name": "read", "parameters": {"type": "object", "properties": {"path": {"type": "string"}}}}}],
                "stream": True,
                "stream_options": {"include_usage": True},
            })
            assert sse[-1] == "data: [DONE]"
            chunks = [json.loads(l[6:]) for l in sse if l.startswith("data: {")]
            tc_chunks = [c["choices"][0]["delta"]["tool_calls"][0] for c in chunks if c.get("choices") and "tool_calls" in c["choices"][0].get("delta", {})]
            assert len(tc_chunks) >= 3, f"expected incremental tool_calls SSE chunks (>=3), got {len(tc_chunks)}: {tc_chunks}"
            assert tc_chunks[0]["function"]["name"] == "read"
            joined_args = "".join((tc.get("function") or {}).get("arguments", "") for tc in tc_chunks)
            assert json.loads(joined_args) == {"path": "README.md"}, f"bad streamed tool args: {joined_args!r}"
            assert chunks[-1]["choices"] == [] and chunks[-1]["usage"]["completion_tokens"] > 0

            # 4b. Exact WebUI smoke test: streaming chat with NO max_tokens (unlimited -> max_ctx - 8 - prompt) and NO stream_options
            ui_sse = req_sse(f"{base}/v1/chat/completions", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "hello"}],
                "stream": True,
                "reasoning_effort": "high",
            })
            assert ui_sse[-1] == "data: [DONE]", f"WebUI SSE missing DONE: {ui_sse}"
            ui_chunks = [json.loads(l[6:]) for l in ui_sse if l.startswith("data: {")]
            assert not any("error" in c for c in ui_chunks), f"WebUI SSE returned error: {ui_chunks}"
            ui_content = "".join((c["choices"][0].get("delta") or {}).get("content") or "" for c in ui_chunks if c.get("choices"))
            ui_reason = "".join((c["choices"][0].get("delta") or {}).get("reasoning_content") or "" for c in ui_chunks if c.get("choices"))
            assert ui_content == "Hello from mock strata_capi!", f"unexpected WebUI content: {ui_content!r}"
            assert ui_reason == "Mock thinking.", f"unexpected WebUI reasoning: {ui_reason!r}"
            assert any((c.get("usage") or {}).get("completion_tokens", 0) > 0 for c in ui_chunks), "WebUI final chunk missing usage"

            # 5. In-process pkg/grammar constrained JSON schema (thinking ON -> free window cut on </think> -> masked JSON!)
            code, js_chat = req(f"{base}/v1/chat/completions", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "json please"}],
                "response_format": {
                    "type": "json_schema",
                    "json_schema": {
                        "name": "status",
                        "schema": {
                            "type": "object",
                            "properties": {"ok": {"type": "boolean"}, "engine": {"type": "string"}},
                            "required": ["ok", "engine"],
                        },
                    },
                },
            })
            assert code == 200, f"grammar chat failed: {code} {js_chat}"
            assert js_chat["choices"][0]["message"]["reasoning_content"] == "Planning JSON."
            parsed_ans = json.loads(js_chat["choices"][0]["message"]["content"])
            assert parsed_ans == {"ok": True, "engine": "strata-blood"}

            # Also verify response_format: json_object (thinking off) + /v1/completions + 400 on bad logit_bias
            code, jo_chat = req(f"{base}/v1/chat/completions", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "json object please"}],
                "reasoning_effort": "off",
                "response_format": {"type": "json_object"},
            })
            assert code == 200 and json.loads(jo_chat["choices"][0]["message"]["content"]) == {"ok": True, "engine": "strata-blood"}

            code, comp = req(f"{base}/v1/completions", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "prompt": "Reasoning effort is set to off.\nHello",
            })
            assert code == 200 and comp["object"] == "text_completion" and "Hello from mock strata_capi!" in comp["choices"][0]["text"]

            code, bad_bias = req(f"{base}/v1/chat/completions", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "hi"}],
                "logit_bias": {"65": 999.0},
            })
            assert code == 400, f"expected 400 for out-of-range logit_bias, got {code} {bad_bias}"

            # 6. Stop sequence across window boundary
            code, st_chat = req(f"{base}/v1/chat/completions", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "messages": [{"role": "user", "content": "mock_stop"}],
                "stop": ["STOP_HERE"],
            })
            assert code == 200 and st_chat["choices"][0]["message"]["content"] == "Hello world "

            # 7. OpenAI Responses API (stream & non-stream)
            code, resp_ns = req(f"{base}/v1/responses", "POST", {"model": "Qwen4-35B-A3B-Mock", "input": "hello"})
            assert code == 200 and resp_ns["object"] == "response" and resp_ns["output_text"] == "Hello from mock strata_capi!"
            resp_sse = req_sse(f"{base}/v1/responses", {"model": "Qwen4-35B-A3B-Mock", "input": "hello", "stream": True})
            assert any("event: response.created" in l for l in resp_sse)
            assert any("event: response.completed" in l for l in resp_sse)

            # 8. Anthropic Messages API (stream & non-stream + tool_use)
            code, anth = req(f"{base}/v1/messages", "POST", {
                "model": "Qwen4-35B-A3B-Mock",
                "max_tokens": 256,
                "thinking": {"type": "enabled", "budget_tokens": 512},
                "messages": [{"role": "user", "content": "mock_tool"}],
                "tools": [{"name": "read", "input_schema": {"type": "object", "properties": {"path": {"type": "string"}}}}],
            })
            assert code == 200 and anth["stop_reason"] == "tool_use"
            assert any(b["type"] == "tool_use" and b["name"] == "read" and b["input"]["path"] == "README.md" for b in anth["content"])
            anth_sse = req_sse(f"{base}/v1/messages", {
                "model": "Qwen4-35B-A3B-Mock",
                "max_tokens": 128,
                "messages": [{"role": "user", "content": "mock_tool"}],
                "tools": [{"name": "read", "input_schema": {"type": "object", "properties": {"path": {"type": "string"}}}}],
                "stream": True,
            })
            assert any("event: message_start" in l for l in anth_sse)
            assert any("event: message_stop" in l for l in anth_sse)
            anth_deltas = [json.loads(l[6:]) for l in anth_sse if l.startswith("data: {") and '"input_json_delta"' in l]
            assert len(anth_deltas) >= 2, f"expected incremental Anthropic input_json_delta chunks, got {anth_deltas}"
            anth_args = "".join(d["delta"]["partial_json"] for d in anth_deltas)
            assert json.loads(anth_args) == {"path": "README.md"}, f"bad Anthropic streamed tool args: {anth_args!r}"

            # 9. Concurrent FIFO queuing (two slow requests at once)
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as ex:
                f1 = ex.submit(req, f"{base}/v1/chat/completions", "POST", {"model": "Qwen4-35B-A3B-Mock", "messages": [{"role": "user", "content": "mock_slow 1"}]})
                f2 = ex.submit(req, f"{base}/v1/chat/completions", "POST", {"model": "Qwen4-35B-A3B-Mock", "messages": [{"role": "user", "content": "mock_slow 2"}]})
                c1, b1 = f1.result()
                c2, b2 = f2.result()
                assert c1 == 200 and c2 == 200
                assert b1["choices"][0]["message"]["content"] == "Hello from mock strata_capi!"
                assert b2["choices"][0]["message"]["content"] == "Hello from mock strata_capi!"

            # 10. Settings, VRAM adjust, slot save/restore, metrics, prometheus, v1/status, api/requests, unload/load
            code, set_r = req(f"{base}/settings", "POST", {"defaults": {"temperature": 0.5, "top_k": 16}})
            assert code == 200 and set_r["shared"] is True
            code, vram_r = req(f"{base}/v1/vram", "POST", {"reserve_mib": 2048})
            assert code == 200 and vram_r["ok"] is True and vram_r["reserve_mib"] == 2048
            code, save_r = req(f"{base}/slots/0?action=save", "POST", {"filename": "conv1.slot"})
            assert code == 200 and save_r["n_saved"] > 0
            code, rest_r = req(f"{base}/slots/0?action=restore", "POST", {"filename": "conv1.slot"})
            assert code == 200 and rest_r["n_restored"] > 0

            code, met = req(f"{base}/metrics?requests=all")
            assert code == 200 and met["totals"]["requests"] >= 9 and len(met["requests"]) >= 9
            code, prom = req(f"{base}/metrics/prometheus")
            assert code == 200 and "llamacpp:tokens_predicted_total" in prom and "strata:drafts_accepted_total" in prom
            code, v1s = req(f"{base}/v1/status")
            assert code == 200 and v1s["service"] == "strata" and v1s["structured_output"]["constrained_decoding"] is True
            code, reqs_list = req(f"{base}/api/requests")
            assert code == 200 and len(reqs_list["requests"]) >= 9
            first_id = reqs_list["requests"][0]["id"]
            code, req_det = req(f"{base}/api/requests?id={first_id}")
            assert code == 200 and req_det["id"] == first_id and "output" in req_det

            code, unl = req(f"{base}/unload", "POST", {})
            assert code == 200 and unl["status"] == "unloaded"
            code, h_unl = req(f"{base}/health")
            assert code == 200 and h_unl["loaded"] is False
            code, ld = req(f"{base}/load", "POST", {})
            assert code == 200 and ld["status"] == "loaded"

            # 11. Verify console pass-through AND log file tee (never silently swallowed!)
            log_text = log_path.read_text(encoding="utf-8", errors="replace")
            assert "strata serve: mock engine loaded" in log_text, f"engine stderr missing from log: {log_text!r}"
            assert "[strata-blood] READY" in log_text, f"READY banner missing from log: {log_text!r}"

            proc.terminate()
            try:
                _, stderr_bytes = proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                _, stderr_bytes = proc.communicate()
            console_text = stderr_bytes.decode("utf-8", errors="replace")
            assert "strata serve: mock engine loaded" in console_text, f"engine stderr missing from console: {console_text!r}"
            assert "[strata-blood] READY" in console_text, f"READY banner missing from console: {console_text!r}"

            print("ALL 10 LIVE MOCK C-API INTEGRATION SUITES + CONSOLE/LOG TEE PASSED ON PORT", args.port)
            return 0
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    raise SystemExit(main())
