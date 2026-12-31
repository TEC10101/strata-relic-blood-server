/*
 * c_src/strata_dl.c - Native platform loader, NVML/OS hardware telemetry, and
 * zero-copy threaded generation bridge for strata-relic-blood.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <intrin.h>
#define STRATA_HAS_CPUID 1
#endif
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

/* ---- ABI mirror constants (must match include/strata/capi/strata_capi.h) ---- */
#define STRATA_LOGPROB_MAX_TOP 20
#define STRATA_MAX_WINDOW_TOKS 64
#define STRATA_RING_CAP        128
#define STRATA_CUT_CAP         16

typedef struct StrataOpenOptsC {
    uint32_t           struct_size;
    int32_t            argc;
    const char* const* argv;
    int32_t            n_env;
    int32_t            ready_timeout_ms;
    const char* const* env_keys;
    const char* const* env_vals;
    const char*        log_path;
} StrataOpenOptsC;

typedef struct StrataLogitBiasC {
    int32_t token_id;
    float   bias;
} StrataLogitBiasC;

typedef struct StrataTokenLogprobC {
    int32_t token_id;
    float   logprob;
    int32_t n_top;
    int32_t reserved0;
    int32_t top_ids[STRATA_LOGPROB_MAX_TOP];
    float   top_logprobs[STRATA_LOGPROB_MAX_TOP];
} StrataTokenLogprobC;

typedef struct StrataGenRequestC {
    uint32_t               struct_size;
    uint32_t               flags;
    const int32_t*         prompt_tokens;
    int64_t                prompt_len;
    int32_t                max_new;
    int32_t                top_k;
    float                  temperature;
    float                  top_p;
    float                  min_p;
    float                  penalty_repeat;
    float                  penalty_freq;
    float                  penalty_present;
    int32_t                penalty_last_n;
    int32_t                logprobs;
    int64_t                pen_from;
    uint64_t               seed;
    int64_t                pin_prefix;
    int64_t                hold_tokens;
    int32_t                hold_token_id;
    int32_t                n_biases;
    const StrataLogitBiasC* biases;
    int32_t                n_allowed;
    int32_t                reserved0;
    const int32_t*         allowed_tokens;
    const char*            draft_override;
    const volatile int32_t* cancel_flag;
} StrataGenRequestC;

typedef struct StrataGenResultC {
    uint32_t struct_size;
    int32_t  finish_code;
    int64_t  produced_n;
    int64_t  prompt_n;
    int64_t  reused_n;
    int64_t  prompt_read_n;
    double   prompt_ms;
    double   decode_ms;
    int64_t  draft_accepted;
    int64_t  draft_offered;
    int64_t  expert_hits;
    int64_t  expert_lookups;
    int64_t  ram_reads;
    int64_t  file_reads;
    double   file_read_mb;
    int64_t  offloaded;
    int64_t  chunk;
    int64_t  experts_streamed;
    char     finish_reason[32];
    char     error_msg[256];
} StrataGenResultC;

typedef int32_t (*StrataTokenCbC)(
    const int32_t*             tokens,
    int32_t                    n_tokens,
    const StrataTokenLogprobC* logprobs,
    void*                      user_data);

typedef int32_t (*StrataMaskCbC)(
    const int32_t* draft_tokens,
    int32_t        n_drafts,
    int32_t        max_rows,
    int32_t        mask_words,
    uint32_t*      out_words,
    int32_t*       out_rows,
    int32_t*       out_cut_ids,
    int32_t        cut_cap,
    int32_t*       out_n_cut,
    void*          user_data);

typedef int32_t (*FnStrataEngineOpen)(const StrataOpenOptsC*, void**);
typedef int32_t (*FnStrataEngineGenerate)(
    void*, const StrataGenRequestC*, StrataTokenCbC, StrataMaskCbC, void*, StrataGenResultC*);
typedef void (*FnStrataEngineCancel)(void*);

/* ---- Dynamic Library Loader & Memory Helpers ---- */

uint64_t strata_dl_open(const char *path) {
    if (!path) return 0u;
#ifdef _WIN32
    HMODULE mod = LoadLibraryA(path);
    return (uint64_t)(uintptr_t)mod;
#else
    void *mod = dlopen(path, RTLD_LAZY);
    return (uint64_t)(uintptr_t)mod;
#endif
}

uint64_t strata_dl_sym(uint64_t handle, const char *symbol) {
    if (!handle || !symbol) return 0u;
#ifdef _WIN32
    FARPROC proc = GetProcAddress((HMODULE)(uintptr_t)handle, symbol);
    return (uint64_t)(uintptr_t)proc;
#else
    void *proc = dlsym((void *)(uintptr_t)handle, symbol);
    return (uint64_t)(uintptr_t)proc;
#endif
}

int32_t strata_dl_close(uint64_t handle) {
    if (!handle) return 0;
#ifdef _WIN32
    return FreeLibrary((HMODULE)(uintptr_t)handle) ? 0 : -1;
#else
    return dlclose((void *)(uintptr_t)handle);
#endif
}

int32_t strata_dl_add_dll_dir(const char *dir) {
    if (!dir) return -1;
#ifdef _WIN32
    return SetDllDirectoryA(dir) ? 0 : -1;
#else
    (void)dir;
    return 0;
#endif
}

uint64_t strata_dl_rss_bytes(void) {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return (uint64_t)pmc.WorkingSetSize;
    }
    return 0u;
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
#ifdef __APPLE__
        return (uint64_t)ru.ru_maxrss;
#else
        return (uint64_t)ru.ru_maxrss * 1024u;
#endif
    }
    return 0u;
#endif
}

uint64_t strata_dl_copy_cstr(uint64_t ptr, uint8_t *dst, uint64_t dst_cap) {
    if (!ptr || !dst || dst_cap == 0u) return 0u;
    const char *s = (const char *)(uintptr_t)ptr;
    size_t n = strlen(s);
    if (n > (size_t)dst_cap) n = (size_t)dst_cap;
    if (n > 0u) memcpy(dst, s, n);
    return (uint64_t)n;
}

uint64_t strata_dl_copy_mem(uint64_t ptr, uint8_t *dst, uint64_t len) {
    if (!ptr || !dst || len == 0u) return 0u;
    memcpy(dst, (const void *)(uintptr_t)ptr, (size_t)len);
    return len;
}

int32_t strata_dl_file_stat(const char *path, uint64_t *out_size, double *out_mtime_sec) {
    if (!path) return -1;
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(path, &st) != 0) return -1;
    if (out_size) *out_size = st.st_size >= 0 ? (uint64_t)st.st_size : 0u;
    if (out_mtime_sec) *out_mtime_sec = (double)st.st_mtime;
    return 0;
#else
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (out_size) *out_size = st.st_size >= 0 ? (uint64_t)st.st_size : 0u;
    if (out_mtime_sec) *out_mtime_sec = (double)st.st_mtime;
    return 0;
#endif
}

/* ---- C String Vector Builder (for StrataOpenOpts argv/env) ---- */

typedef struct StrataStrVec {
    char **items;
    size_t len;
    size_t cap;
} StrataStrVec;

uint64_t strata_dl_strvec_new(void) {
    StrataStrVec *v = (StrataStrVec *)calloc(1, sizeof(StrataStrVec));
    return (uint64_t)(uintptr_t)v;
}

int32_t strata_dl_strvec_push(uint64_t h, const char *s) {
    StrataStrVec *v = (StrataStrVec *)(uintptr_t)h;
    if (!v || !s) return -1;
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 16;
        char **ni = (char **)realloc(v->items, ncap * sizeof(char *));
        if (!ni) return -1;
        v->items = ni;
        v->cap = ncap;
    }
    size_t slen = strlen(s);
    char *copy = (char *)malloc(slen + 1);
    if (!copy) return -1;
    memcpy(copy, s, slen + 1);
    v->items[v->len++] = copy;
    return 0;
}

void strata_dl_strvec_free(uint64_t h) {
    StrataStrVec *v = (StrataStrVec *)(uintptr_t)h;
    if (!v) return;
    for (size_t i = 0; i < v->len; ++i) free(v->items[i]);
    free(v->items);
    free(v);
}

int32_t strata_dl_engine_open_ex(
    uint64_t    fn_open_ptr,
    uint64_t    argv_h,
    uint64_t    envk_h,
    uint64_t    envv_h,
    int32_t     ready_timeout_ms,
    const char *log_path,
    uint64_t   *out_eng)
{
    if (!fn_open_ptr || !out_eng) return -1;
    *out_eng = 0u;
    StrataStrVec *av = (StrataStrVec *)(uintptr_t)argv_h;
    StrataStrVec *ek = (StrataStrVec *)(uintptr_t)envk_h;
    StrataStrVec *ev = (StrataStrVec *)(uintptr_t)envv_h;

    StrataOpenOptsC opts;
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(StrataOpenOptsC);
    opts.argc = av ? (int32_t)av->len : 0;
    opts.argv = av ? (const char *const *)av->items : NULL;
    int32_t n_env = 0;
    if (ek && ev) {
        n_env = (int32_t)(ek->len < ev->len ? ek->len : ev->len);
    }
    opts.n_env = n_env;
    opts.ready_timeout_ms = ready_timeout_ms;
    opts.env_keys = (n_env > 0 && ek) ? (const char *const *)ek->items : NULL;
    opts.env_vals = (n_env > 0 && ev) ? (const char *const *)ev->items : NULL;
    opts.log_path = (log_path && log_path[0]) ? log_path : NULL;

    FnStrataEngineOpen fn = (FnStrataEngineOpen)(uintptr_t)fn_open_ptr;
    void *eng = NULL;
    int32_t rc = fn(&opts, &eng);
    if (rc == 0) *out_eng = (uint64_t)(uintptr_t)eng;
    return rc;
}

/* ---- Live NVML + OS Hardware Telemetry (zero Python, zero allocs) ---- */

typedef struct StrataHwSample {
    uint32_t gpu_ok;
    uint32_t gpu_index;
    uint32_t gpu_util;
    uint32_t gpu_temp;
    uint32_t gpu_power_mw;
    uint32_t gpu_power_lim_mw;
    uint32_t gpu_sm_clock;
    uint32_t gpu_mem_clock;
    uint32_t pcie_gen;
    uint32_t pcie_gen_max;
    uint32_t pcie_width;
    uint32_t pcie_width_max;
    uint32_t pcie_rx_kb;
    uint32_t pcie_tx_kb;
    uint32_t cuda_ver_raw;
    uint32_t cpu_pct_x10;
    uint32_t cpu_threads;
    uint32_t disk_read_kb_s;
    uint32_t disk_write_kb_s;
    uint32_t reserved0;
    uint64_t gpu_mem_used;
    uint64_t gpu_mem_total;
    uint64_t ram_used;
    uint64_t ram_total;
    char     gpu_name[96];
    char     gpu_bus[32];
    char     driver_ver[64];
    char     cpu_name[96];
} StrataHwSample;

#ifdef _WIN32
typedef struct NvmlUtil { unsigned int gpu; unsigned int memory; } NvmlUtil;
typedef struct NvmlMem { unsigned long long total; unsigned long long free; unsigned long long used; } NvmlMem;
typedef struct NvmlMemV2 { unsigned int version; unsigned long long total; unsigned long long reserved; unsigned long long free; unsigned long long used; } NvmlMemV2;
typedef struct NvmlPci { char bus_id_legacy[16]; unsigned int domain; unsigned int bus; unsigned int device; unsigned int pci_device_id; unsigned int pci_subsystem_id; char bus_id[32]; } NvmlPci;

typedef int (*fn_nvml_init_t)(void);
typedef int (*fn_nvml_get_handle_t)(unsigned int, void **);
typedef int (*fn_nvml_get_name_t)(void *, char *, unsigned int);
typedef int (*fn_nvml_get_str_t)(char *, unsigned int);
typedef int (*fn_nvml_get_int_t)(int *);
typedef int (*fn_nvml_get_pci_t)(void *, NvmlPci *);
typedef int (*fn_nvml_get_util_t)(void *, NvmlUtil *);
typedef int (*fn_nvml_get_mem_t)(void *, NvmlMem *);
typedef int (*fn_nvml_get_mem_v2_t)(void *, NvmlMemV2 *);
typedef int (*fn_nvml_get_temp_t)(void *, unsigned int, unsigned int *);
typedef int (*fn_nvml_get_uint_t)(void *, unsigned int *);
typedef int (*fn_nvml_get_uarg_uint_t)(void *, unsigned int, unsigned int *);

typedef struct NvmlState {
    int inited;
    int ok;
    void *dev;
    fn_nvml_get_util_t get_util;
    fn_nvml_get_mem_t get_mem;
    fn_nvml_get_mem_v2_t get_mem_v2;
    fn_nvml_get_temp_t get_temp;
    fn_nvml_get_uint_t get_power;
    fn_nvml_get_uint_t get_power_lim;
    fn_nvml_get_uint_t get_pcie_gen;
    fn_nvml_get_uint_t get_pcie_gen_max;
    fn_nvml_get_uint_t get_pcie_width;
    fn_nvml_get_uint_t get_pcie_width_max;
    fn_nvml_get_uarg_uint_t get_pcie_tput;
    fn_nvml_get_uarg_uint_t get_clock;
    uint32_t cuda_ver_raw;
    char gpu_name[96];
    char gpu_bus[32];
    char driver_ver[64];
    char cpu_name[96];
    uint32_t cpu_threads;
    uint64_t prev_idle;
    uint64_t prev_total;
    int has_cpu_prev;
    uint64_t prev_io_read;
    uint64_t prev_io_write;
    uint64_t prev_io_ms;
    int has_io_prev;
} NvmlState;

static NvmlState g_hw;

static void trim_leading_spaces(char *dst, size_t cap, const char *src) {
    while (*src == ' ' || *src == '\t') src++;
    size_t n = strlen(src);
    while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == '\t' || src[n - 1] == '\r' || src[n - 1] == '\n')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void init_cpu_static(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_hw.cpu_threads = (uint32_t)si.dwNumberOfProcessors;
#ifdef STRATA_HAS_CPUID
    int regs[4] = {0, 0, 0, 0};
    __cpuid(regs, (int)0x80000000u);
    unsigned int max_ext = (unsigned int)regs[0];
    if (max_ext >= 0x80000004u) {
        char brand[64];
        memset(brand, 0, sizeof(brand));
        for (unsigned int i = 0; i < 3; ++i) {
            int b[4] = {0, 0, 0, 0};
            __cpuid(b, (int)(0x80000002u + i));
            memcpy(brand + i * 16, b, 16);
        }
        brand[48] = '\0';
        trim_leading_spaces(g_hw.cpu_name, sizeof(g_hw.cpu_name), brand);
    }
#endif
}

static void init_nvml_once(void) {
    if (g_hw.inited) return;
    g_hw.inited = 1;
    init_cpu_static();

    char sys_nvml[MAX_PATH];
    HMODULE mod = NULL;
    UINT wlen = GetWindowsDirectoryA(sys_nvml, MAX_PATH - 20);
    if (wlen > 0 && wlen < MAX_PATH - 20) {
        snprintf(sys_nvml + wlen, sizeof(sys_nvml) - wlen, "\\System32\\nvml.dll");
        mod = LoadLibraryA(sys_nvml);
    }
    if (!mod) mod = LoadLibraryA("nvml.dll");
    if (!mod) return;

    fn_nvml_init_t init_fn = (fn_nvml_init_t)(uintptr_t)GetProcAddress(mod, "nvmlInit_v2");
    if (!init_fn) init_fn = (fn_nvml_init_t)(uintptr_t)GetProcAddress(mod, "nvmlInit");
    if (!init_fn || init_fn() != 0) return;

    fn_nvml_get_handle_t get_handle = (fn_nvml_get_handle_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetHandleByIndex_v2");
    if (!get_handle) get_handle = (fn_nvml_get_handle_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetHandleByIndex");
    if (!get_handle || get_handle(0u, &g_hw.dev) != 0 || !g_hw.dev) return;

    fn_nvml_get_name_t get_name = (fn_nvml_get_name_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetName");
    if (get_name) {
        char buf[96]; memset(buf, 0, sizeof(buf));
        if (get_name(g_hw.dev, buf, (unsigned int)sizeof(buf)) == 0)
            trim_leading_spaces(g_hw.gpu_name, sizeof(g_hw.gpu_name), buf);
    }
    fn_nvml_get_str_t get_drv = (fn_nvml_get_str_t)(uintptr_t)GetProcAddress(mod, "nvmlSystemGetDriverVersion");
    if (get_drv) {
        char buf[64]; memset(buf, 0, sizeof(buf));
        if (get_drv(buf, (unsigned int)sizeof(buf)) == 0)
            trim_leading_spaces(g_hw.driver_ver, sizeof(g_hw.driver_ver), buf);
    }
    fn_nvml_get_int_t get_cuda = (fn_nvml_get_int_t)(uintptr_t)GetProcAddress(mod, "nvmlSystemGetCudaDriverVersion_v2");
    if (!get_cuda) get_cuda = (fn_nvml_get_int_t)(uintptr_t)GetProcAddress(mod, "nvmlSystemGetCudaDriverVersion");
    if (get_cuda) {
        int cv = 0;
        if (get_cuda(&cv) == 0 && cv > 0) g_hw.cuda_ver_raw = (uint32_t)cv;
    }
    fn_nvml_get_pci_t get_pci = (fn_nvml_get_pci_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetPciInfo_v3");
    if (!get_pci) get_pci = (fn_nvml_get_pci_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetPciInfo");
    if (get_pci) {
        NvmlPci pci; memset(&pci, 0, sizeof(pci));
        if (get_pci(g_hw.dev, &pci) == 0)
            snprintf(g_hw.gpu_bus, sizeof(g_hw.gpu_bus), "%04x:%02x:%02x.0", pci.domain, pci.bus, pci.device);
    }
    g_hw.get_util = (fn_nvml_get_util_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetUtilizationRates");
    g_hw.get_mem_v2 = (fn_nvml_get_mem_v2_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetMemoryInfo_v2");
    g_hw.get_mem = (fn_nvml_get_mem_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetMemoryInfo");
    g_hw.get_temp = (fn_nvml_get_temp_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetTemperature");
    g_hw.get_power = (fn_nvml_get_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetPowerUsage");
    g_hw.get_power_lim = (fn_nvml_get_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetEnforcedPowerLimit");
    g_hw.get_pcie_gen = (fn_nvml_get_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetCurrPcieLinkGeneration");
    g_hw.get_pcie_gen_max = (fn_nvml_get_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetMaxPcieLinkGeneration");
    g_hw.get_pcie_width = (fn_nvml_get_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetCurrPcieLinkWidth");
    g_hw.get_pcie_width_max = (fn_nvml_get_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetMaxPcieLinkWidth");
    g_hw.get_pcie_tput = (fn_nvml_get_uarg_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetPcieThroughput");
    g_hw.get_clock = (fn_nvml_get_uarg_uint_t)(uintptr_t)GetProcAddress(mod, "nvmlDeviceGetClockInfo");
    g_hw.ok = 1;
}

static uint64_t ft_to_u64(FILETIME ft) {
    return ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
}
#endif

static int32_t hw_collect_sample(StrataHwSample *out, int include_pcie_tput) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
#ifdef _WIN32
    init_nvml_once();
    out->cpu_threads = g_hw.cpu_threads;
    memcpy(out->cpu_name, g_hw.cpu_name, sizeof(out->cpu_name));

    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        out->ram_total = (uint64_t)ms.ullTotalPhys;
        out->ram_used = ms.ullTotalPhys >= ms.ullAvailPhys ? (uint64_t)(ms.ullTotalPhys - ms.ullAvailPhys) : 0u;
    }

    FILETIME ft_idle, ft_kern, ft_user;
    if (GetSystemTimes(&ft_idle, &ft_kern, &ft_user)) {
        uint64_t idle = ft_to_u64(ft_idle);
        uint64_t total = ft_to_u64(ft_kern) + ft_to_u64(ft_user);
        if (g_hw.has_cpu_prev && total > g_hw.prev_total) {
            uint64_t dt = total - g_hw.prev_total;
            uint64_t di = idle >= g_hw.prev_idle ? (idle - g_hw.prev_idle) : 0u;
            uint64_t busy = dt > di ? (dt - di) : 0u;
            uint64_t pct_x10 = (busy * 1000u) / dt;
            if (pct_x10 > 1000u) pct_x10 = 1000u;
            out->cpu_pct_x10 = (uint32_t)pct_x10;
        }
        g_hw.prev_idle = idle;
        g_hw.prev_total = total;
        g_hw.has_cpu_prev = 1;
    }

    IO_COUNTERS ioc;
    if (GetProcessIoCounters(GetCurrentProcess(), &ioc)) {
        uint64_t now_ms = (uint64_t)GetTickCount64();
        if (g_hw.has_io_prev && now_ms > g_hw.prev_io_ms) {
            uint64_t dt_ms = now_ms - g_hw.prev_io_ms;
            uint64_t dr = ioc.ReadTransferCount >= g_hw.prev_io_read ? (ioc.ReadTransferCount - g_hw.prev_io_read) : 0u;
            uint64_t dw = ioc.WriteTransferCount >= g_hw.prev_io_write ? (ioc.WriteTransferCount - g_hw.prev_io_write) : 0u;
            out->disk_read_kb_s = (uint32_t)((dr * 1000u) / (dt_ms * 1024u));
            out->disk_write_kb_s = (uint32_t)((dw * 1000u) / (dt_ms * 1024u));
        }
        g_hw.prev_io_read = (uint64_t)ioc.ReadTransferCount;
        g_hw.prev_io_write = (uint64_t)ioc.WriteTransferCount;
        g_hw.prev_io_ms = now_ms;
        g_hw.has_io_prev = 1;
    }

    if (g_hw.ok && g_hw.dev) {
        out->gpu_ok = 1u;
        out->gpu_index = 0u;
        out->cuda_ver_raw = g_hw.cuda_ver_raw;
        memcpy(out->gpu_name, g_hw.gpu_name, sizeof(out->gpu_name));
        memcpy(out->gpu_bus, g_hw.gpu_bus, sizeof(out->gpu_bus));
        memcpy(out->driver_ver, g_hw.driver_ver, sizeof(out->driver_ver));

        if (g_hw.get_util) {
            NvmlUtil u; memset(&u, 0, sizeof(u));
            if (g_hw.get_util(g_hw.dev, &u) == 0) out->gpu_util = (uint32_t)u.gpu;
        }
        int mem_ok = 0;
        if (g_hw.get_mem_v2) {
            NvmlMemV2 m2; memset(&m2, 0, sizeof(m2));
            m2.version = (unsigned int)sizeof(NvmlMemV2) | (2u << 24);
            if (g_hw.get_mem_v2(g_hw.dev, &m2) == 0) {
                out->gpu_mem_used = (uint64_t)m2.used;
                out->gpu_mem_total = (uint64_t)m2.total;
                mem_ok = 1;
            }
        }
        if (!mem_ok && g_hw.get_mem) {
            NvmlMem m; memset(&m, 0, sizeof(m));
            if (g_hw.get_mem(g_hw.dev, &m) == 0) {
                out->gpu_mem_used = (uint64_t)m.used;
                out->gpu_mem_total = (uint64_t)m.total;
            }
        }
        unsigned int v = 0u;
        if (g_hw.get_temp && g_hw.get_temp(g_hw.dev, 0u, &v) == 0) out->gpu_temp = (uint32_t)v;
        if (g_hw.get_power && g_hw.get_power(g_hw.dev, &v) == 0) out->gpu_power_mw = (uint32_t)v;
        if (g_hw.get_power_lim && g_hw.get_power_lim(g_hw.dev, &v) == 0) out->gpu_power_lim_mw = (uint32_t)v;
        if (g_hw.get_pcie_gen && g_hw.get_pcie_gen(g_hw.dev, &v) == 0) out->pcie_gen = (uint32_t)v;
        if (g_hw.get_pcie_gen_max && g_hw.get_pcie_gen_max(g_hw.dev, &v) == 0) out->pcie_gen_max = (uint32_t)v;
        if (g_hw.get_pcie_width && g_hw.get_pcie_width(g_hw.dev, &v) == 0) out->pcie_width = (uint32_t)v;
        if (g_hw.get_pcie_width_max && g_hw.get_pcie_width_max(g_hw.dev, &v) == 0) out->pcie_width_max = (uint32_t)v;
        /* nvmlDeviceGetPcieThroughput blocks 20ms per call: ONLY call on background daemon thread! */
        if (include_pcie_tput) {
            if (g_hw.get_pcie_tput && g_hw.get_pcie_tput(g_hw.dev, 1u, &v) == 0) out->pcie_rx_kb = (uint32_t)v;
            if (g_hw.get_pcie_tput && g_hw.get_pcie_tput(g_hw.dev, 0u, &v) == 0) out->pcie_tx_kb = (uint32_t)v;
        }
        if (g_hw.get_clock && g_hw.get_clock(g_hw.dev, 1u, &v) == 0) out->gpu_sm_clock = (uint32_t)v;
        if (g_hw.get_clock && g_hw.get_clock(g_hw.dev, 2u, &v) == 0) out->gpu_mem_clock = (uint32_t)v;
    }
#else
    (void)include_pcie_tput;
#endif
    return 0;
}

/* Async background NVML + OS sampler: eliminates 40ms/s HTTP event-loop freezes from PCIe throughput polling. */
static StrataHwSample g_hw_cached;
static volatile int g_hw_bg_started = 0;
#ifdef _WIN32
static SRWLOCK g_hw_cache_lock = SRWLOCK_INIT;
static DWORD WINAPI hw_bg_thread_main(LPVOID arg) {
    (void)arg;
    for (;;) {
        StrataHwSample tmp;
        hw_collect_sample(&tmp, 1);
        AcquireSRWLockExclusive(&g_hw_cache_lock);
        g_hw_cached = tmp;
        ReleaseSRWLockExclusive(&g_hw_cache_lock);
        Sleep(1000u);
    }
    return 0;
}
#else
static pthread_mutex_t g_hw_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static void *hw_bg_thread_main(void *arg) {
    (void)arg;
    for (;;) {
        StrataHwSample tmp;
        hw_collect_sample(&tmp, 1);
        pthread_mutex_lock(&g_hw_cache_lock);
        g_hw_cached = tmp;
        pthread_mutex_unlock(&g_hw_cache_lock);
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
    }
    return NULL;
}
#endif

int32_t strata_dl_hw_sample(StrataHwSample *out) {
    if (!out) return -1;
    if (!g_hw_bg_started) {
#ifdef _WIN32
        AcquireSRWLockExclusive(&g_hw_cache_lock);
        if (!g_hw_bg_started) {
            hw_collect_sample(&g_hw_cached, 0);
            HANDLE th = CreateThread(NULL, 0, hw_bg_thread_main, NULL, 0, NULL);
            if (th) CloseHandle(th);
            g_hw_bg_started = 1;
        }
        *out = g_hw_cached;
        ReleaseSRWLockExclusive(&g_hw_cache_lock);
#else
        pthread_mutex_lock(&g_hw_cache_lock);
        if (!g_hw_bg_started) {
            hw_collect_sample(&g_hw_cached, 0);
            pthread_t th;
            if (pthread_create(&th, NULL, hw_bg_thread_main, NULL) == 0) pthread_detach(th);
            g_hw_bg_started = 1;
        }
        *out = g_hw_cached;
        pthread_mutex_unlock(&g_hw_cache_lock);
#endif
        return 0;
    }
#ifdef _WIN32
    AcquireSRWLockShared(&g_hw_cache_lock);
    *out = g_hw_cached;
    ReleaseSRWLockShared(&g_hw_cache_lock);
#else
    pthread_mutex_lock(&g_hw_cache_lock);
    *out = g_hw_cached;
    pthread_mutex_unlock(&g_hw_cache_lock);
#endif
    return 0;
}

/* ---- Threaded Window-Batched Generation Runner with Optional Grammar Rendezvous ---- */

/* Poll return codes:
 *  0 = pending (still running, no window ready yet)
 *  1 = window of tokens ready
 *  2 = finished (StrataGenResult populated)
 *  3 = grammar mask requested (read draft_tokens, call strata_dl_gen_supply_mask)
 * -1 = error
 */
typedef struct StrataWindowSlot {
    int32_t             n_tokens;
    int32_t             has_lps;
    int32_t             tokens[STRATA_MAX_WINDOW_TOKS];
    StrataTokenLogprobC lps[STRATA_MAX_WINDOW_TOKS];
} StrataWindowSlot;

typedef struct StrataGenRunner {
    FnStrataEngineGenerate fn_generate;
    FnStrataEngineCancel   fn_cancel;
    void                  *eng;

#ifdef _WIN32
    SRWLOCK            lock;
    CONDITION_VARIABLE cv_worker;
    CONDITION_VARIABLE cv_host;
    HANDLE             thread;
#else
    pthread_mutex_t    lock;
    pthread_cond_t     cv_worker;
    pthread_cond_t     cv_host;
    pthread_t          thread;
#endif

    int shutdown;
    int waiter_stop;
    int active;        /* 1 while worker is executing a generation job */
    int done_ready;    /* 1 once generation returned and result is ready */
    volatile int32_t cancel_flag;
    uint64_t event_seq;
    uint64_t woken_seq;

    /* Owned copies of request inputs (reused across requests -> zero steady-state allocs) */
    StrataGenRequestC req;
    int32_t          *prompt_buf;
    size_t            prompt_cap;
    StrataLogitBiasC *bias_buf;
    size_t            bias_cap;
    int32_t          *allowed_buf;
    size_t            allowed_cap;
    char              draft_override_buf[64];
    int               use_mask_cb;

    /* Window ring buffer (worker pushes, Blood polls) */
    StrataWindowSlot *ring;
    size_t            ring_head;
    size_t            ring_tail;
    size_t            ring_count;

    /* Grammar mask rendezvous state */
    int       mask_req_pending;
    int       mask_reply_ready;
    int32_t   mask_drafts[STRATA_MAX_WINDOW_TOKS];
    int32_t   mask_n_drafts;
    int32_t   mask_max_rows;
    int32_t   mask_words;
    uint32_t *mask_out_words;      /* points into engine's out_words while worker waits */
    int32_t   mask_reply_rows;
    int32_t   mask_reply_cut[STRATA_CUT_CAP];
    int32_t   mask_reply_n_cut;
    int32_t   mask_reply_status;

    /* Final result */
    int32_t          gen_rc;
    StrataGenResultC result;
} StrataGenRunner;

static void runner_lock(StrataGenRunner *r) {
#ifdef _WIN32
    AcquireSRWLockExclusive(&r->lock);
#else
    pthread_mutex_lock(&r->lock);
#endif
}

static void runner_unlock(StrataGenRunner *r) {
#ifdef _WIN32
    ReleaseSRWLockExclusive(&r->lock);
#else
    pthread_mutex_unlock(&r->lock);
#endif
}

static void runner_wake_worker(StrataGenRunner *r) {
#ifdef _WIN32
    WakeAllConditionVariable(&r->cv_worker);
#else
    pthread_cond_broadcast(&r->cv_worker);
#endif
}

static void runner_wake_host(StrataGenRunner *r) {
#ifdef _WIN32
    WakeAllConditionVariable(&r->cv_host);
#else
    pthread_cond_broadcast(&r->cv_host);
#endif
}

static void runner_wait_worker(StrataGenRunner *r) {
#ifdef _WIN32
    SleepConditionVariableSRW(&r->cv_worker, &r->lock, INFINITE, 0);
#else
    pthread_cond_wait(&r->cv_worker, &r->lock);
#endif
}

static void runner_wait_host_ms(StrataGenRunner *r, uint32_t timeout_ms) {
#ifdef _WIN32
    SleepConditionVariableSRW(&r->cv_host, &r->lock, timeout_ms, 0);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000u;
    ts.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(&r->cv_host, &r->lock, &ts);
#endif
}

static int32_t runner_token_cb(
    const int32_t             *tokens,
    int32_t                    n_tokens,
    const StrataTokenLogprobC *logprobs,
    void                      *user_data)
{
    StrataGenRunner *r = (StrataGenRunner *)user_data;
    if (!r || n_tokens <= 0) return 0;
    if (r->cancel_flag) return 1;

    int32_t off = 0;
    while (off < n_tokens) {
        int32_t take = n_tokens - off;
        if (take > STRATA_MAX_WINDOW_TOKS) take = STRATA_MAX_WINDOW_TOKS;

        runner_lock(r);
        while (r->ring_count >= STRATA_RING_CAP && !r->cancel_flag && !r->shutdown) {
            runner_wait_worker(r);
        }
        if (r->cancel_flag || r->shutdown) {
            runner_unlock(r);
            return 1;
        }
        StrataWindowSlot *slot = &r->ring[r->ring_tail];
        slot->n_tokens = take;
        slot->has_lps = logprobs ? 1 : 0;
        memcpy(slot->tokens, tokens + off, (size_t)take * sizeof(int32_t));
        if (logprobs) {
            memcpy(slot->lps, logprobs + off, (size_t)take * sizeof(StrataTokenLogprobC));
        }
        r->ring_tail = (r->ring_tail + 1u) % STRATA_RING_CAP;
        r->ring_count += 1u;
        r->event_seq += 1u;
        runner_wake_host(r);
        runner_unlock(r);
        off += take;
    }
    return r->cancel_flag ? 1 : 0;
}

static int32_t runner_mask_cb(
    const int32_t *draft_tokens,
    int32_t        n_drafts,
    int32_t        max_rows,
    int32_t        mask_words,
    uint32_t      *out_words,
    int32_t       *out_rows,
    int32_t       *out_cut_ids,
    int32_t        cut_cap,
    int32_t       *out_n_cut,
    void          *user_data)
{
    StrataGenRunner *r = (StrataGenRunner *)user_data;
    if (!r || !out_rows) return -1;
    if (r->cancel_flag || r->shutdown) return 1;

    runner_lock(r);
    /* Wait for host to drain any earlier token windows first so host's grammar state is up-to-date! */
    while (r->ring_count > 0 && !r->cancel_flag && !r->shutdown) {
        runner_wait_worker(r);
    }
    if (r->cancel_flag || r->shutdown) {
        runner_unlock(r);
        return 1;
    }
    int32_t nd = n_drafts;
    if (nd < 0) nd = 0;
    if (nd > STRATA_MAX_WINDOW_TOKS) nd = STRATA_MAX_WINDOW_TOKS;
    if (nd > 0 && draft_tokens) {
        memcpy(r->mask_drafts, draft_tokens, (size_t)nd * sizeof(int32_t));
    }
    r->mask_n_drafts = nd;
    r->mask_max_rows = max_rows;
    r->mask_words = mask_words;
    r->mask_out_words = out_words;
    r->mask_reply_ready = 0;
    r->mask_reply_rows = 0;
    r->mask_reply_n_cut = 0;
    r->mask_reply_status = 0;
    r->mask_req_pending = 1;
    r->event_seq += 1u;
    runner_wake_host(r);

    while (!r->mask_reply_ready && !r->cancel_flag && !r->shutdown) {
        runner_wait_worker(r);
    }
    int32_t st = (r->cancel_flag || r->shutdown) ? 1 : r->mask_reply_status;
    if (st == 0) {
        *out_rows = r->mask_reply_rows;
        if (out_n_cut) {
            int32_t nc = r->mask_reply_n_cut;
            if (nc > cut_cap) nc = cut_cap;
            if (nc < 0) nc = 0;
            if (nc > 0 && out_cut_ids) {
                memcpy(out_cut_ids, r->mask_reply_cut, (size_t)nc * sizeof(int32_t));
            }
            *out_n_cut = nc;
        }
    }
    r->mask_req_pending = 0;
    r->mask_out_words = NULL;
    runner_unlock(r);
    return st;
}

#ifdef _WIN32
static DWORD WINAPI runner_worker_main(LPVOID arg)
#else
static void *runner_worker_main(void *arg)
#endif
{
    StrataGenRunner *r = (StrataGenRunner *)arg;
    for (;;) {
        runner_lock(r);
        while (!r->active && !r->shutdown) {
            runner_wait_worker(r);
        }
        if (r->shutdown) {
            runner_unlock(r);
            break;
        }
        void *eng = r->eng;
        StrataGenRequestC req = r->req;
        StrataMaskCbC mcb = r->use_mask_cb ? runner_mask_cb : NULL;
        runner_unlock(r);

        StrataGenResultC res;
        memset(&res, 0, sizeof(res));
        res.struct_size = (uint32_t)sizeof(StrataGenResultC);
        int32_t rc = r->fn_generate(eng, &req, runner_token_cb, mcb, r, &res);

        runner_lock(r);
        r->gen_rc = rc;
        r->result = res;
        r->done_ready = 1;
        r->active = 0;
        r->event_seq += 1u;
        runner_wake_host(r);
        runner_unlock(r);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

uint64_t strata_dl_gen_create(uint64_t fn_generate_ptr, uint64_t fn_cancel_ptr) {
    if (!fn_generate_ptr) return 0u;
    StrataGenRunner *r = (StrataGenRunner *)calloc(1, sizeof(StrataGenRunner));
    if (!r) return 0u;
    r->ring = (StrataWindowSlot *)calloc(STRATA_RING_CAP, sizeof(StrataWindowSlot));
    if (!r->ring) { free(r); return 0u; }
    r->fn_generate = (FnStrataEngineGenerate)(uintptr_t)fn_generate_ptr;
    r->fn_cancel = (FnStrataEngineCancel)(uintptr_t)fn_cancel_ptr;
#ifdef _WIN32
    InitializeSRWLock(&r->lock);
    InitializeConditionVariable(&r->cv_worker);
    InitializeConditionVariable(&r->cv_host);
    r->thread = CreateThread(NULL, 0, runner_worker_main, r, 0, NULL);
    if (!r->thread) { free(r->ring); free(r); return 0u; }
#else
    pthread_mutex_init(&r->lock, NULL);
    pthread_cond_init(&r->cv_worker, NULL);
    pthread_cond_init(&r->cv_host, NULL);
    if (pthread_create(&r->thread, NULL, runner_worker_main, r) != 0) {
        free(r->ring); free(r); return 0u;
    }
#endif
    return (uint64_t)(uintptr_t)r;
}

void strata_dl_gen_destroy(uint64_t runner_h) {
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return;
    runner_lock(r);
    r->cancel_flag = 1;
    r->shutdown = 1;
    r->waiter_stop = 1;
    if (r->active && r->fn_cancel && r->eng) {
        r->fn_cancel(r->eng);
    }
    runner_wake_worker(r);
    runner_wake_host(r);
    runner_unlock(r);
#ifdef _WIN32
    WaitForSingleObject(r->thread, INFINITE);
    CloseHandle(r->thread);
#else
    pthread_join(r->thread, NULL);
    pthread_cond_destroy(&r->cv_worker);
    pthread_cond_destroy(&r->cv_host);
    pthread_mutex_destroy(&r->lock);
#endif
    free(r->prompt_buf);
    free(r->bias_buf);
    free(r->allowed_buf);
    free(r->ring);
    free(r);
}

int32_t strata_dl_gen_start(
    uint64_t                 runner_h,
    uint64_t                 eng_ptr,
    const StrataGenRequestC *req,
    const int32_t           *prompt_tokens,
    int64_t                  prompt_len,
    const StrataLogitBiasC  *biases,
    int32_t                  n_biases,
    const int32_t           *allowed_tokens,
    int32_t                  n_allowed,
    const char              *draft_override,
    int32_t                  use_mask_cb)
{
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r || !eng_ptr || !req || !prompt_tokens || prompt_len <= 0) return -1;

    runner_lock(r);
    if (r->active) {
        runner_unlock(r);
        return -10; /* BUSY */
    }
    if ((size_t)prompt_len > r->prompt_cap) {
        int32_t *nb = (int32_t *)realloc(r->prompt_buf, (size_t)prompt_len * sizeof(int32_t));
        if (!nb) { runner_unlock(r); return -6; }
        r->prompt_buf = nb;
        r->prompt_cap = (size_t)prompt_len;
    }
    memcpy(r->prompt_buf, prompt_tokens, (size_t)prompt_len * sizeof(int32_t));

    if (n_biases > 0 && biases) {
        if ((size_t)n_biases > r->bias_cap) {
            StrataLogitBiasC *nb = (StrataLogitBiasC *)realloc(r->bias_buf, (size_t)n_biases * sizeof(StrataLogitBiasC));
            if (!nb) { runner_unlock(r); return -6; }
            r->bias_buf = nb;
            r->bias_cap = (size_t)n_biases;
        }
        memcpy(r->bias_buf, biases, (size_t)n_biases * sizeof(StrataLogitBiasC));
    } else {
        n_biases = 0;
    }

    if (n_allowed > 0 && allowed_tokens) {
        if ((size_t)n_allowed > r->allowed_cap) {
            int32_t *na = (int32_t *)realloc(r->allowed_buf, (size_t)n_allowed * sizeof(int32_t));
            if (!na) { runner_unlock(r); return -6; }
            r->allowed_buf = na;
            r->allowed_cap = (size_t)n_allowed;
        }
        memcpy(r->allowed_buf, allowed_tokens, (size_t)n_allowed * sizeof(int32_t));
    } else {
        n_allowed = 0;
    }

    r->draft_override_buf[0] = '\0';
    if (draft_override && draft_override[0]) {
        size_t dl = strlen(draft_override);
        if (dl >= sizeof(r->draft_override_buf)) dl = sizeof(r->draft_override_buf) - 1;
        memcpy(r->draft_override_buf, draft_override, dl);
        r->draft_override_buf[dl] = '\0';
    }

    r->eng = (void *)(uintptr_t)eng_ptr;
    r->req = *req;
    r->req.struct_size = (uint32_t)sizeof(StrataGenRequestC);
    r->req.prompt_tokens = r->prompt_buf;
    r->req.prompt_len = prompt_len;
    r->req.n_biases = n_biases;
    r->req.biases = n_biases > 0 ? r->bias_buf : NULL;
    r->req.n_allowed = n_allowed;
    r->req.allowed_tokens = n_allowed > 0 ? r->allowed_buf : NULL;
    r->req.draft_override = r->draft_override_buf[0] ? r->draft_override_buf : NULL;
    r->cancel_flag = 0;
    r->req.cancel_flag = &r->cancel_flag;
    r->use_mask_cb = use_mask_cb ? 1 : 0;

    r->ring_head = 0;
    r->ring_tail = 0;
    r->ring_count = 0;
    r->mask_req_pending = 0;
    r->mask_reply_ready = 0;
    r->done_ready = 0;
    r->gen_rc = 0;
    memset(&r->result, 0, sizeof(r->result));
    r->active = 1;
    runner_wake_worker(r);
    runner_unlock(r);
    return 0;
}

int32_t strata_dl_gen_poll(
    uint64_t             runner_h,
    uint32_t             wait_ms,
    int32_t             *out_tokens,
    StrataTokenLogprobC *out_lps,
    int32_t              max_tokens,
    int32_t             *out_n_tokens,
    int32_t             *out_has_lps,
    int32_t             *out_mask_meta, /* [n_drafts, max_rows, mask_words] */
    StrataGenResultC    *out_res)
{
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return -1;

    runner_lock(r);
    if (r->ring_count == 0 && !r->mask_req_pending && !r->done_ready && wait_ms > 0u) {
        runner_wait_host_ms(r, wait_ms);
    }

    if (r->ring_count > 0) {
        StrataWindowSlot *slot = &r->ring[r->ring_head];
        int32_t n = slot->n_tokens;
        if (n > max_tokens) n = max_tokens;
        if (n > 0 && out_tokens) {
            memcpy(out_tokens, slot->tokens, (size_t)n * sizeof(int32_t));
        }
        if (n > 0 && slot->has_lps && out_lps) {
            memcpy(out_lps, slot->lps, (size_t)n * sizeof(StrataTokenLogprobC));
        }
        if (out_n_tokens) *out_n_tokens = n;
        if (out_has_lps) *out_has_lps = slot->has_lps;
        r->ring_head = (r->ring_head + 1u) % STRATA_RING_CAP;
        r->ring_count -= 1u;
        runner_wake_worker(r);
        runner_unlock(r);
        return 1;
    }

    if (r->mask_req_pending) {
        int32_t nd = r->mask_n_drafts;
        if (nd > max_tokens) nd = max_tokens;
        if (nd > 0 && out_tokens) {
            memcpy(out_tokens, r->mask_drafts, (size_t)nd * sizeof(int32_t));
        }
        if (out_mask_meta) {
            out_mask_meta[0] = nd;
            out_mask_meta[1] = r->mask_max_rows;
            out_mask_meta[2] = r->mask_words;
        }
        runner_unlock(r);
        return 3;
    }

    if (r->done_ready) {
        if (out_res) *out_res = r->result;
        r->done_ready = 0;
        runner_unlock(r);
        return 2;
    }

    runner_unlock(r);
    return 0;
}

int32_t strata_dl_gen_supply_mask(
    uint64_t        runner_h,
    const uint32_t *words,
    int32_t         n_rows,
    const int32_t  *cut_ids,
    int32_t         n_cut,
    int32_t         status)
{
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return -1;

    runner_lock(r);
    if (!r->mask_req_pending) {
        runner_unlock(r);
        return -1;
    }
    if (status == 0 && n_rows > 0 && words && r->mask_out_words) {
        int32_t rows = n_rows > r->mask_max_rows ? r->mask_max_rows : n_rows;
        size_t total_words = (size_t)rows * (size_t)r->mask_words;
        memcpy(r->mask_out_words, words, total_words * sizeof(uint32_t));
        r->mask_reply_rows = rows;
    } else {
        r->mask_reply_rows = 0;
    }
    int32_t nc = n_cut;
    if (nc > STRATA_CUT_CAP) nc = STRATA_CUT_CAP;
    if (nc < 0) nc = 0;
    if (nc > 0 && cut_ids) {
        memcpy(r->mask_reply_cut, cut_ids, (size_t)nc * sizeof(int32_t));
    }
    r->mask_reply_n_cut = nc;
    r->mask_reply_status = status;
    r->mask_reply_ready = 1;
    runner_wake_worker(r);
    runner_unlock(r);
    return 0;
}

void strata_dl_gen_cancel(uint64_t runner_h) {
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return;
    runner_lock(r);
    r->cancel_flag = 1;
    if (r->active && r->fn_cancel && r->eng) {
        r->fn_cancel(r->eng);
    }
    runner_wake_worker(r);
    runner_wake_host(r);
    runner_unlock(r);
}

void strata_dl_gen_wait_idle(uint64_t runner_h) {
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return;
    runner_lock(r);
    while (r->active) {
        /* Drain ring so worker is never blocked on full ring */
        r->ring_head = 0;
        r->ring_tail = 0;
        r->ring_count = 0;
        r->cancel_flag = 1;
        runner_wake_worker(r);
        runner_wait_host_ms(r, 5u);
    }
    r->done_ready = 0;
    runner_unlock(r);
}

/* Blocks off the HTTP event loop until a new token window, grammar mask request, or completion arrives.
 * Returns: 1 = event ready (wake HTTP server), 0 = timeout, -1 = runner shutting down / waiter stopped. */
int32_t strata_dl_gen_wait_event(uint64_t runner_h, uint32_t timeout_ms) {
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return -1;
    runner_lock(r);
    if (!r->shutdown && !r->waiter_stop && r->event_seq == r->woken_seq) {
        runner_wait_host_ms(r, timeout_ms > 0u ? timeout_ms : 250u);
    }
    if (r->shutdown || r->waiter_stop) {
        runner_unlock(r);
        return -1;
    }
    int32_t ready = 0;
    if (r->event_seq != r->woken_seq) {
        r->woken_seq = r->event_seq;
        ready = 1;
    } else if (r->ring_count > 0 || r->mask_req_pending || r->done_ready) {
        ready = 1;
    }
    runner_unlock(r);
    return ready;
}

void strata_dl_gen_stop_waiter(uint64_t runner_h) {
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return;
    runner_lock(r);
    r->waiter_stop = 1;
    runner_wake_host(r);
    runner_unlock(r);
}

typedef struct StrataTeeCtx {
    int read_fd;
    int console_fd;
    int log_fd;
} StrataTeeCtx;

static volatile int g_stderr_tee_installed = 0;

#ifdef _WIN32
static DWORD WINAPI strata_stderr_tee_thread(LPVOID arg) {
    StrataTeeCtx *ctx = (StrataTeeCtx *)arg;
    char buf[4096];
    for (;;) {
        int n = _read(ctx->read_fd, buf, (unsigned int)sizeof(buf));
        if (n <= 0) break;
        (void)_write(ctx->console_fd, buf, (unsigned int)n);
        (void)_write(ctx->log_fd, buf, (unsigned int)n);
    }
    _close(ctx->read_fd);
    _close(ctx->console_fd);
    _close(ctx->log_fd);
    free(ctx);
    return 0;
}
#else
static void *strata_stderr_tee_thread(void *arg) {
    StrataTeeCtx *ctx = (StrataTeeCtx *)arg;
    char buf[4096];
    for (;;) {
        ssize_t n = read(ctx->read_fd, buf, sizeof(buf));
        if (n <= 0) break;
        (void)write(ctx->console_fd, buf, (size_t)n);
        (void)write(ctx->log_fd, buf, (size_t)n);
    }
    close(ctx->read_fd);
    close(ctx->console_fd);
    close(ctx->log_fd);
    free(ctx);
    return NULL;
}
#endif

/* Make stdout/stderr unbuffered and optionally tee stderr to BOTH the live console and log_path. */
int32_t strata_dl_enable_console_log(const char *log_path) {
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!log_path || !log_path[0]) return 0;
    if (g_stderr_tee_installed) return 0;
#ifdef _WIN32
    int log_fd = _open(log_path, _O_WRONLY | _O_CREAT | _O_APPEND | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (log_fd < 0) return -1;
    int orig_fd = _dup(2);
    int pfds[2] = {-1, -1};
    if (orig_fd < 0 || _pipe(pfds, 65536, _O_BINARY) != 0) {
        if (orig_fd >= 0) _close(orig_fd);
        _close(log_fd);
        return -1;
    }
    if (_dup2(pfds[1], 2) != 0) {
        _close(pfds[0]);
        _close(pfds[1]);
        _close(orig_fd);
        _close(log_fd);
        return -1;
    }
    _close(pfds[1]);
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(2));
    setvbuf(stderr, NULL, _IONBF, 0);
    StrataTeeCtx *ctx = (StrataTeeCtx *)malloc(sizeof(StrataTeeCtx));
    if (!ctx) return -1;
    ctx->read_fd = pfds[0];
    ctx->console_fd = orig_fd;
    ctx->log_fd = log_fd;
    HANDLE th = CreateThread(NULL, 0, strata_stderr_tee_thread, ctx, 0, NULL);
    if (th) CloseHandle(th);
    g_stderr_tee_installed = 1;
    return 0;
#else
    int log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (log_fd < 0) return -1;
    int orig_fd = dup(2);
    int pfds[2] = {-1, -1};
    if (orig_fd < 0 || pipe(pfds) != 0) {
        if (orig_fd >= 0) close(orig_fd);
        close(log_fd);
        return -1;
    }
    if (dup2(pfds[1], 2) < 0) {
        close(pfds[0]);
        close(pfds[1]);
        close(orig_fd);
        close(log_fd);
        return -1;
    }
    close(pfds[1]);
    setvbuf(stderr, NULL, _IONBF, 0);
    StrataTeeCtx *ctx = (StrataTeeCtx *)malloc(sizeof(StrataTeeCtx));
    if (!ctx) return -1;
    ctx->read_fd = pfds[0];
    ctx->console_fd = orig_fd;
    ctx->log_fd = log_fd;
    pthread_t th;
    if (pthread_create(&th, NULL, strata_stderr_tee_thread, ctx) == 0) {
        pthread_detach(th);
    }
    g_stderr_tee_installed = 1;
    return 0;
#endif
}

int32_t strata_dl_gen_is_busy(uint64_t runner_h) {
    StrataGenRunner *r = (StrataGenRunner *)(uintptr_t)runner_h;
    if (!r) return 0;
    runner_lock(r);
    int busy = r->active || r->ring_count > 0 || r->done_ready;
    runner_unlock(r);
    return busy ? 1 : 0;
}
