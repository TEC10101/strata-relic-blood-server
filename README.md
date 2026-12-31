# strata-relic-blood

Native [Blood](https://github.com/anomalyco/blood) (`0.0.27`) HTTP/SSE server with 1:1 API & WebUI parity for [`KyokoTanaami/strata-relic`](https://github.com/KyokoTanaami/strata-relic) (patched Strata `v0.2.37` / engine `0.1.89` with DFlash2 Stage 1 drafting, confirmed 64-token copy streaks, prompt-seeded routing, shadow transfers, and overlapped direct PLE I/O).

Loads the companion C11 ABI bridge (`..\strata-relic-capi\build\bin\strata_capi.dll`) directly in-process via `LoadLibraryA` / `dlopen`, eliminating Python, subprocess spawning, Win32 pipe IPC, ASCII token parsing, and base64 grammar-mask round-trips.

## Architecture

- **`strata-relic-capi`** ([`TEC10101/strata-relic-capi`](https://github.com/TEC10101/strata-relic-capi), `..\strata-relic-capi`): Exact-math (`/fp:precise`, 0 `--use_fast_math`) C11 ABI DLL (`strata_capi.dll`) wrapping the 37-file patched `strata-relic` serve loop and native C++ `PackBpeCodec` tokenizer (100% token-ID parity with `strata_tokenizer.py`).
- **`strata-relic-blood`** (this repo):
  - `c_src/strata_dl.c`: Dynamic loader (`LoadLibraryA`/`dlsym`), live NVML + OS hardware telemetry, and persistent zero-copy ring-buffer generation runner with in-process grammar bitmask rendezvous.
  - `ffi/strata_capi.blood`: Byte-exact `@repr(C)` ABI mirrors verified against MSVC `sizeof`, Strata JSON run-config parser, and `LiveEngine` implementation.
  - `chat/`: Byte-exact Qwen4 `chat_template.jinja` renderer (with `preserve_thinking`, `tool_call_id` reordering, per-segment `allow_special` anti-injection, and `tool_choice` forced openings), zero-alloc SIMD `StreamOutputParser` (`by_id` PUA control marks + plain-text Markdown-aware XML/JSON tool parser), and zero-alloc `StopMatcher`.
  - `server/`: Full OpenAI (`/v1/chat/completions`, `/v1/completions`, `/completion`, `/v1/responses`), Anthropic (`/v1/messages`, `/v1/v1/messages`, `/v1/messages/count_tokens`), Tokenizer (`/tokenize`, `/detokenize`, `/apply-template`), Control (`/load`, `/unload`, `/v1/load`, `/v1/unload`, `/v1/vram`, `/slots`, `/slots/{id}`), Telemetry (`/health`, `/status`, `/v1/status`, `/v1/telemetry`, `/metrics`, `/metrics/prometheus`, `/props`, `/settings`, `/config`, `/mcp`, `/api/requests`, `/api/expert-heat`), and static Strata WebUI serving (`/` and `/api-monitor`).
  - **In-process speculative grammar constraints:** Uses Blood's `pkg/grammar` (`bg_*`) directly against `strata_capi.dll`'s `StrataMaskCb`, running unmasked DFlash2 windows during `<think>...</think>` with automatic window cut on `</think>` and masked multi-row speculative verification for the constrained JSON output.

## Quick Start (RTX 4080 16 GiB — Qwen4-35B-A3B Q4_K_S + DFlash2 Stage 1)

Copy `configs/rtx4080-16gb-q4ks.example.json` to `configs/rtx4080-16gb-q4ks.local.json` (`*.local.json` is gitignored) and adjust local model/CUDA paths or `allowed_hosts` (e.g. Tailscale tailnet suffix or `STRATA_ALLOWED_HOSTS`).

```powershell
# Default port 8084 (stop Python strata-relic first if running on 8084):
.\run-strata-blood.ps1

# Or run on an alternate port (e.g., 8086):
.\run-strata-blood.ps1 -Port 8086
```

Open `http://127.0.0.1:8084/` for the Strata WebUI (Chat, Monitor, Experts, Settings) or `http://127.0.0.1:8084/api-monitor` for the live API Request Monitor.

## Official 2-Minute RTX 4080 Benchmark (Stock `strata-relic` vs `strata-relic-blood`)

Measured back-to-back on the same NVIDIA GeForce RTX 4080 (16 GiB), same `Qwen4-35B-A3B-GSQ-RCO-Q4_K_S` model (`524,288` context, INT8 KV with `32,768` KV resident, `--ple-io direct`, `--resident-experts`, DFlash2 Stage 1 drafter, `--spec 8`, `--draft-cap 64`), using [`tools/bench_official.py`](tools/bench_official.py) (`temperature=0`, `seed=42`, 1-request warmup + 120s continuous streaming SSE across 6 repeating workloads).

### Aggregate Results (120s Continuous Streaming SSE)

| Metric | Stock `strata-relic` (Python) | `strata-relic-blood` (Initial) | `strata-relic-blood` (Tuned v2) | Tuned v2 vs Stock |
|---|---:|---:|---:|---:|
| Requests completed (120s) | `59` | `62` | **`62`** | **`+5.1%`** |
| Total completion tokens | `19,470` | `21,078` | **`20,912`** | **`+7.4%`** (`+1,442 tok`) |
| **Aggregate Client Decode** | `206.79 tok/s` | `223.74 tok/s` | **`214.13 tok/s`** | **`+3.5%`** (`+7.34 tok/s`) |
| **Aggregate Server Decode** | `205.93 tok/s` | `222.17 tok/s` | **`213.32 tok/s`** | **`+3.6%`** (`+7.39 tok/s`) |
| **Aggregate Client E2E (active / wall)** | `162.35 / 161.97 tok/s` | `175.49 / 175.32 tok/s` | **`172.16 / 171.93 tok/s`** | **`+6.0% / +6.1%`** |
| **Aggregate Server Prefill** | `2,018.03 tok/s` | `2,035.37 tok/s` | **`2,181.85 tok/s`** | **`+8.1%`** (`+163.8 tok/s`) |
| **TTFT Mean** | `441.71 ms` | `422.25 ms` | **`388.60 ms`** | **`-12.0%`** (`-53.1 ms`) |
| **TTFT Median / p95** | `267.3 / 1,150.5 ms` | `258.6 / 1,099.7 ms` | **`237.3 / 1,094.1 ms`** | **`-11.2% / -4.9%`** |
| **Host / SSE Overhead (mean / med)** | `4.88 / 3.05 ms` | `3.94 / 1.17 ms` | **`1.95 / 0.98 ms`** | **`-60.0% / -67.9%`** |
| **Host / SSE Overhead (p95 / max)** | `12.23 / 14.97 ms` | `29.56 / 41.08 ms` | **`10.56 / 10.88 ms`** | **`-13.7% / -27.3%`** |
| NVML event-loop freezes (≥ 15 ms) | `0` | `5` | **`0`** | **eliminated** |
| Conversation park (short / 4.5K tok) | `~22 / ~37 ms` | `~22 / ~37 ms` | **`2.6–3.4 / 7.4–8.1 ms`** | **`~6–8×` faster** |
| SSE frames sent (window-batched) | `18,318` | `7,108` | **`7,003`** | **`-61.8%`** |
| DFlash2 draft acceptance | `63.81%` (`12,917/20,244`) | `64.91%` (`14,085/21,698`) | **`65.88%`** (`14,105/21,410`) | **`+2.07 pp`** |
| VRAM used (end of run) | `15,711 / 16,376 MiB` | `15,352 / 16,376 MiB` | **`15,429 / 16,376 MiB`** | **`-282 MiB`** |

> *Note on decode variance:* Decode tok/s in Strata is ~99% GPU CUDA-graph + PCIe/CPU MoE bound and varies ~3–4% across 2-minute runs on WDDM RTX 4080 (`~213–222 tok/s`) depending on startup PCIe probe (`23.4` vs `26.8 GB/s`) and desktop VRAM headroom (`5,449–5,505` auto-sized resident experts). Exact math (`STRATA_EXACT=1`) is preserved throughout.

### Per-Workload Breakdown (6/6 Workloads Faster TTFT & E2E vs Stock)

| Workload | Mean TTFT (`ms`): Stock → Initial → **Tuned v2** | Server Decode (`tok/s`): Stock → Initial → **Tuned v2** | Client E2E (`tok/s`): Stock → Initial → **Tuned v2** |
|---|---:|---:|---:|
| `code_gen_off_512` (C11 ring buffer, 512 tok) | `237.8` → `241.2` → **`221.8`** (`-6.7%`) | `207.9` → `228.8` → **`228.0`** (`+9.7%`) | `190.1` → `206.8` → **`208.1`** (`+9.5%`) |
| `prose_off_512` (technical deep-dive, 512 tok) | `266.6` → `259.5` → **`230.6`** (`-13.5%`) | `184.6` → `198.8` → **`188.8`** (`+2.3%`) | `168.9` → `181.2` → **`174.6`** (`+3.4%`) |
| `reason_low_384` (math + low reasoning, 384 tok) | `276.2` → `255.8` → **`225.5`** (`-18.4%`) | `237.0` → `257.7` → **`243.5`** (`+2.7%`) | `203.4` → `220.7` → **`214.1`** (`+5.3%`) |
| `long_prefill_off_256` (~4.4K prompt summary) | `1,165.3` → `1,092.8` → **`1,090.2`** (`-6.4%`) | `201.6` → `218.6` → **`198.4`** (`-1.6%`) | `77.5` → `86.7` → **`81.7`** (`+5.4%`) |
| `tool_call_low_256` (streaming XML tool call) | `430.8` → `468.8` → **`374.3`** (`-13.1%` vs Stock, `-20.2%` vs Initial) | `170.6` → `190.7` → **`173.5`** (`+1.7%`) | `67.4` → `77.5` → **`72.5`** (`+7.6%`) |
| `json_struct_off_384` (structured JSON output) | `254.9` → `249.7` → **`221.6`** (`-13.1%`) | `221.4` → `233.6` → **`221.9`** (`+0.2%`) | `193.7` → `203.4` → **`197.6`** (`+2.0%`) |

### Host-Layer Microbenchmarks (`blood bench` & `--bench-loopback`, Matched PGO `--opt 3 --lto full`)

- **Qwen4 `by_id` SIMD parser:** `3.78 ns/iter` median (`3.6 MiB` peak RSS)
- **StopMatcher (active):** `5.68 ns/iter` median
- **SSE frame encoding (`@budget(max_heap_allocs: 0)`):** `9.10 ns/iter` Anthropic, `9.97 ns/iter` OpenAI
- **Single-pass `std.json.Pull` OpenAI chat parse:** `36.1 µs` (32K prompt, `5.4×` faster than DOM) / `304.7 µs` (128K prompt)
- **Zero-clone Qwen4 chat template (32K prompt):** `11.2 µs` (`3.4×` faster)
- **ABBA Loopback SSE (10 rounds × 256 tok):** **`4.0 ns/tok`** OpenAI, **`2.0 ns/tok`** Anthropic, `grammar_8draft_ns=343`, **`steady_heap_allocs=0`**, `3,900 KiB` host RSS

Raw JSON reports:
- Stock baseline: [`benchmarks/stock-strata-relic-rtx4080-512k_20261231_004808.json`](benchmarks/stock-strata-relic-rtx4080-512k_20261231_004808.json)
- Blood port (initial): [`benchmarks/strata-relic-blood-rtx4080-512k_20261231_010743.json`](benchmarks/strata-relic-blood-rtx4080-512k_20261231_010743.json)
- Blood port (tuned v2): [`benchmarks/strata-relic-blood-v2-rtx4080-512k_20261231_033434.json`](benchmarks/strata-relic-blood-v2-rtx4080-512k_20261231_033434.json)

Reproduce locally:

```powershell
python .\tools\bench_official.py --url http://127.0.0.1:8084 --label strata-relic-blood --duration 120
```

## CPU-Only Build & Verification Gate

Runs check, tests (including `@budget(max_heap_allocs: 0)` SSE hot-path assertions), lint, `--opt 3 --lto full` build, mock C-API live HTTP suite (port 8089), Qwen4 `chat_template.jinja` parity check (port 8091), `--doctor-capi` against `strata_capi.dll`, and benchmarks without touching port 8084 or the GPU:

```powershell
.\tools\build-gate.ps1
```
