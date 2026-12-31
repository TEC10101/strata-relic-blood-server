# strata-relic-blood

Native [Blood](https://github.com/anomalyco/blood) (`0.0.27`) HTTP/SSE server with 1:1 API & WebUI parity for [`KyokoTanaami/strata-relic`](https://github.com/KyokoTanaami/strata-relic) (patched Strata `v0.2.37` / engine `0.1.89` with DFlash2 Stage 1 drafting, confirmed 64-token copy streaks, prompt-seeded routing, shadow transfers, and overlapped direct PLE I/O).

Loads the companion C11 ABI bridge (`..\strata-relic-capi\build\bin\strata_capi.dll`) directly in-process via `LoadLibraryA` / `dlopen`, eliminating Python, subprocess spawning, Win32 pipe IPC, ASCII token parsing, and base64 grammar-mask round-trips.

## Architecture

- **`strata-relic-capi`** (`..\strata-relic-capi`): Exact-math (`/fp:precise`, 0 `--use_fast_math`) C11 ABI DLL (`strata_capi.dll`) wrapping the 37-file patched `strata-relic` serve loop and native C++ `PackBpeCodec` tokenizer (100% token-ID parity with `strata_tokenizer.py`).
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

## Official Timed Streaming Benchmark

```powershell
python .\tools\bench_official.py --url http://127.0.0.1:8084 --label strata-relic-blood --duration 120
```

## CPU-Only Build & Verification Gate

Runs check, tests (including `@budget(max_heap_allocs: 0)` SSE hot-path assertions), lint, `--opt 3 --lto full` build, mock C-API live HTTP suite (port 8089), Qwen4 `chat_template.jinja` parity check (port 8091), `--doctor-capi` against `strata_capi.dll`, and benchmarks without touching port 8084 or the GPU:

```powershell
.\tools\build-gate.ps1
```
