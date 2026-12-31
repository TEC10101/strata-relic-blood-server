"""Official reproducible timed SSE benchmark for strata-relic (stock Python) vs strata-relic-blood.

Runs a deterministic greedy (temperature=0, seed=42) multi-workload streaming SSE suite
for `--duration` seconds (default 120s = 2 minutes) after a 1-request warmup, recording:
  - Client-side SSE TTFT, decode tok/s, E2E tok/s, SSE chunk count, total tokens
  - Server-reported /v1/status `last_timings` (engine decode tok/s, prompt prefill tok/s,
    KV cache reuse, DFlash2 draft offered/accepted)
  - Host overhead delta (server engine decode ms vs client wall decode ms)
  - Hardware telemetry (GPU VRAM, util, temp, power, host RAM)

Usage:
    python tools/bench_official.py --url http://127.0.0.1:8084 --label stock-strata-relic --duration 120
    python tools/bench_official.py --url http://127.0.0.1:8084 --label strata-relic-blood --duration 120
"""
from __future__ import annotations

import argparse
import json
import statistics
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path


def get_json(url: str, timeout: float = 10.0) -> dict:
    with urllib.request.urlopen(url, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", errors="replace"))


LONG_CONTEXT_DOC = "\n".join(
    f"Section {i:02d}: Speculative decoding with a DFlash2 draft head proposes up to 8 tokens per "
    f"target verification pass while expert weights for Qwen4-35B-A3B Q4_K_S stream across PCIe "
    f"and direct NVMe PLE I/O under a 512K INT8 KV context budget on a 16 GiB RTX 4080."
    for i in range(1, 55)
)

TOOLS_SCHEMA = [
    {
        "type": "function",
        "function": {
            "name": "read_file",
            "description": "Read lines from a source file on disk.",
            "parameters": {
                "type": "object",
                "properties": {
                    "path": {"type": "string", "description": "File path"},
                    "start_line": {"type": "integer", "description": "1-based start line"},
                    "end_line": {"type": "integer", "description": "1-based end line"},
                },
                "required": ["path"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "grep_code",
            "description": "Search for a symbol across the repository.",
            "parameters": {
                "type": "object",
                "properties": {
                    "pattern": {"type": "string"},
                    "glob": {"type": "string"},
                },
                "required": ["pattern"],
            },
        },
    },
]


def build_workloads(model_id: str) -> list[tuple[str, dict]]:
    return [
        (
            "code_gen_off_512",
            {
                "model": model_id,
                "messages": [
                    {"role": "system", "content": "You are a systems programmer. Write clean, complete code."},
                    {
                        "role": "user",
                        "content": "Write a complete single-file C11 lock-free SPSC ring buffer with power-of-two masking, cache-line padding, and a self-test main().",
                    },
                ],
                "reasoning_effort": "off",
                "temperature": 0.0,
                "seed": 42,
                "max_tokens": 512,
                "stream": True,
                "stream_options": {"include_usage": True},
            },
        ),
        (
            "prose_off_512",
            {
                "model": model_id,
                "messages": [
                    {"role": "system", "content": "Write detailed technical explanations."},
                    {
                        "role": "user",
                        "content": "Explain in detail how speculative decoding, KV cache quantization to INT8, and Mixture-of-Experts resident caching interact on a 16 GB consumer GPU.",
                    },
                ],
                "reasoning_effort": "off",
                "temperature": 0.0,
                "seed": 42,
                "max_tokens": 512,
                "stream": True,
                "stream_options": {"include_usage": True},
            },
        ),
        (
            "reason_low_384",
            {
                "model": model_id,
                "messages": [
                    {
                        "role": "user",
                        "content": "A GPU transfers 28 MiB of MoE experts per token over PCIe 4.0 x16 at 24 GB/s effective bandwidth while computing attention in 0.8 ms. Calculate the token latency and tok/s with a 55% expert cache hit rate and 3.2 accepted tokens per speculative window.",
                    },
                ],
                "reasoning_effort": "low",
                "temperature": 0.0,
                "seed": 42,
                "max_tokens": 384,
                "stream": True,
                "stream_options": {"include_usage": True},
            },
        ),
        (
            "long_prefill_off_256",
            {
                "model": model_id,
                "messages": [
                    {"role": "system", "content": "Summarize technical notes concisely in bullet points."},
                    {
                        "role": "user",
                        "content": f"Read the notes below and extract the key architectural numbers and mechanisms:\n\n{LONG_CONTEXT_DOC}",
                    },
                ],
                "reasoning_effort": "off",
                "temperature": 0.0,
                "seed": 42,
                "max_tokens": 256,
                "stream": True,
                "stream_options": {"include_usage": True},
            },
        ),
        (
            "tool_call_low_256",
            {
                "model": model_id,
                "messages": [
                    {"role": "system", "content": "Use tools to inspect files before answering."},
                    {
                        "role": "user",
                        "content": "Find where strata_engine_generate is defined in the C-API source tree and inspect its signature.",
                    },
                ],
                "tools": TOOLS_SCHEMA,
                "reasoning_effort": "low",
                "temperature": 0.0,
                "seed": 42,
                "max_tokens": 256,
                "stream": True,
                "stream_options": {"include_usage": True},
            },
        ),
        (
            "json_struct_off_384",
            {
                "model": model_id,
                "messages": [
                    {
                        "role": "user",
                        "content": "Output a detailed JSON object describing an RTX 4080 inference benchmark profile with fields: gpu, vram_gib, context_tokens, kv_quant, drafter, expert_cache, and metrics (list of 5 metric objects with name, unit, and description).",
                    },
                ],
                "reasoning_effort": "off",
                "temperature": 0.0,
                "seed": 42,
                "max_tokens": 384,
                "stream": True,
                "stream_options": {"include_usage": True},
            },
        ),
    ]


def run_sse_request(base_url: str, payload: dict, timeout: float = 120.0) -> dict:
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        f"{base_url}/v1/chat/completions",
        data=data,
        headers={"Content-Type": "application/json", "Accept": "text/event-stream"},
        method="POST",
    )
    t0 = time.perf_counter()
    first_tok_t: float | None = None
    sse_events = 0
    content_chars = 0
    reasoning_chars = 0
    tool_calls_seen = 0
    usage = None
    finish_reason = None
    inline_timings = None

    with urllib.request.urlopen(req, timeout=timeout) as resp:
        assert resp.status == 200, f"HTTP {resp.status}"
        for raw_line in resp:
            line = raw_line.decode("utf-8", errors="replace").strip()
            if not line.startswith("data:"):
                continue
            body = line[5:].strip()
            if body == "[DONE]":
                break
            if not body:
                continue
            sse_events += 1
            obj = json.loads(body)
            if obj.get("usage"):
                usage = obj["usage"]
            if obj.get("timings"):
                inline_timings = obj["timings"]
            choices = obj.get("choices") or []
            if choices:
                c0 = choices[0]
                if c0.get("finish_reason"):
                    finish_reason = c0["finish_reason"]
                delta = c0.get("delta") or {}
                rc = delta.get("reasoning_content") or ""
                ct = delta.get("content") or ""
                tcs = delta.get("tool_calls") or []
                if rc or ct or tcs:
                    if first_tok_t is None:
                        first_tok_t = time.perf_counter()
                    reasoning_chars += len(rc)
                    content_chars += len(ct)
                    tool_calls_seen += len(tcs)

    t1 = time.perf_counter()
    total_ms = (t1 - t0) * 1000.0
    ttft_ms = ((first_tok_t - t0) * 1000.0) if first_tok_t is not None else total_ms
    decode_wall_ms = max(0.001, total_ms - ttft_ms)

    prompt_tokens = int((usage or {}).get("prompt_tokens", 0))
    completion_tokens = int((usage or {}).get("completion_tokens", 0))
    client_e2e_tps = (completion_tokens / (total_ms / 1000.0)) if total_ms > 0 else 0.0
    client_decode_tps = (
        max(0, completion_tokens - 1) / (decode_wall_ms / 1000.0)
        if completion_tokens > 1 and decode_wall_ms > 0
        else client_e2e_tps
    )

    # Fetch server-reported last_timings immediately after completion
    srv_status = get_json(f"{base_url}/v1/status")
    last_timings = srv_status.get("last_timings") or inline_timings or {}
    machine = srv_status.get("machine") or {}

    return {
        "total_ms": round(total_ms, 2),
        "ttft_ms": round(ttft_ms, 2),
        "decode_wall_ms": round(decode_wall_ms, 2),
        "sse_events": sse_events,
        "prompt_tokens": prompt_tokens,
        "completion_tokens": completion_tokens,
        "content_chars": content_chars,
        "reasoning_chars": reasoning_chars,
        "tool_calls_seen": tool_calls_seen,
        "finish_reason": finish_reason,
        "client_e2e_tps": round(client_e2e_tps, 2),
        "client_decode_tps": round(client_decode_tps, 2),
        "server_timings": last_timings,
        "gpu": machine.get("gpu") or {},
        "ram": machine.get("ram") or {},
    }


def pct(vals: list[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
    return s[idx]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://127.0.0.1:8084")
    ap.add_argument("--label", required=True)
    ap.add_argument("--duration", type=float, default=120.0)
    ap.add_argument("--out-dir", default="")
    args = ap.parse_args()

    base = args.url.rstrip("/")
    health = get_json(f"{base}/health")
    status_before = get_json(f"{base}/v1/status")
    metrics_before = get_json(f"{base}/metrics")
    model_id = health.get("model") or status_before.get("model") or "Qwen4-35B-A3B-GSQ-RCO-Q4_K_S"

    print(f"[bench] target={base} label={args.label} model={model_id} engine={status_before.get('engine')} duration={args.duration:.0f}s", flush=True)
    print(f"[bench] max_context={health.get('max_context')} loaded={health.get('loaded')}", flush=True)

    workloads = build_workloads(model_id)

    # 1-request warmup (excluded from timed metrics)
    print("[bench] running 1-request warmup...", flush=True)
    warm = run_sse_request(
        base,
        {
            "model": model_id,
            "messages": [{"role": "user", "content": "Reply with the word READY."}],
            "reasoning_effort": "off",
            "temperature": 0.0,
            "seed": 42,
            "max_tokens": 16,
            "stream": True,
            "stream_options": {"include_usage": True},
        },
    )
    print(f"[bench] warmup done: {warm['completion_tokens']} tok in {warm['total_ms']:.1f} ms", flush=True)

    # Official timed window
    records: list[dict] = []
    t_start = time.perf_counter()
    deadline = t_start + args.duration
    i = 0
    while True:
        now = time.perf_counter()
        if now >= deadline:
            break
        wname, base_payload = workloads[i % len(workloads)]
        # Make each cycle have a unique tiny turn tag so KV prefix reuse does not trivially cache 100% of every later cycle
        cycle = i // len(workloads)
        payload = json.loads(json.dumps(base_payload))
        if cycle > 0:
            payload["messages"][-1]["content"] = f"[Run #{cycle + 1}] " + payload["messages"][-1]["content"]

        rec = run_sse_request(base, payload)
        rec["index"] = i
        rec["cycle"] = cycle
        rec["workload"] = wname
        rec["elapsed_s"] = round(time.perf_counter() - t_start, 2)
        records.append(rec)

        srv_tps = float((rec["server_timings"] or {}).get("predicted_per_second") or 0.0)
        dr_acc = int((rec["server_timings"] or {}).get("draft_n_accepted") or 0)
        dr_off = int((rec["server_timings"] or {}).get("draft_n") or 0)
        acc_pct = (100.0 * dr_acc / dr_off) if dr_off > 0 else 0.0
        print(
            f"  [{rec['elapsed_s']:6.1f}s] #{i+1:02d} {wname:20s} "
            f"tok={rec['completion_tokens']:3d} ttft={rec['ttft_ms']:6.1f}ms "
            f"client_dec={rec['client_decode_tps']:6.1f} client_e2e={rec['client_e2e_tps']:6.1f} "
            f"srv_dec={srv_tps:6.1f} tok/s draft={acc_pct:4.1f}% ({dr_acc}/{dr_off})",
            flush=True,
        )
        i += 1

    wall_s = time.perf_counter() - t_start
    status_after = get_json(f"{base}/v1/status")
    metrics_after = get_json(f"{base}/metrics")

    # Aggregate statistics
    tot_prompt_tok = sum(r["prompt_tokens"] for r in records)
    tot_comp_tok = sum(r["completion_tokens"] for r in records)
    tot_sse = sum(r["sse_events"] for r in records)
    tot_req_wall_s = sum(r["total_ms"] for r in records) / 1000.0
    tot_dec_wall_s = sum(r["decode_wall_ms"] for r in records) / 1000.0

    srv_pred_n = sum(int((r["server_timings"] or {}).get("predicted_n") or 0) for r in records)
    srv_pred_ms = sum(float((r["server_timings"] or {}).get("predicted_ms") or 0.0) for r in records)
    srv_prompt_n = sum(int((r["server_timings"] or {}).get("prompt_n") or 0) for r in records)
    srv_prompt_ms = sum(float((r["server_timings"] or {}).get("prompt_ms") or 0.0) for r in records)
    srv_draft_n = sum(int((r["server_timings"] or {}).get("draft_n") or 0) for r in records)
    srv_draft_acc = sum(int((r["server_timings"] or {}).get("draft_n_accepted") or 0) for r in records)

    ttfts = [r["ttft_ms"] for r in records]
    c_dec_list = [r["client_decode_tps"] for r in records]
    c_e2e_list = [r["client_e2e_tps"] for r in records]
    s_dec_list = [float((r["server_timings"] or {}).get("predicted_per_second") or 0.0) for r in records if (r["server_timings"] or {}).get("predicted_per_second")]

    agg_client_e2e_tps = tot_comp_tok / wall_s if wall_s > 0 else 0.0
    agg_client_active_e2e_tps = tot_comp_tok / tot_req_wall_s if tot_req_wall_s > 0 else 0.0
    agg_client_decode_tps = max(0, tot_comp_tok - len(records)) / tot_dec_wall_s if tot_dec_wall_s > 0 else 0.0
    agg_server_decode_tps = (srv_pred_n / (srv_pred_ms / 1000.0)) if srv_pred_ms > 0 else 0.0
    agg_server_prompt_tps = (srv_prompt_n / (srv_prompt_ms / 1000.0)) if srv_prompt_ms > 0 else 0.0
    draft_accept_pct = (100.0 * srv_draft_acc / srv_draft_n) if srv_draft_n > 0 else 0.0
    # Per-request host/SSE overhead: client total_ms minus server (prompt_ms + predicted_ms)
    host_overhead_ms = [
        round(
            r["total_ms"]
            - float((r["server_timings"] or {}).get("prompt_ms") or 0.0)
            - float((r["server_timings"] or {}).get("predicted_ms") or 0.0),
            2,
        )
        for r in records
        if (r["server_timings"] or {}).get("predicted_ms")
    ]

    by_workload: dict[str, dict] = {}
    for wname, _ in workloads:
        wrecs = [r for r in records if r["workload"] == wname]
        if not wrecs:
            continue
        by_workload[wname] = {
            "count": len(wrecs),
            "tokens": sum(r["completion_tokens"] for r in wrecs),
            "mean_ttft_ms": round(statistics.mean(r["ttft_ms"] for r in wrecs), 2),
            "mean_client_decode_tps": round(statistics.mean(r["client_decode_tps"] for r in wrecs), 2),
            "mean_client_e2e_tps": round(statistics.mean(r["client_e2e_tps"] for r in wrecs), 2),
            "mean_server_decode_tps": round(
                statistics.mean(float((r["server_timings"] or {}).get("predicted_per_second") or 0.0) for r in wrecs), 2
            ),
        }

    summary = {
        "label": args.label,
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "url": base,
        "model": model_id,
        "engine": status_before.get("engine"),
        "max_context": health.get("max_context"),
        "duration_target_s": args.duration,
        "duration_actual_s": round(wall_s, 2),
        "requests_completed": len(records),
        "total_prompt_tokens": tot_prompt_tok,
        "total_completion_tokens": tot_comp_tok,
        "total_sse_events": tot_sse,
        "aggregate_wall_e2e_tps": round(agg_client_e2e_tps, 2),
        "aggregate_active_e2e_tps": round(agg_client_active_e2e_tps, 2),
        "aggregate_client_decode_tps": round(agg_client_decode_tps, 2),
        "aggregate_server_decode_tps": round(agg_server_decode_tps, 2),
        "aggregate_server_prompt_tps": round(agg_server_prompt_tps, 2),
        "client_decode_tps_mean": round(statistics.mean(c_dec_list), 2) if c_dec_list else 0.0,
        "client_decode_tps_median": round(statistics.median(c_dec_list), 2) if c_dec_list else 0.0,
        "client_decode_tps_p95": round(pct(c_dec_list, 95), 2),
        "client_e2e_tps_mean": round(statistics.mean(c_e2e_list), 2) if c_e2e_list else 0.0,
        "client_e2e_tps_median": round(statistics.median(c_e2e_list), 2) if c_e2e_list else 0.0,
        "server_decode_tps_mean": round(statistics.mean(s_dec_list), 2) if s_dec_list else 0.0,
        "server_decode_tps_median": round(statistics.median(s_dec_list), 2) if s_dec_list else 0.0,
        "ttft_ms_mean": round(statistics.mean(ttfts), 2) if ttfts else 0.0,
        "ttft_ms_median": round(statistics.median(ttfts), 2) if ttfts else 0.0,
        "ttft_ms_p95": round(pct(ttfts, 95), 2),
        "host_overhead_ms_mean": round(statistics.mean(host_overhead_ms), 2) if host_overhead_ms else 0.0,
        "host_overhead_ms_median": round(statistics.median(host_overhead_ms), 2) if host_overhead_ms else 0.0,
        "host_overhead_ms_p95": round(pct(host_overhead_ms, 95), 2),
        "draft_offered": srv_draft_n,
        "draft_accepted": srv_draft_acc,
        "draft_accept_pct": round(draft_accept_pct, 2),
        "gpu_after": (status_after.get("machine") or {}).get("gpu") or {},
        "ram_after": (status_after.get("machine") or {}).get("ram") or {},
        "by_workload": by_workload,
    }

    report = {
        "summary": summary,
        "health": health,
        "status_before": status_before,
        "status_after": status_after,
        "metrics_before_totals": metrics_before.get("totals"),
        "metrics_after_totals": metrics_after.get("totals"),
        "requests": records,
    }

    out_dir = Path(args.out_dir) if args.out_dir else (Path(__file__).resolve().parents[1] / "benchmarks")
    out_dir.mkdir(parents=True, exist_ok=True)
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
    out_path = out_dir / f"{args.label}_{ts}.json"
    out_path.write_text(json.dumps(report, indent=2), encoding="utf-8")

    print("\n================ OFFICIAL BENCHMARK SUMMARY ================")
    print(f"Label:                     {summary['label']}")
    print(f"Duration:                  {summary['duration_actual_s']}s ({summary['requests_completed']} requests)")
    print(f"Total Tokens:              {summary['total_completion_tokens']} completion / {summary['total_prompt_tokens']} prompt ({summary['total_sse_events']} SSE events)")
    print(f"Aggregate Client Decode:   {summary['aggregate_client_decode_tps']} tok/s (mean={summary['client_decode_tps_mean']}, median={summary['client_decode_tps_median']})")
    print(f"Aggregate Server Decode:   {summary['aggregate_server_decode_tps']} tok/s (mean={summary['server_decode_tps_mean']}, median={summary['server_decode_tps_median']})")
    print(f"Aggregate Client E2E:      {summary['aggregate_active_e2e_tps']} tok/s active / {summary['aggregate_wall_e2e_tps']} tok/s wall")
    print(f"Aggregate Server Prefill:  {summary['aggregate_server_prompt_tps']} tok/s")
    print(f"TTFT (ms):                 mean={summary['ttft_ms_mean']} median={summary['ttft_ms_median']} p95={summary['ttft_ms_p95']}")
    print(f"Host/SSE Overhead (ms/req):mean={summary['host_overhead_ms_mean']} median={summary['host_overhead_ms_median']} p95={summary['host_overhead_ms_p95']}")
    print(f"DFlash2 Draft Acceptance:  {summary['draft_accept_pct']}% ({summary['draft_accepted']}/{summary['draft_offered']})")
    print(f"Saved JSON report:         {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
