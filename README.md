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

| Metric | Stock `strata-relic` (Python) | `strata-relic-blood` (Blood + C-API) | Delta |
|---|---:|---:|---:|
| Requests completed (120s) | `59` | **`62`** | **`+5.1%`** |
| Total completion tokens | `19,470` | **`21,078`** | **`+8.3%`** (`+1,608 tok`) |
| **Aggregate Client Decode** | `206.79 tok/s` | **`223.74 tok/s`** | **`+8.2%`** (`+16.95 tok/s`) |
| **Aggregate Server Decode** | `205.93 tok/s` | **`222.17 tok/s`** | **`+7.9%`** (`+16.24 tok/s`) |
| **Median Client Decode** | `209.54 tok/s` | **`227.28 tok/s`** | **`+8.5%`** (`+17.74 tok/s`) |
| **Median Server Decode** | `205.30 tok/s` | **`223.45 tok/s`** | **`+8.8%`** (`+18.15 tok/s`) |
| **Aggregate Client E2E (active / wall)** | `162.35 / 161.97 tok/s` | **`175.49 / 175.32 tok/s`** | **`+8.1% / +8.2%`** |
| Aggregate Server Prefill | `2,018.03 tok/s` | **`2,035.37 tok/s`** | `+0.9%` |
| TTFT (mean / median / p95) | `441.7 / 267.3 / 1,150.5 ms` | **`422.3 / 258.6 / 1,099.7 ms`** | **`-4.4% / -3.3% / -4.4%`** |
| Host / SSE overhead (median) | `3.05 ms/req` | **`1.17 ms/req`** | **`-61.6%`** |
| SSE frames sent (window-batched) | `18,318` | **`7,108`** | **`-61.2%`** |
| DFlash2 draft acceptance | `63.81%` (`12,917/20,244`) | **`64.91%`** (`14,085/21,698`) | `+1.10 pp` |
| Peak single-request decode | `254.2 tok/s` | **`296.6 tok/s`** | **`+16.7%`** |
| VRAM used (end of run) | `15,711 / 16,376 MiB` | **`15,352 / 16,376 MiB`** | `-359 MiB` |

### Per-Workload Breakdown (6/6 Workloads Faster)

| Workload | Server Decode (`tok/s`) | Client E2E (`tok/s`) | Mean TTFT (`ms`) |
|---|---:|---:|---:|
| `code_gen_off_512` (C11 ring buffer, 512 tok) | `207.9` → **`228.8`** (`+10.1%`) | `190.1` → **`206.8`** (`+8.8%`) | `237.8` → `241.2` (`+1.5%`) |
| `prose_off_512` (technical deep-dive, 512 tok) | `184.6` → **`198.8`** (`+7.7%`) | `168.9` → **`181.2`** (`+7.3%`) | `266.6` → **`259.5`** (`-2.7%`) |
| `reason_low_384` (math + low reasoning, 384 tok) | `237.0` → **`257.7`** (`+8.8%`) | `203.4` → **`220.8`** (`+8.5%`) | `276.2` → **`255.8`** (`-7.4%`) |
| `long_prefill_off_256` (~2K prompt summary, 256 tok) | `201.6` → **`218.6`** (`+8.4%`) | `77.5` → **`86.7`** (`+11.9%`) | `1,165.3` → **`1,092.8`** (`-6.2%`) |
| `tool_call_low_256` (XML tool call + reasoning) | `170.6` → **`190.7`** (`+11.8%`) | `67.4` → **`77.5`** (`+15.0%`) | `430.8` → `468.8` (`+8.8%`) |
| `json_struct_off_384` (structured JSON output, 384 tok) | `221.4` → **`233.6`** (`+5.5%`) | `193.7` → **`203.4`** (`+5.0%`) | `254.9` → **`249.7`** (`-2.1%`) |

### Host-Layer Microbenchmarks (`blood bench` & `--bench-loopback`)

- **Qwen4 `by_id` SIMD parser:** `2.86 ns/iter` median (`3.5 MiB` peak RSS)
- **StopMatcher (active):** `5.68 ns/iter` median
- **SSE frame encoding (`@budget(max_heap_allocs: 0)`):** `8.75 ns/iter` Anthropic, `9.72 ns/iter` OpenAI
- **ABBA Loopback SSE (10 rounds × 256 tok):** `9.0 ns/tok` OpenAI, `8.5 ns/tok` Anthropic, `steady_heap_allocs=0`, `3,928 KiB` host RSS

Raw JSON reports:
- Stock baseline: [`benchmarks/stock-strata-relic-rtx4080-512k_20261231_004808.json`](benchmarks/stock-strata-relic-rtx4080-512k_20261231_004808.json)
- Blood port: [`benchmarks/strata-relic-blood-rtx4080-512k_20261231_010743.json`](benchmarks/strata-relic-blood-rtx4080-512k_20261231_010743.json)

Reproduce locally:

```powershell
python .\tools\bench_official.py --url http://127.0.0.1:8084 --label strata-relic-blood --duration 120
```

## CPU-Only Build & Verification Gate

Runs check, tests (including `@budget(max_heap_allocs: 0)` SSE hot-path assertions), lint, `--opt 3 --lto full` build, mock C-API live HTTP suite (port 8089), Qwen4 `chat_template.jinja` parity check (port 8091), `--doctor-capi` against `strata_capi.dll`, and benchmarks without touching port 8084 or the GPU:

```powershell
.\tools\build-gate.ps1
```
