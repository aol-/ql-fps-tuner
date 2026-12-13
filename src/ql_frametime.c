#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define QLFT_MAGIC 0x514C4654u /* "QLFT" */
#define QLFT_VERSION 1u
#define QLFT_RING_SIZE 4096u

#define QLFT_BACKEND_GLX 1u
#define QLFT_BACKEND_EGL 2u
#define QLFT_BACKEND_EGL_DAMAGE 4u

typedef struct {
    uint64_t ts_ns;
    uint32_t dt_us;
    uint32_t backend;
} qlft_sample_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t pid;
    uint32_t backend_mask;
    _Atomic uint64_t write_idx;
    uint64_t start_ts_ns;
    uint64_t last_ts_ns;
    uint32_t ring_size;
    uint32_t reserved[5];
    qlft_sample_t samples[QLFT_RING_SIZE];
} qlft_shm_t;

_Static_assert(sizeof(qlft_sample_t) == 16, "qlft_sample_t must be 16 bytes");
_Static_assert(offsetof(qlft_shm_t, samples) == 64, "qlft_shm_t header must be 64 bytes");
_Static_assert(sizeof(qlft_shm_t) == 65600, "qlft_shm_t must be 65600 bytes");

typedef void (*fn_glXSwapBuffers)(void *dpy, unsigned long drawable);
typedef unsigned int (*fn_eglSwapBuffers)(void *dpy, void *surface);
typedef unsigned int (*fn_eglSwapBuffersWithDamage)(void *dpy, void *surface, const int *rects, int n_rects);
typedef void *(*fn_GetProcAddress)(const char *procname);

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_write_lock = PTHREAD_MUTEX_INITIALIZER;
static qlft_shm_t *g_shm = NULL;
static _Thread_local int t_in_swap = 0;

static fn_glXSwapBuffers real_glXSwapBuffers = NULL;
static fn_eglSwapBuffers real_eglSwapBuffers = NULL;
static fn_eglSwapBuffersWithDamage real_eglSwapBuffersWithDamageKHR = NULL;
static fn_eglSwapBuffersWithDamage real_eglSwapBuffersWithDamageEXT = NULL;
static fn_GetProcAddress real_glXGetProcAddress = NULL;
static fn_GetProcAddress real_glXGetProcAddressARB = NULL;
static fn_GetProcAddress real_eglGetProcAddress = NULL;

static inline uint64_t now_monotonic_ns(void) {
    struct timespec ts;
#ifdef CLOCK_MONOTONIC_RAW
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void mkdir_p_parent(const char *filepath) {
    char buf[PATH_MAX];
    size_t len = strlen(filepath);
    if (len == 0 || len >= sizeof(buf)) {
        return;
    }
    memcpy(buf, filepath, len + 1);
    char *slash = strrchr(buf, '/');
    if (!slash || slash == buf) {
        return;
    }
    *slash = '\0';
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0755);
            *p = '/';
        }
    }
    mkdir(buf, 0755);
}

static void resolve_telemetry_path(char *out, size_t out_sz) {
    const char *env_path = getenv("QL_FPS_TELEMETRY");
    if (env_path && env_path[0]) {
        snprintf(out, out_sz, "%s", env_path);
        return;
    }
    const char *xdg_cache = getenv("XDG_CACHE_HOME");
    if (xdg_cache && xdg_cache[0]) {
        snprintf(out, out_sz, "%s/ql-fps-tuner/telemetry.bin", xdg_cache);
        return;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, out_sz, "%s/.cache/ql-fps-tuner/telemetry.bin", home);
        return;
    }
    snprintf(out, out_sz, "/tmp/ql-fps-tuner-telemetry-%u.bin", (unsigned)getuid());
}

static void init_shm_once(void) {
    char path[PATH_MAX];
    resolve_telemetry_path(path, sizeof(path));
    mkdir_p_parent(path);

    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        return;
    }
    if (ftruncate(fd, (off_t)sizeof(qlft_shm_t)) != 0) {
        close(fd);
        return;
    }
    void *mapped = mmap(NULL, sizeof(qlft_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        return;
    }

    qlft_shm_t *shm = (qlft_shm_t *)mapped;
    memset(shm, 0, sizeof(qlft_shm_t));
    shm->magic = QLFT_MAGIC;
    shm->version = QLFT_VERSION;
    shm->pid = (uint32_t)getpid();
    shm->ring_size = QLFT_RING_SIZE;
    shm->start_ts_ns = now_monotonic_ns();
    shm->last_ts_ns = 0;
    atomic_store_explicit(&shm->write_idx, 0, memory_order_release);
    g_shm = shm;
}

static void resolve_base_syms(void) {
    if (!real_glXSwapBuffers)
        real_glXSwapBuffers = (fn_glXSwapBuffers)dlsym(RTLD_NEXT, "glXSwapBuffers");
    if (!real_eglSwapBuffers)
        real_eglSwapBuffers = (fn_eglSwapBuffers)dlsym(RTLD_NEXT, "eglSwapBuffers");
    if (!real_eglSwapBuffersWithDamageKHR)
        real_eglSwapBuffersWithDamageKHR = (fn_eglSwapBuffersWithDamage)dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageKHR");
    if (!real_eglSwapBuffersWithDamageEXT)
        real_eglSwapBuffersWithDamageEXT = (fn_eglSwapBuffersWithDamage)dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageEXT");
    if (!real_glXGetProcAddress)
        real_glXGetProcAddress = (fn_GetProcAddress)dlsym(RTLD_NEXT, "glXGetProcAddress");
    if (!real_glXGetProcAddressARB)
        real_glXGetProcAddressARB = (fn_GetProcAddress)dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    if (!real_eglGetProcAddress)
        real_eglGetProcAddress = (fn_GetProcAddress)dlsym(RTLD_NEXT, "eglGetProcAddress");
}

static inline void record_frame(uint32_t backend) {
    pthread_once(&g_init_once, init_shm_once);
    qlft_shm_t *shm = g_shm;
    if (!shm) {
        return;
    }
    uint64_t ts = now_monotonic_ns();
    pthread_mutex_lock(&g_write_lock);
    shm->backend_mask |= backend;
    uint64_t prev = shm->last_ts_ns;
    shm->last_ts_ns = ts;
    if (prev != 0 && ts > prev) {
        uint64_t dt_us_u64 = (ts - prev) / 1000ull;
        uint32_t dt_us = (dt_us_u64 > UINT32_MAX) ? UINT32_MAX : (uint32_t)dt_us_u64;
        uint64_t idx = atomic_load_explicit(&shm->write_idx, memory_order_relaxed);
        qlft_sample_t *slot = &shm->samples[idx % QLFT_RING_SIZE];
        slot->ts_ns = ts;
        slot->dt_us = dt_us;
        slot->backend = backend;
        atomic_store_explicit(&shm->write_idx, idx + 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_write_lock);
}

void glXSwapBuffers(void *dpy, unsigned long drawable) {
    resolve_base_syms();
    if (!real_glXSwapBuffers && real_glXGetProcAddress) {
        real_glXSwapBuffers = (fn_glXSwapBuffers)real_glXGetProcAddress("glXSwapBuffers");
    }
    int outer = (t_in_swap == 0);
    t_in_swap++;
    if (real_glXSwapBuffers) {
        real_glXSwapBuffers(dpy, drawable);
    }
    t_in_swap--;
    if (outer) {
        record_frame(QLFT_BACKEND_GLX);
    }
}

unsigned int eglSwapBuffers(void *dpy, void *surface) {
    resolve_base_syms();
    if (!real_eglSwapBuffers && real_eglGetProcAddress) {
        real_eglSwapBuffers = (fn_eglSwapBuffers)real_eglGetProcAddress("eglSwapBuffers");
    }
    int outer = (t_in_swap == 0);
    t_in_swap++;
    unsigned int ret = real_eglSwapBuffers ? real_eglSwapBuffers(dpy, surface) : 0;
    t_in_swap--;
    if (outer) {
        record_frame(QLFT_BACKEND_EGL);
    }
    return ret;
}

unsigned int eglSwapBuffersWithDamageKHR(void *dpy, void *surface, const int *rects, int n_rects) {
    resolve_base_syms();
    if (!real_eglSwapBuffersWithDamageKHR && real_eglGetProcAddress) {
        real_eglSwapBuffersWithDamageKHR = (fn_eglSwapBuffersWithDamage)real_eglGetProcAddress("eglSwapBuffersWithDamageKHR");
    }
    int outer = (t_in_swap == 0);
    t_in_swap++;
    unsigned int ret = real_eglSwapBuffersWithDamageKHR
        ? real_eglSwapBuffersWithDamageKHR(dpy, surface, rects, n_rects)
        : (real_eglSwapBuffers ? real_eglSwapBuffers(dpy, surface) : 0);
    t_in_swap--;
    if (outer) {
        record_frame(QLFT_BACKEND_EGL_DAMAGE);
    }
    return ret;
}

unsigned int eglSwapBuffersWithDamageEXT(void *dpy, void *surface, const int *rects, int n_rects) {
    resolve_base_syms();
    if (!real_eglSwapBuffersWithDamageEXT && real_eglGetProcAddress) {
        real_eglSwapBuffersWithDamageEXT = (fn_eglSwapBuffersWithDamage)real_eglGetProcAddress("eglSwapBuffersWithDamageEXT");
    }
    int outer = (t_in_swap == 0);
    t_in_swap++;
    unsigned int ret = real_eglSwapBuffersWithDamageEXT
        ? real_eglSwapBuffersWithDamageEXT(dpy, surface, rects, n_rects)
        : (real_eglSwapBuffers ? real_eglSwapBuffers(dpy, surface) : 0);
    t_in_swap--;
    if (outer) {
        record_frame(QLFT_BACKEND_EGL_DAMAGE);
    }
    return ret;
}

static void *intercept_proc_lookup(const char *procname, fn_GetProcAddress fallback) {
    if (!procname) {
        return fallback ? fallback(procname) : NULL;
    }
    void *real_ptr = fallback ? fallback(procname) : NULL;
    if (strcmp(procname, "glXSwapBuffers") == 0) {
        if (real_ptr && !real_glXSwapBuffers) real_glXSwapBuffers = (fn_glXSwapBuffers)real_ptr;
        return (void *)glXSwapBuffers;
    }
    if (strcmp(procname, "eglSwapBuffers") == 0) {
        if (real_ptr && !real_eglSwapBuffers) real_eglSwapBuffers = (fn_eglSwapBuffers)real_ptr;
        return (void *)eglSwapBuffers;
    }
    if (strcmp(procname, "eglSwapBuffersWithDamageKHR") == 0) {
        if (real_ptr && !real_eglSwapBuffersWithDamageKHR) real_eglSwapBuffersWithDamageKHR = (fn_eglSwapBuffersWithDamage)real_ptr;
        return (void *)eglSwapBuffersWithDamageKHR;
    }
    if (strcmp(procname, "eglSwapBuffersWithDamageEXT") == 0) {
        if (real_ptr && !real_eglSwapBuffersWithDamageEXT) real_eglSwapBuffersWithDamageEXT = (fn_eglSwapBuffersWithDamage)real_ptr;
        return (void *)eglSwapBuffersWithDamageEXT;
    }
    return real_ptr;
}

void *glXGetProcAddress(const char *procname) {
    resolve_base_syms();
    return intercept_proc_lookup(procname, real_glXGetProcAddress);
}

void *glXGetProcAddressARB(const char *procname) {
    resolve_base_syms();
    return intercept_proc_lookup(procname, real_glXGetProcAddressARB ? real_glXGetProcAddressARB : real_glXGetProcAddress);
}

void *eglGetProcAddress(const char *procname) {
    resolve_base_syms();
    return intercept_proc_lookup(procname, real_eglGetProcAddress);
}
