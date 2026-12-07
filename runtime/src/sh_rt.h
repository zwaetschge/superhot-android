#pragma once
/*
 * sh_rt.h - Clean-room Linux x86-64 ELF Lazy JIT runtime for SUPERHOT (Unity 2020.3.24f1).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define SE_OK            0
#define SE_MEMORY        1
#define SE_STEPS         2
#define SE_TARGET        3
#define SE_ALIGNMENT     4
#define SE_TRAP          5
#define SE_TAIL_PENDING  257
#define SE_RETURN_PREDICTION_CAP64 256

typedef struct {
    uint64_t base, size;
    uint8_t *data;
    int32_t writable, _pad;
} SeRegion;

typedef struct {
    uint64_t guest_return, guest_rsp_after;
    void *host_continuation;
} SeReturnPrediction64;

typedef struct SeCpu SeCpu;
typedef int32_t (*SeDispatchFn64)(SeCpu *, uint64_t);
typedef int32_t (*SeNtFn64)(SeCpu *);
typedef int32_t (*SeCpuidFn64)(void *, uint32_t, uint32_t, uint32_t *);
typedef int32_t (*SeXgetbvFn64)(void *, uint32_t, uint64_t *);

struct SeCpu {
    /* 0=RAX 1=RCX 2=RDX 3=RBX 4=RSP 5=RBP 6=RSI 7=RDI 8..15=R8..R15 */
    uint64_t r[16];
    uint64_t rip;
    uint64_t flags;
    uint64_t defined_flags;
    uint8_t  xmm[16][16];
    SeRegion *regions;
    size_t   region_count;
    uint64_t steps;
    uint64_t step_limit;
    int32_t  error;
    int32_t  _pad0;
    SeDispatchFn64 dispatch;
    uint32_t call_depth;
    uint32_t call_limit;
    uint64_t fs_base; /* offset 464: matches SeCpu.gs_base in jit/src/cpu.rs (used for FS: TLS) */
    void    *platform_context;
    SeCpuidFn64  cpuid;
    SeXgetbvFn64 xgetbv;
    uint32_t last_error;
    uint32_t mxcsr;
    void    *execution_context;
    void    *safepoint;
    SeReturnPrediction64 return_predictions[SE_RETURN_PREDICTION_CAP64];
    uint32_t return_prediction_depth;
    uint32_t return_prediction_overflow;
    uint64_t return_prediction_hits;
    uint64_t return_prediction_misses;
    void    *region_gate;
    size_t  *region_count_shared;
};

_Static_assert(sizeof(SeCpu) == 6704, "SeCpu size mismatch");
_Static_assert(offsetof(SeCpu, rip) == 128, "SeCpu.rip mismatch");
_Static_assert(offsetof(SeCpu, xmm) == 152, "SeCpu.xmm mismatch");
_Static_assert(offsetof(SeCpu, dispatch) == 448, "SeCpu.dispatch mismatch");
_Static_assert(offsetof(SeCpu, fs_base) == 464, "SeCpu.fs_base mismatch");
_Static_assert(offsetof(SeCpu, mxcsr) == 500, "SeCpu.mxcsr mismatch");

/* Register indices */
enum {
    SH_RAX = 0, SH_RCX = 1, SH_RDX = 2, SH_RBX = 3,
    SH_RSP = 4, SH_RBP = 5, SH_RSI = 6, SH_RDI = 7,
    SH_R8  = 8, SH_R9  = 9, SH_R10 = 10, SH_R11 = 11,
    SH_R12 = 12, SH_R13 = 13, SH_R14 = 14, SH_R15 = 15,
};

/* SysV x86-64 ABI helpers */
#define ARG0(c) ((c)->r[SH_RDI])
#define ARG1(c) ((c)->r[SH_RSI])
#define ARG2(c) ((c)->r[SH_RDX])
#define ARG3(c) ((c)->r[SH_RCX])
#define ARG4(c) ((c)->r[SH_R8])
#define ARG5(c) ((c)->r[SH_R9])
#define SARG(c, n) (*(const uint64_t *)(uintptr_t)((c)->r[SH_RSP] + 8u + 8u * (uint64_t)(n)))

static inline double farg_d(const SeCpu *c, int idx) {
    double v;
    memcpy(&v, c->xmm[idx], sizeof(v));
    return v;
}
static inline float farg_f(const SeCpu *c, int idx) {
    float v;
    memcpy(&v, c->xmm[idx], sizeof(v));
    return v;
}
static inline void fret_d(SeCpu *c, double v) {
    memset(c->xmm[0], 0, 16);
    memcpy(c->xmm[0], &v, sizeof(v));
}
static inline void fret_f(SeCpu *c, float v) {
    memset(c->xmm[0], 0, 16);
    memcpy(c->xmm[0], &v, sizeof(v));
}

/* Standard return from a host shim called by guest x86-64 code */
static inline int32_t sh_ret(SeCpu *c, uint64_t rax) {
    c->r[SH_RAX] = rax;
    uint64_t ret_ip = *(const uint64_t *)(uintptr_t)c->r[SH_RSP];
    c->r[SH_RSP] += 8;
    c->rip = ret_ip;
    c->error = SE_OK;
    return SE_OK;
}
static inline int32_t sh_ret_void(SeCpu *c) {
    uint64_t ret_ip = *(const uint64_t *)(uintptr_t)c->r[SH_RSP];
    c->r[SH_RSP] += 8;
    c->rip = ret_ip;
    c->error = SE_OK;
    return SE_OK;
}
static inline int32_t sh_ret_d(SeCpu *c, double v) {
    fret_d(c, v);
    return sh_ret_void(c);
}
static inline int32_t sh_ret_f(SeCpu *c, float v) {
    fret_f(c, v);
    return sh_ret_void(c);
}

/* Rust Cranelift JIT exports (jit/src/lib.rs) */
extern void    w64_jit_register_host(uint64_t va, SeNtFn64 fn_ptr);
extern void    w64_jit_set_eh_hook(void *eh_call_fn);
extern int32_t w64_jit_init(uint64_t image_base, const uint8_t *image_bytes, size_t image_size, const char *cache_dir);
extern int32_t w64_jit_call(SeCpu *c, uint64_t target);
extern int32_t w64_jit_call_raw(SeCpu *c, uint64_t target);
extern void    w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out);

/* Host thunk address range (inside 0x140000000..0x200000000 for fast CodeTable dispatch) */
#define SH_ELF_BASE        0x0000000140000000ULL
#define SH_THUNK_BASE      0x00000001F0000000ULL
#define SH_THUNK_STRIDE    16ULL
#define SH_THUNK_MAX       16384u
#define SH_GUEST_RETURN_VA 0x00000001FF000000ULL

/* Global paths and logging */
extern char sh_gamedir[1024];
extern char sh_userdir[1024];
extern uint64_t sh_elf_base;
extern size_t   sh_elf_size;
extern uint8_t *sh_elf_mem;
extern uint64_t sh_eh_frame_hdr_va;
extern size_t   sh_eh_frame_hdr_size;

void sh_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Thread-local guest CPU state & guest invocation */
SeCpu   *sh_cpu(void);
void     sh_cpu_init_thread(SeCpu *c);
uint64_t sh_call_guest(uint64_t fn_va, int nargs,
                       uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5);
void     sh_call_guest_cpu(SeCpu *c, uint64_t fn_va);

/* Host thunk allocator */
uint64_t sh_register_thunk(const char *name, SeNtFn64 fn);
uint64_t sh_register_thunk_with_ctx(const char *name, SeNtFn64 fn, void *ctx);
void    *sh_thunk_ctx(uint64_t va);
const char *sh_thunk_name(uint64_t va);

/* ELF loader */
int      sh_elf_load(const char *so_path, const char *cache_dir);
uint64_t sh_elf_find_export(const char *name);
int      sh_elf_run_init_array(void);
void     sh_gc_push_guest_roots(void (*push_fn)(void *, void *));

/* Subsystem symbol resolvers */
uint64_t sh_resolve_libc_sym(const char *name, int *is_data, void **data_addr);
uint64_t sh_resolve_dl_sym(void *handle, const char *name);
void    *sh_dlopen_impl(const char *filename, int flags);
int      sh_dlclose_impl(void *handle);
const char *sh_dlerror_impl(void);

/* Subsystem dlsym providers */
uint64_t sh_vk_dlsym(const char *name);
uint64_t sh_glx_dlsym(const char *name);
uint64_t sh_x11_dlsym(const char *name);
uint64_t sh_pulse_dlsym(const char *name);
uint64_t sh_udev_dlsym(const char *name);
uint64_t sh_mono_dlsym(const char *name);
uint64_t sh_steam_dlsym(const char *name);

/* DWARF EH exports */
uint64_t sh_eh_resolve(const char *name);
void     sh_eh_init(void);

/* Android / Windowing / Input hooks */
void     sh_set_native_window(void *anative_window, int width, int height);
void     sh_push_key(int xkeysym, int scancode, int pressed);
void     sh_push_mouse_move(int x, int y, float rel_dx, float rel_dy);
void     sh_push_mouse_delta(float dx, float dy);
void     sh_push_mouse_button(int btn, int pressed);
void     sh_set_pad_connected(int connected);
void     sh_set_pad_state(uint32_t buttons, float lx, float ly, float rx, float ry, float lt, float rt);
uint64_t sh_vk_present_count(void);

/* Virtual Linux evdev gamepad helpers (bridged between x11_vk_shim.c and sysv_libc.c) */
int      sh_evdev_is_path(const char *path);
int      sh_evdev_is_fd(int fd);
int      sh_evdev_open(void);
int      sh_evdev_close(int fd);
int      sh_evdev_ioctl(int fd, unsigned long req, void *arg);
void     sh_evdev_fill_stat(void *x64_stat_dst);
