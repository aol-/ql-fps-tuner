#ifndef QL_FRAMETIME_H
#define QL_FRAMETIME_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define QLFT_APP_VERSION "1.2.0"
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

#endif /* QL_FRAMETIME_H */
