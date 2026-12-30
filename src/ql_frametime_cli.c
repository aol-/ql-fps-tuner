#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ql_frametime.h"

#define QLFT_FT_BUCKETS 7
#define QLFT_JITTER_BUCKETS 6

typedef struct {
    size_t frames;
    double avg_fps;
    double raw_p1_low_fps;
    double raw_p01_low_fps;
    double p1_low_fps;
    double p01_low_fps;
    double mean_dt_ms;
    double p50_dt_ms;
    double p95_dt_ms;
    double p99_dt_ms;
    double p999_dt_ms;
    double max_dt_ms;
    double jitter_mean_ms;
    double jitter_p99_ms;
    double jitter_max_ms;
    uint32_t ft_hist[QLFT_FT_BUCKETS];
    uint32_t jitter_hist[QLFT_JITTER_BUCKETS];
} qlft_metrics_t;

static const char *FT_BUCKET_LABELS[QLFT_FT_BUCKETS] = {
    "<=4.00ms",
    "4.00-4.25ms",
    "4.25-5.00ms",
    "5.00-6.67ms",
    "6.67-8.33ms",
    "8.33-16.67ms",
    ">16.67ms",
};

static const uint32_t FT_BUCKET_UPPER_US[QLFT_FT_BUCKETS - 1] = {
    4000u, 4250u, 5000u, 6670u, 8330u, 16670u
};

static const char *JITTER_BUCKET_LABELS[QLFT_JITTER_BUCKETS] = {
    "<=0.10ms",
    "0.10-0.25ms",
    "0.25-0.50ms",
    "0.50-1.00ms",
    "1.00-2.00ms",
    ">2.00ms",
};

static const uint32_t JITTER_BUCKET_UPPER_US[QLFT_JITTER_BUCKETS - 1] = {
    100u, 250u, 500u, 1000u, 2000u
};

static void fprint_json_str(FILE *fp, const char *s) {
    fputc('"', fp);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':  fputs("\\\"", fp); break;
                case '\\': fputs("\\\\", fp); break;
                case '\b': fputs("\\b", fp);  break;
                case '\f': fputs("\\f", fp);  break;
                case '\n': fputs("\\n", fp);  break;
                case '\r': fputs("\\r", fp);  break;
                case '\t': fputs("\\t", fp);  break;
                default:
                    if (*p < 0x20u) {
                        fprintf(fp, "\\u%04x", (unsigned)*p);
                    } else {
                        fputc((int)*p, fp);
                    }
                    break;
            }
        }
    }
    fputc('"', fp);
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

static size_t pct_index(size_t n, double p) {
    if (n <= 1) return 0;
    size_t idx = (size_t)(p * (double)(n - 1));
    return (idx >= n) ? (n - 1) : idx;
}

static int compute_metrics_c(const uint32_t *dt_us, size_t n, qlft_metrics_t *out) {
    memset(out, 0, sizeof(*out));
    out->frames = n;
    if (n == 0) {
        return 0;
    }

    uint32_t *sorted_raw = (uint32_t *)malloc(n * sizeof(uint32_t));
    if (!sorted_raw) return -1;

    uint64_t total_us = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t dt = dt_us[i];
        sorted_raw[i] = dt;
        total_us += dt;
        int b = QLFT_FT_BUCKETS - 1;
        for (int k = 0; k < QLFT_FT_BUCKETS - 1; k++) {
            if (dt <= FT_BUCKET_UPPER_US[k]) {
                b = k;
                break;
            }
        }
        out->ft_hist[b]++;
    }
    qsort(sorted_raw, n, sizeof(uint32_t), cmp_u32);

    out->avg_fps = (total_us > 0) ? ((double)n * 1000000.0 / (double)total_us) : 0.0;
    out->mean_dt_ms = ((double)total_us / (double)n) / 1000.0;
    out->p50_dt_ms = (double)sorted_raw[pct_index(n, 0.50)] / 1000.0;
    out->p95_dt_ms = (double)sorted_raw[pct_index(n, 0.95)] / 1000.0;
    uint32_t raw_p99 = sorted_raw[pct_index(n, 0.99)];
    uint32_t raw_p999 = sorted_raw[pct_index(n, 0.999)];
    out->p99_dt_ms = (double)raw_p99 / 1000.0;
    out->p999_dt_ms = (double)raw_p999 / 1000.0;
    out->max_dt_ms = (double)sorted_raw[n - 1] / 1000.0;
    out->raw_p1_low_fps = raw_p99 > 0 ? (1000000.0 / (double)raw_p99) : 0.0;
    out->raw_p01_low_fps = raw_p999 > 0 ? (1000000.0 / (double)raw_p999) : 0.0;

    if (n >= 4) {
        size_t nw = n - 3;
        uint32_t *win4 = (uint32_t *)malloc(nw * sizeof(uint32_t));
        if (!win4) {
            free(sorted_raw);
            return -1;
        }
        for (size_t i = 0; i < nw; i++) {
            win4[i] = (uint32_t)(((uint64_t)dt_us[i] + dt_us[i + 1] + dt_us[i + 2] + dt_us[i + 3]) / 4ull);
        }
        qsort(win4, nw, sizeof(uint32_t), cmp_u32);
        uint32_t w_p99 = win4[pct_index(nw, 0.99)];
        uint32_t w_p999 = win4[pct_index(nw, 0.999)];
        out->p1_low_fps = w_p99 > 0 ? (1000000.0 / (double)w_p99) : 0.0;
        out->p01_low_fps = w_p999 > 0 ? (1000000.0 / (double)w_p999) : 0.0;
        free(win4);
    } else {
        out->p1_low_fps = out->raw_p1_low_fps;
        out->p01_low_fps = out->raw_p01_low_fps;
    }

    if (n >= 2) {
        size_t nj = n - 1;
        uint32_t *jit = (uint32_t *)malloc(nj * sizeof(uint32_t));
        if (!jit) {
            free(sorted_raw);
            return -1;
        }
        uint64_t jsum = 0;
        for (size_t i = 0; i < nj; i++) {
            uint32_t a = dt_us[i];
            uint32_t b = dt_us[i + 1];
            uint32_t d = (a >= b) ? (a - b) : (b - a);
            jit[i] = d;
            jsum += d;
            int bk = QLFT_JITTER_BUCKETS - 1;
            for (int k = 0; k < QLFT_JITTER_BUCKETS - 1; k++) {
                if (d <= JITTER_BUCKET_UPPER_US[k]) {
                    bk = k;
                    break;
                }
            }
            out->jitter_hist[bk]++;
        }
        qsort(jit, nj, sizeof(uint32_t), cmp_u32);
        out->jitter_mean_ms = ((double)jsum / (double)nj) / 1000.0;
        out->jitter_p99_ms = (double)jit[pct_index(nj, 0.99)] / 1000.0;
        out->jitter_max_ms = (double)jit[nj - 1] / 1000.0;
        free(jit);
    }

    free(sorted_raw);
    return 0;
}

static int check_so_symbols(const char *so_path, char *err_buf, size_t err_sz) {
    static const char *syms[] = {
        "glXSwapBuffers",
        "eglSwapBuffers",
        "eglSwapBuffersWithDamageKHR",
        "eglSwapBuffersWithDamageEXT",
        "glXGetProcAddress",
        "glXGetProcAddressARB",
        "eglGetProcAddress",
    };
    void *handle = dlopen(so_path, RTLD_LAZY | RTLD_LOCAL);
    if (!handle) {
        snprintf(err_buf, err_sz, "dlopen failed: %s", dlerror());
        return -1;
    }
    for (size_t i = 0; i < sizeof(syms) / sizeof(syms[0]); i++) {
        dlerror();
        void *sym = dlsym(handle, syms[i]);
        if (!sym) {
            snprintf(err_buf, err_sz, "missing symbol %s", syms[i]);
            dlclose(handle);
            return -1;
        }
    }
    dlclose(handle);
    return 0;
}

static int run_self_test(const char *so_path, int as_json) {
    int passed = 1;
    int abi_ok = (sizeof(qlft_sample_t) == 16 && offsetof(qlft_shm_t, samples) == 64 && sizeof(qlft_shm_t) == 65600);
    if (!abi_ok) passed = 0;

    /* Test 1: mmap ring-buffer write & wrap-around beyond QLFT_RING_SIZE (5000 frames) */
    char tmp_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/qlft_selftest_%u.bin", (unsigned)getpid());
    int ring_ok = 0;
    int metrics_ok = 0;
    qlft_metrics_t m;
    memset(&m, 0, sizeof(m));

    int fd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)sizeof(qlft_shm_t)) == 0) {
            qlft_shm_t *shm = (qlft_shm_t *)mmap(NULL, sizeof(qlft_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (shm != MAP_FAILED) {
                memset(shm, 0, sizeof(*shm));
                shm->version = QLFT_VERSION;
                shm->pid = (uint32_t)getpid();
                shm->ring_size = QLFT_RING_SIZE;
                shm->start_ts_ns = 1000000000ull;
                shm->backend_mask = QLFT_BACKEND_GLX;
                atomic_store_explicit(&shm->write_idx, 0, memory_order_release);
                atomic_thread_fence(memory_order_release);
                shm->magic = QLFT_MAGIC;

                const uint64_t total_writes = 5000;
                uint64_t ts = shm->start_ts_ns;
                for (uint64_t i = 0; i < total_writes; i++) {
                    /* Deterministic frame pattern: mostly 4000us (250 FPS), ~1.25% at 6000us, ~0.25% at 10000us */
                    uint32_t dt = 4000u;
                    if ((i % 400u) == 399u) {
                        dt = 10000u;
                    } else if ((i % 80u) == 79u) {
                        dt = 6000u;
                    }
                    ts += (uint64_t)dt * 1000ull;
                    qlft_sample_t *slot = &shm->samples[i % QLFT_RING_SIZE];
                    slot->ts_ns = ts;
                    slot->dt_us = dt;
                    slot->backend = QLFT_BACKEND_GLX;
                    shm->last_ts_ns = ts;
                    atomic_store_explicit(&shm->write_idx, i + 1, memory_order_release);
                }

                uint64_t widx = atomic_load_explicit(&shm->write_idx, memory_order_acquire);
                ring_ok = (shm->magic == QLFT_MAGIC && shm->version == QLFT_VERSION &&
                           shm->ring_size == QLFT_RING_SIZE && widx == total_writes);

                uint32_t *window = (uint32_t *)malloc(QLFT_RING_SIZE * sizeof(uint32_t));
                if (window && ring_ok) {
                    uint64_t start_idx = widx - QLFT_RING_SIZE;
                    uint64_t prev_ts = 0;
                    for (uint64_t i = 0; i < QLFT_RING_SIZE; i++) {
                        qlft_sample_t s = shm->samples[(start_idx + i) % QLFT_RING_SIZE];
                        if (prev_ts != 0 && s.ts_ns <= prev_ts) {
                            ring_ok = 0;
                        }
                        prev_ts = s.ts_ns;
                        window[i] = s.dt_us;
                    }
                    if (compute_metrics_c(window, QLFT_RING_SIZE, &m) == 0) {
                        uint32_t ft_sum = 0, jit_sum = 0;
                        for (int k = 0; k < QLFT_FT_BUCKETS; k++) ft_sum += m.ft_hist[k];
                        for (int k = 0; k < QLFT_JITTER_BUCKETS; k++) jit_sum += m.jitter_hist[k];
                        metrics_ok = (
                            ft_sum == QLFT_RING_SIZE &&
                            jit_sum == (QLFT_RING_SIZE - 1) &&
                            m.p50_dt_ms == 4.0 &&
                            m.p99_dt_ms == 6.0 &&
                            m.p999_dt_ms == 10.0 &&
                            fabs(m.raw_p1_low_fps - (1000000.0 / 6000.0)) < 0.05 &&
                            fabs(m.raw_p01_low_fps - 100.0) < 0.05 &&
                            m.jitter_p99_ms >= 2.0
                        );
                    }
                    free(window);
                }
                munmap(shm, sizeof(qlft_shm_t));
            }
        }
        close(fd);
    }
    unlink(tmp_path);
    if (!ring_ok || !metrics_ok) passed = 0;

    /* Test 2: Optional shared library symbol verification */
    int so_checked = 0;
    int so_ok = 1;
    char so_err[256] = "skipped";
    if (so_path && so_path[0]) {
        so_checked = 1;
        if (check_so_symbols(so_path, so_err, sizeof(so_err)) == 0) {
            snprintf(so_err, sizeof(so_err), "ok");
        } else {
            so_ok = 0;
            passed = 0;
        }
    }

    if (as_json) {
        printf("{\n");
        printf("  \"tool\": \"ql-frametime-tool\",\n");
        printf("  \"version\": \"%s\",\n", QLFT_APP_VERSION);
        printf("  \"passed\": %s,\n", passed ? "true" : "false");
        printf("  \"checks\": {\n");
        printf("    \"abi_layout\": %s,\n", abi_ok ? "true" : "false");
        printf("    \"ring_wraparound\": %s,\n", ring_ok ? "true" : "false");
        printf("    \"percentile_and_jitter_math\": %s,\n", metrics_ok ? "true" : "false");
        printf("    \"shared_lib_checked\": %s,\n", so_checked ? "true" : "false");
        printf("    \"shared_lib_ok\": %s,\n", so_ok ? "true" : "false");
        printf("    \"shared_lib_detail\": ");
        fprint_json_str(stdout, so_err);
        printf("\n");
        printf("  },\n");
        printf("  \"sample_metrics\": {\n");
        printf("    \"frames\": %zu,\n", m.frames);
        printf("    \"avg_fps\": %.2f,\n", m.avg_fps);
        printf("    \"raw_p1_low_fps\": %.2f,\n", m.raw_p1_low_fps);
        printf("    \"raw_p01_low_fps\": %.2f,\n", m.raw_p01_low_fps);
        printf("    \"p1_low_fps\": %.2f,\n", m.p1_low_fps);
        printf("    \"p01_low_fps\": %.2f,\n", m.p01_low_fps);
        printf("    \"p99_dt_ms\": %.3f,\n", m.p99_dt_ms);
        printf("    \"p999_dt_ms\": %.3f,\n", m.p999_dt_ms);
        printf("    \"jitter_p99_ms\": %.3f\n", m.jitter_p99_ms);
        printf("  }\n");
        printf("}\n");
    } else {
        printf("ql-frametime-tool v%s --self-test: %s\n", QLFT_APP_VERSION, passed ? "PASS" : "FAIL");
        printf("  [%s] ABI layout (sample=%zuB, header=%zuB, shm=%zuB)\n",
               abi_ok ? "OK" : "FAIL", sizeof(qlft_sample_t), offsetof(qlft_shm_t, samples), sizeof(qlft_shm_t));
        printf("  [%s] Ring wraparound (5000 writes / %u-slot mmap ring)\n",
               ring_ok ? "OK" : "FAIL", QLFT_RING_SIZE);
        printf("  [%s] Percentile & jitter math (p99=%.3fms raw_1%%=%.2f raw_0.1%%=%.2f jitter_p99=%.3fms)\n",
               metrics_ok ? "OK" : "FAIL", m.p99_dt_ms, m.raw_p1_low_fps, m.raw_p01_low_fps, m.jitter_p99_ms);
        if (so_checked) {
            printf("  [%s] Shared library symbols (%s: %s)\n", so_ok ? "OK" : "FAIL", so_path, so_err);
        }
    }
    return passed ? 0 : 1;
}

static void emit_inspect_error(const char *bin_path, const char *msg, int as_json) {
    if (as_json) {
        printf("{\n  \"ok\": false,\n  \"telemetry_path\": ");
        fprint_json_str(stdout, bin_path);
        printf(",\n  \"error\": ");
        fprint_json_str(stdout, msg);
        printf("\n}\n");
    } else {
        fprintf(stderr, "%s\n", msg);
    }
}

static int run_inspect(const char *bin_path, int as_json) {
    char err_msg[512];
    int fd = open(bin_path, O_RDONLY);
    if (fd < 0) {
        snprintf(err_msg, sizeof(err_msg), "Failed to open %s: %s", bin_path, strerror(errno));
        emit_inspect_error(bin_path, err_msg, as_json);
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(qlft_shm_t)) {
        snprintf(err_msg, sizeof(err_msg), "Invalid telemetry file size (%s)", bin_path);
        emit_inspect_error(bin_path, err_msg, as_json);
        close(fd);
        return 1;
    }
    qlft_shm_t *shm = (qlft_shm_t *)mmap(NULL, sizeof(qlft_shm_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (shm == MAP_FAILED) {
        snprintf(err_msg, sizeof(err_msg), "mmap failed: %s", strerror(errno));
        emit_inspect_error(bin_path, err_msg, as_json);
        return 1;
    }
    if (shm->magic != QLFT_MAGIC || shm->version != QLFT_VERSION || shm->ring_size != QLFT_RING_SIZE) {
        snprintf(err_msg, sizeof(err_msg), "Invalid QLFT telemetry header in %s", bin_path);
        emit_inspect_error(bin_path, err_msg, as_json);
        munmap(shm, sizeof(qlft_shm_t));
        return 1;
    }

    uint64_t widx = atomic_load_explicit(&shm->write_idx, memory_order_acquire);
    uint64_t count = (widx < QLFT_RING_SIZE) ? widx : QLFT_RING_SIZE;
    uint64_t start = widx - count;
    uint32_t *dts = (uint32_t *)malloc((count > 0 ? count : 1) * sizeof(uint32_t));
    if (!dts) {
        emit_inspect_error(bin_path, "Out of memory allocating frame-time sample buffer", as_json);
        munmap(shm, sizeof(qlft_shm_t));
        return 1;
    }
    size_t valid = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint32_t dt = shm->samples[(start + i) % QLFT_RING_SIZE].dt_us;
        if (dt >= 500u && dt <= 50000u) {
            dts[valid++] = dt;
        }
    }
    qlft_metrics_t m;
    if (compute_metrics_c(dts, valid, &m) != 0) {
        free(dts);
        munmap(shm, sizeof(qlft_shm_t));
        emit_inspect_error(bin_path, "Out of memory computing frame-time metrics", as_json);
        return 1;
    }
    uint32_t pid = shm->pid;
    uint32_t bmask = shm->backend_mask;
    free(dts);
    munmap(shm, sizeof(qlft_shm_t));

    if (as_json) {
        printf("{\n");
        printf("  \"ok\": true,\n");
        printf("  \"pid\": %u,\n", pid);
        printf("  \"backend_mask\": %u,\n", bmask);
        printf("  \"write_idx\": %llu,\n", (unsigned long long)widx);
        printf("  \"frames\": %zu,\n", m.frames);
        printf("  \"avg_fps\": %.2f,\n", m.avg_fps);
        printf("  \"p1_low_fps\": %.2f,\n", m.p1_low_fps);
        printf("  \"raw_p1_low_fps\": %.2f,\n", m.raw_p1_low_fps);
        printf("  \"p01_low_fps\": %.2f,\n", m.p01_low_fps);
        printf("  \"raw_p01_low_fps\": %.2f,\n", m.raw_p01_low_fps);
        printf("  \"p50_dt_ms\": %.3f,\n", m.p50_dt_ms);
        printf("  \"p95_dt_ms\": %.3f,\n", m.p95_dt_ms);
        printf("  \"p99_dt_ms\": %.3f,\n", m.p99_dt_ms);
        printf("  \"p999_dt_ms\": %.3f,\n", m.p999_dt_ms);
        printf("  \"jitter_mean_ms\": %.3f,\n", m.jitter_mean_ms);
        printf("  \"jitter_p99_ms\": %.3f,\n", m.jitter_p99_ms);
        printf("  \"jitter_max_ms\": %.3f,\n", m.jitter_max_ms);
        printf("  \"frametime_histogram_ms\": [");
        for (int k = 0; k < QLFT_FT_BUCKETS; k++) {
            printf("%s{\"bucket\": \"%s\", \"count\": %u}", k ? ", " : "", FT_BUCKET_LABELS[k], m.ft_hist[k]);
        }
        printf("],\n");
        printf("  \"jitter_histogram_ms\": [");
        for (int k = 0; k < QLFT_JITTER_BUCKETS; k++) {
            printf("%s{\"bucket\": \"%s\", \"count\": %u}", k ? ", " : "", JITTER_BUCKET_LABELS[k], m.jitter_hist[k]);
        }
        printf("]\n}\n");
    } else {
        printf("QLFT Telemetry (%s): pid=%u frames=%zu avg=%.2f FPS | 1%%low=%.2f (raw %.2f) | 0.1%%low=%.2f (raw %.2f)\n",
               bin_path, pid, m.frames, m.avg_fps, m.p1_low_fps, m.raw_p1_low_fps, m.p01_low_fps, m.raw_p01_low_fps);
        printf("  Frame times : p50=%.3fms p95=%.3fms p99=%.3fms p99.9=%.3fms max=%.3fms\n",
               m.p50_dt_ms, m.p95_dt_ms, m.p99_dt_ms, m.p999_dt_ms, m.max_dt_ms);
        printf("  Jitter      : mean=%.3fms p99=%.3fms max=%.3fms\n",
               m.jitter_mean_ms, m.jitter_p99_ms, m.jitter_max_ms);
    }
    return 0;
}

static void print_usage(const char *prog) {
    printf("Usage: %s [--self-test [--so <libql_frametime.so>]] [--inspect <telemetry.bin>] [--json] [--version]\n", prog);
}

int main(int argc, char **argv) {
    int do_self_test = 0;
    int as_json = 0;
    const char *so_path = NULL;
    const char *inspect_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--self-test") == 0) {
            do_self_test = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = 1;
        } else if (strcmp(argv[i], "--so") == 0 && i + 1 < argc) {
            so_path = argv[++i];
        } else if (strcmp(argv[i], "--inspect") == 0 && i + 1 < argc) {
            inspect_path = argv[++i];
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("ql-frametime-tool %s\n", QLFT_APP_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (do_self_test) {
        return run_self_test(so_path, as_json);
    }
    if (inspect_path) {
        return run_inspect(inspect_path, as_json);
    }
    print_usage(argv[0]);
    return 2;
}
