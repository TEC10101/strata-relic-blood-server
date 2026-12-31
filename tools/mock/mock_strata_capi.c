/*
 * tools/mock/mock_strata_capi.c - Deterministic CPU-only mock of strata_capi.dll (ABI v1).
 *
 * Exercises the REAL LiveEngine dynamic loader, PackBpe-style special token IDs (by_id PUA),
 * window-batched StrataTokenCb, in-process pkg/grammar StrataMaskCb bitmask verification,
 * logprobs, logit_bias, hold, cancellation, VRAM adjust, slot save/restore, and unload/reload
 * without touching the RTX 4080 GPU or port 8084.
 */
#define STRATA_CAPI_BUILDING 1
#include "strata/capi/strata_capi.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <unistd.h>
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000u); }
#endif

#define TOK_IM_START   256
#define TOK_IM_END     257
#define TOK_EOS        258
#define TOK_THINK_OPEN 259
#define TOK_THINK_END  260
#define TOK_CALL_OPEN  261
#define TOK_CALL_END   262
#define MOCK_VOCAB_SZ  263

static const char *SPECIAL_STRS[7] = {
    "<|im_start|>",
    "<|im_end|>",
    "<|endoftext|>",
    "<think>",
    "</think>",
    "<tool_call>",
    "</tool_call>"
};

static char g_last_err[256] = "";
static void set_err(const char *m) {
    if (!m) { g_last_err[0] = '\0'; return; }
    snprintf(g_last_err, sizeof(g_last_err), "%s", m);
}

struct StrataTokenizer {
    char byte_pieces[256][2];
};

struct StrataEngine {
    volatile int32_t cancel_flag;
    int64_t vram_reserve_mib;
    int64_t last_prompt_len;
};

STRATA_CAPI_EXPORT uint32_t strata_capi_abi_version(void) { return STRATA_CAPI_ABI_VERSION; }
STRATA_CAPI_EXPORT const char* strata_capi_engine_version(void) { return "0.1.89-relic-mock"; }
STRATA_CAPI_EXPORT const char* strata_last_error(void) { return g_last_err; }

STRATA_CAPI_EXPORT int32_t strata_cuda_mem_info(int32_t device_index, uint64_t* out_free_bytes, uint64_t* out_total_bytes) {
    (void)device_index;
    if (out_free_bytes) *out_free_bytes = 2048ull * 1024ull * 1024ull;
    if (out_total_bytes) *out_total_bytes = 16376ull * 1024ull * 1024ull;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_tok_open(const char* pack_or_tok_dir, StrataTokenizer** out_tok) {
    (void)pack_or_tok_dir;
    if (!out_tok) { set_err("null out_tok"); return STRATA_ERR_INVALID_ARG; }
    StrataTokenizer *t = (StrataTokenizer *)calloc(1, sizeof(StrataTokenizer));
    if (!t) return STRATA_ERR_OOM;
    for (int i = 0; i < 256; ++i) {
        t->byte_pieces[i][0] = (char)i;
        t->byte_pieces[i][1] = '\0';
    }
    *out_tok = t;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT void strata_tok_close(StrataTokenizer* tok) { free(tok); }

STRATA_CAPI_EXPORT int32_t strata_tok_info(const StrataTokenizer* tok, StrataTokenizerInfo* out_info) {
    if (!tok || !out_info) return STRATA_ERR_INVALID_ARG;
    memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = (uint32_t)sizeof(StrataTokenizerInfo);
    out_info->vocab_size = MOCK_VOCAB_SZ;
    out_info->eos_id = TOK_IM_END;
    out_info->pad_id = TOK_EOS;
    out_info->bos_id = -1;
    out_info->im_start_id = TOK_IM_START;
    out_info->im_end_id = TOK_IM_END;
    out_info->think_open_id = TOK_THINK_OPEN;
    out_info->think_close_id = TOK_THINK_END;
    out_info->tool_call_open_id = TOK_CALL_OPEN;
    out_info->tool_call_close_id = TOK_CALL_END;
    out_info->tool_response_open_id = -1;
    out_info->tool_response_close_id = -1;
    out_info->ignore_merges = 1;
    out_info->has_chat_template = 1;
    out_info->control_token_count = 3;
    out_info->user_defined_token_count = 4;
    snprintf(out_info->pre, sizeof(out_info->pre), "qwen4");
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_tok_encode(
    const StrataTokenizer* tok, const char* text, size_t text_len, uint32_t flags,
    int32_t* out_ids, size_t out_cap, size_t* out_n)
{
    if (!tok || !out_n) return STRATA_ERR_INVALID_ARG;
    int parse_special = (flags & STRATA_TOK_PARSE_SPECIAL) != 0u;
    size_t count = 0;
    size_t i = 0;
    while (i < text_len) {
        int matched = -1;
        size_t mlen = 0;
        for (int s = 0; s < 7; ++s) {
            if (s < 3 && !parse_special) continue; /* type 3 CONTROL requires parse_special */
            size_t sl = strlen(SPECIAL_STRS[s]);
            if (i + sl <= text_len && memcmp(text + i, SPECIAL_STRS[s], sl) == 0) {
                matched = 256 + s;
                mlen = sl;
                break;
            }
        }
        int32_t tid = (matched >= 0) ? matched : (int32_t)(unsigned char)text[i];
        if (out_ids && count < out_cap) out_ids[count] = tid;
        count++;
        i += (matched >= 0) ? mlen : 1u;
    }
    *out_n = count;
    if (out_ids && count > out_cap) return STRATA_ERR_BUFFER_TOO_SMALL;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_tok_decode(
    const StrataTokenizer* tok, const int32_t* ids, size_t n_ids,
    char* out_buf, size_t out_cap, size_t* out_len)
{
    if (!tok || !out_len) return STRATA_ERR_INVALID_ARG;
    size_t total = 0;
    for (size_t i = 0; i < n_ids; ++i) {
        const char *p = NULL;
        size_t l = 0;
        if (strata_tok_piece(tok, ids[i], &p, &l) != STRATA_OK) return STRATA_ERR_INVALID_ARG;
        if (out_buf && total + l <= out_cap) memcpy(out_buf + total, p, l);
        total += l;
    }
    *out_len = total;
    if (out_buf && total > out_cap) return STRATA_ERR_BUFFER_TOO_SMALL;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_tok_piece(const StrataTokenizer* tok, int32_t id, const char** out_ptr, size_t* out_len) {
    if (!tok || id < 0 || id >= MOCK_VOCAB_SZ) return STRATA_ERR_INVALID_ARG;
    if (id < 256) {
        if (out_ptr) *out_ptr = tok->byte_pieces[id];
        if (out_len) *out_len = 1;
    } else {
        const char *s = SPECIAL_STRS[id - 256];
        if (out_ptr) *out_ptr = s;
        if (out_len) *out_len = strlen(s);
    }
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_tok_piece_type(const StrataTokenizer* tok, int32_t id) {
    (void)tok;
    if (id < 0 || id >= MOCK_VOCAB_SZ) return -1;
    if (id < 256) return 1;
    return (id < 259) ? 3 : 4;
}

STRATA_CAPI_EXPORT int32_t strata_tok_id_of(const StrataTokenizer* tok, const char* token_str, size_t len) {
    (void)tok;
    if (!token_str) return -1;
    for (int s = 0; s < 7; ++s) {
        if (strlen(SPECIAL_STRS[s]) == len && memcmp(token_str, SPECIAL_STRS[s], len) == 0) return 256 + s;
    }
    if (len == 1) return (int32_t)(unsigned char)token_str[0];
    return -1;
}

STRATA_CAPI_EXPORT int32_t strata_tok_chat_template(const StrataTokenizer* tok, char* out_buf, size_t out_cap, size_t* out_len) {
    (void)tok;
    const char *tpl = "Reasoning effort is set to {{ reasoning_effort | default('high') }}.";
    size_t l = strlen(tpl);
    if (out_len) *out_len = l;
    if (out_buf && l <= out_cap) memcpy(out_buf, tpl, l);
    return (out_buf && l > out_cap) ? STRATA_ERR_BUFFER_TOO_SMALL : STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_engine_open(const StrataOpenOpts* opts, StrataEngine** out_eng) {
    (void)opts;
    if (!out_eng) return STRATA_ERR_INVALID_ARG;
    StrataEngine *e = (StrataEngine *)calloc(1, sizeof(StrataEngine));
    if (!e) return STRATA_ERR_OOM;
    e->vram_reserve_mib = 1024;
    fprintf(stderr, "strata serve: mock engine loaded (ctx=524288, drafter=dflash2, kv=int8)\n");
    fflush(stderr);
    *out_eng = e;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT void strata_engine_close(StrataEngine* eng) { free(eng); }

STRATA_CAPI_EXPORT int32_t strata_engine_info(const StrataEngine* eng, StrataEngineInfo* out_info) {
    if (!eng || !out_info) return STRATA_ERR_INVALID_ARG;
    memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = (uint32_t)sizeof(StrataEngineInfo);
    out_info->flags = 1u | 2u | 4u | 8u | 16u;
    out_info->max_context = 524288;
    out_info->kv_resident = 32768;
    out_info->expert_slots = 1850;
    out_info->experts_total = 10240;
    out_info->expert_cache_mib = 4096;
    out_info->vram_free_mib = eng->vram_reserve_mib;
    out_info->arena_mib = 18432;
    out_info->spec = 8;
    out_info->lookup = 64;
    out_info->batch_slots = 1;
    snprintf(out_info->kv_format, sizeof(out_info->kv_format), "int8");
    snprintf(out_info->drafter_kind, sizeof(out_info->drafter_kind), "dflash2");
    snprintf(out_info->engine_version, sizeof(out_info->engine_version), "0.1.89-relic-mock");
    return STRATA_OK;
}

static int prompt_contains(const int32_t *ids, int64_t n, const char *needle) {
    size_t nl = strlen(needle);
    if (nl == 0 || (int64_t)nl > n) return 0;
    for (int64_t i = 0; i + (int64_t)nl <= n; ++i) {
        int ok = 1;
        for (size_t j = 0; j < nl; ++j) {
            if (ids[i + (int64_t)j] != (int32_t)(unsigned char)needle[j]) { ok = 0; break; }
        }
        if (ok) return 1;
    }
    return 0;
}

static void push_str_toks(int32_t *dst, int *len, int cap, const char *s) {
    while (*s && *len < cap) dst[(*len)++] = (int32_t)(unsigned char)*s++;
}

STRATA_CAPI_EXPORT int32_t strata_engine_generate(
    StrataEngine* eng, const StrataGenRequest* req,
    StrataTokenCb token_cb, StrataMaskCb mask_cb, void* user_data, StrataGenResult* out_res)
{
    if (!eng || !req || !out_res) return STRATA_ERR_INVALID_ARG;
    memset(out_res, 0, sizeof(*out_res));
    out_res->struct_size = (uint32_t)sizeof(StrataGenResult);
    eng->cancel_flag = 0;
    eng->last_prompt_len = req->prompt_len;

    /* Match strata generate.cpp:27759 CTX_SLACK=8 check so unlimited max_tokens regressions are caught! */
    const int64_t mock_max_ctx = 524288;
    if (req->prompt_len < 0 || req->max_new < 0 || req->prompt_len > mock_max_ctx - 8 ||
        (int64_t)req->max_new > mock_max_ctx - 8 - req->prompt_len) {
        out_res->finish_code = STRATA_FINISH_ERROR;
        snprintf(out_res->error_msg, sizeof(out_res->error_msg),
                 "prompt (%lld tokens) + max_new (%d) exceeds the context (%lld)",
                 (long long)req->prompt_len, req->max_new, (long long)mock_max_ctx);
        return STRATA_ERR_INVALID_ARG;
    }

    for (int32_t i = 0; i < req->n_biases; ++i) {
        if (req->biases[i].bias < -100.0f || req->biases[i].bias > 100.0f) {
            out_res->finish_code = STRATA_FINISH_ERROR;
            snprintf(out_res->error_msg, sizeof(out_res->error_msg), "bias out of range");
            return STRATA_ERR_INVALID_ARG;
        }
    }

    int32_t seq[512];
    int seq_n = 0;
    int slow = prompt_contains(req->prompt_tokens, req->prompt_len, "mock_slow");
    int has_mask = (req->flags & STRATA_GEN_MASK) != 0u && mask_cb != NULL;
    int think_off = prompt_contains(req->prompt_tokens, req->prompt_len, "Reasoning effort is set to off.");

    if (has_mask) {
        if (!think_off) {
            push_str_toks(seq, &seq_n, 512, "Planning JSON.");
            seq[seq_n++] = TOK_THINK_END;
        }
        push_str_toks(seq, &seq_n, 512, "{\"ok\":true,\"engine\":\"strata-blood\"}");
        seq[seq_n++] = TOK_IM_END;
    } else if (prompt_contains(req->prompt_tokens, req->prompt_len, "mock_tool")) {
        if (!think_off) {
            push_str_toks(seq, &seq_n, 512, "Need to call read.");
            seq[seq_n++] = TOK_THINK_END;
        }
        seq[seq_n++] = TOK_CALL_OPEN;
        push_str_toks(seq, &seq_n, 512, "\n<function=read>\n<parameter=path>\nREADME.md\n</parameter>\n</function>\n");
        seq[seq_n++] = TOK_CALL_END;
        seq[seq_n++] = TOK_IM_END;
    } else if (prompt_contains(req->prompt_tokens, req->prompt_len, "mock_stop")) {
        if (!think_off) seq[seq_n++] = TOK_THINK_END;
        push_str_toks(seq, &seq_n, 512, "Hello world STOP_HERE ignored tail");
        seq[seq_n++] = TOK_IM_END;
    } else if (prompt_contains(req->prompt_tokens, req->prompt_len, "mock_literal_tags")) {
        if (!think_off) {
            push_str_toks(seq, &seq_n, 512, "Thinking with literal </think> text");
            seq[seq_n++] = TOK_THINK_END;
        }
        push_str_toks(seq, &seq_n, 512, "Prose mentioning <tool_call> safely.");
        seq[seq_n++] = TOK_IM_END;
    } else {
        if (!think_off) {
            push_str_toks(seq, &seq_n, 512, "Mock thinking.");
            seq[seq_n++] = TOK_THINK_END;
        }
        push_str_toks(seq, &seq_n, 512, "Hello from mock strata_capi!");
        seq[seq_n++] = TOK_IM_END;
    }

    int max_new = req->max_new > 0 ? req->max_new : 512;
    int produced = 0;
    int cancelled = 0;
    int pos = 0;
    int mask_words = (MOCK_VOCAB_SZ + 31) / 32;
    uint32_t mask_buf[64 * 16];

    while (pos < seq_n && produced < max_new) {
        if (eng->cancel_flag || (req->cancel_flag && *req->cancel_flag)) { cancelled = 1; break; }
        if (slow) sleep_ms(15);

        int win = seq_n - pos;
        if (win > 4) win = 4;
        if (produced + win > max_new) win = max_new - produced;

        if (has_mask) {
            int32_t out_rows = 0;
            int32_t cut_ids[16];
            int32_t n_cut = 0;
            int32_t mrc = mask_cb(seq + pos, win, 8, mask_words, mask_buf, &out_rows, cut_ids, 16, &n_cut, user_data);
            if (mrc != 0) { cancelled = 1; break; }
            if (out_rows == 0 && n_cut > 0) {
                /* Free window with cut token (e.g. </think>): cut window right after cut token! */
                for (int k = 0; k < win; ++k) {
                    int hit_cut = 0;
                    for (int c = 0; c < n_cut; ++c) {
                        if (seq[pos + k] == cut_ids[c]) { hit_cut = 1; break; }
                    }
                    if (hit_cut) { win = k + 1; break; }
                }
            } else if (out_rows > 0) {
                /* Masked window: verify every emitted token's bit is set in its row bitmask! */
                if (win > out_rows) win = out_rows;
                for (int k = 0; k < win; ++k) {
                    int32_t tid = seq[pos + k];
                    uint32_t w = mask_buf[k * mask_words + (tid / 32)];
                    if (((w >> (tid & 31)) & 1u) == 0u) {
                        out_res->finish_code = STRATA_FINISH_ERROR;
                        snprintf(out_res->error_msg, sizeof(out_res->error_msg),
                                 "grammar bitmask rejected token %d at row %d", tid, k);
                        return STRATA_ERR_INTERNAL;
                    }
                }
            }
        }

        StrataTokenLogprob lps[4];
        const StrataTokenLogprob *lp_ptr = NULL;
        if (req->logprobs >= 0) {
            for (int k = 0; k < win; ++k) {
                memset(&lps[k], 0, sizeof(lps[k]));
                lps[k].token_id = seq[pos + k];
                lps[k].logprob = -0.1f;
                int nt = req->logprobs > 2 ? 2 : req->logprobs;
                lps[k].n_top = nt;
                for (int t = 0; t < nt; ++t) {
                    lps[k].top_ids[t] = (t == 0) ? seq[pos + k] : (int32_t)' ';
                    lps[k].top_logprobs[t] = (t == 0) ? -0.1f : -2.5f;
                }
            }
            lp_ptr = lps;
        }

        if (token_cb) {
            if (token_cb(seq + pos, win, lp_ptr, user_data) != 0) { cancelled = 1; break; }
        }
        pos += win;
        produced += win;
    }

    out_res->prompt_n = req->prompt_len;
    out_res->reused_n = req->prompt_len > 16 ? 16 : 0;
    out_res->prompt_read_n = req->prompt_len - out_res->reused_n;
    out_res->produced_n = produced;
    out_res->prompt_ms = 2.5;
    out_res->decode_ms = (double)produced * 4.0;
    out_res->draft_offered = produced;
    out_res->draft_accepted = produced;
    out_res->expert_hits = 180;
    out_res->expert_lookups = 200;
    out_res->finish_code = cancelled ? STRATA_FINISH_CANCEL : (produced >= max_new && pos < seq_n ? STRATA_FINISH_LENGTH : STRATA_FINISH_STOP);
    snprintf(out_res->finish_reason, sizeof(out_res->finish_reason), "%s",
             cancelled ? "stop" : (out_res->finish_code == STRATA_FINISH_LENGTH ? "length" : "stop"));
    return STRATA_OK;
}

STRATA_CAPI_EXPORT void strata_engine_cancel(StrataEngine* eng) {
    if (eng) eng->cancel_flag = 1;
}

STRATA_CAPI_EXPORT int32_t strata_engine_vram(StrataEngine* eng, int64_t reserve_mib, int32_t device_index, StrataVramResult* out_vram) {
    (void)device_index;
    if (!eng || !out_vram) return STRATA_ERR_INVALID_ARG;
    memset(out_vram, 0, sizeof(*out_vram));
    out_vram->struct_size = (uint32_t)sizeof(StrataVramResult);
    eng->vram_reserve_mib = (reserve_mib < 0) ? 1024 : reserve_mib;
    out_vram->ok = 1;
    out_vram->reserve_mib = eng->vram_reserve_mib;
    out_vram->expert_slots = 1500;
    out_vram->expert_slots_full = 1850;
    out_vram->expert_cache_mib = 3300;
    out_vram->expert_cache_full_mib = 4096;
    out_vram->vram_free_mib = eng->vram_reserve_mib;
    out_vram->prompt_chunk = 4096;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_engine_save_slot(StrataEngine* eng, const char* path, StrataSlotResult* out_res) {
    (void)path;
    if (!eng || !out_res) return STRATA_ERR_INVALID_ARG;
    memset(out_res, 0, sizeof(*out_res));
    out_res->struct_size = (uint32_t)sizeof(StrataSlotResult);
    out_res->ok = 1;
    out_res->tokens = eng->last_prompt_len > 0 ? eng->last_prompt_len : 64;
    out_res->bytes = 131072;
    out_res->elapsed_ms = 3.2;
    return STRATA_OK;
}

STRATA_CAPI_EXPORT int32_t strata_engine_restore_slot(StrataEngine* eng, const char* path, StrataSlotResult* out_res) {
    (void)path;
    if (!eng || !out_res) return STRATA_ERR_INVALID_ARG;
    memset(out_res, 0, sizeof(*out_res));
    out_res->struct_size = (uint32_t)sizeof(StrataSlotResult);
    out_res->ok = 1;
    out_res->tokens = 64;
    out_res->bytes = 131072;
    out_res->elapsed_ms = 2.1;
    return STRATA_OK;
}
