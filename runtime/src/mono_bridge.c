/*
 * mono_bridge.c - Bidirectional SysV x86-64 <-> Native Mono bridge (Unity 2020.3-mbe).
 *
 *   - Linux x86-64 host: loads <gamedir>/SUPERHOT_Data/MonoBleedingEdge/x86_64/libmonobdwgc-2.0.so
 *     via dlopen() so host bring-up requires zero extra Mono build.
 *   - Android arm64-v8a: links statically cross-compiled Unity-Technologies/mono (unity-2020.3-mbe)
 *     and resolves mono_* symbols via dlsym(RTLD_DEFAULT, name).
 */
#define _GNU_SOURCE
#include "sh_rt.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <zlib.h>

static void *g_mono_dl = NULL;
static int   g_mono_ready = 0;
static pthread_mutex_t g_mono_mu = PTHREAD_MUTEX_INITIALIZER;

static void *mono_handle(void)
{
    if (g_mono_ready) return g_mono_dl;
    pthread_mutex_lock(&g_mono_mu);
    if (!g_mono_ready) {
#ifdef __ANDROID__
        g_mono_dl = RTLD_DEFAULT;
        sh_log("[MONO] using statically linked native ARM64 Mono");
#else
        char path[1200];
        snprintf(path, sizeof(path), "%s/SUPERHOT_Data/MonoBleedingEdge/x86_64/libmonobdwgc-2.0.so", sh_gamedir);
        g_mono_dl = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (!g_mono_dl) {
            sh_log("[MONO] dlopen(%s) failed: %s", path, dlerror());
        } else {
            sh_log("[MONO] loaded native x86-64 Mono: %s", path);
        }
#endif
        g_mono_ready = 1;
    }
    pthread_mutex_unlock(&g_mono_mu);
    return g_mono_dl;
}

static void *mono_sym(const char *name)
{
    void *h = mono_handle();
    if (!h && h != RTLD_DEFAULT) return NULL;
    return dlsym(h, name);
}

/* ============================================================================
 * Static trampoline pool: Native Mono -> x86-64 guest UnityPlayer icalls
 * ============================================================================ */
typedef struct {
    uint64_t gp[9];
    uint64_t fp[8];
    uint64_t *stack;
    uint64_t ret_gp[2];
    uint64_t ret_fp[4];
} mono_tramp_frame_t;

extern uint8_t  sh_mono_tramp_table[];
extern uint32_t sh_mono_tramp_stride;

#define MAX_TRAMPS 8192

typedef struct {
    uint64_t guest_va;
    char     name[128];
    uint64_t hits;
} TrampEntry;

static TrampEntry g_tramps[MAX_TRAMPS];
static int g_ntramps = 0;
static pthread_mutex_t g_tramp_mu = PTHREAD_MUTEX_INITIALIZER;

static void *alloc_trampoline(const char *name, uint64_t guest_va)
{
    pthread_mutex_lock(&g_tramp_mu);
    for (int i = 0; i < g_ntramps; i++) {
        if (g_tramps[i].guest_va == guest_va) {
            pthread_mutex_unlock(&g_tramp_mu);
            return sh_mono_tramp_table + (size_t)i * sh_mono_tramp_stride;
        }
    }
    if (g_ntramps >= MAX_TRAMPS) {
        pthread_mutex_unlock(&g_tramp_mu);
        sh_log("[FATAL] mono_bridge: trampoline pool exhausted (%d)", MAX_TRAMPS);
        abort();
    }
    int idx = g_ntramps++;
    g_tramps[idx].guest_va = guest_va;
    g_tramps[idx].hits = 0;
    snprintf(g_tramps[idx].name, sizeof(g_tramps[idx].name), "%s", name ? name : "?");
    pthread_mutex_unlock(&g_tramp_mu);
    return sh_mono_tramp_table + (size_t)idx * sh_mono_tramp_stride;
}

void sh_mono_tramp_dispatch(uint32_t slot, mono_tramp_frame_t *f)
{
    if (slot >= (uint32_t)g_ntramps) return;
    TrampEntry *e = &g_tramps[slot];
    e->hits++;

    SeCpu *c = sh_cpu();
    uint64_t saved_r[16];
    uint8_t  saved_xmm[16][16];
    memcpy(saved_r, c->r, sizeof(saved_r));
    memcpy(saved_xmm, c->xmm, sizeof(saved_xmm));

    /* Reserve space on guest stack for up to 30 stack arguments (16-byte aligned before CALL) */
    uint64_t sp = (c->r[SH_RSP] - 256) & ~15ULL;
    c->r[SH_RSP] = sp;

#if defined(__x86_64__)
    /* Host ABI is identical to guest SysV x86-64 ABI! */
    c->r[SH_RDI] = f->gp[0];
    c->r[SH_RSI] = f->gp[1];
    c->r[SH_RDX] = f->gp[2];
    c->r[SH_RCX] = f->gp[3];
    c->r[SH_R8]  = f->gp[4];
    c->r[SH_R9]  = f->gp[5];
    for (int i = 0; i < 8; i++) {
        memset(c->xmm[i], 0, 16);
        memcpy(c->xmm[i], &f->fp[i], 8);
    }
    /* Copy up to 24 caller stack qwords */
    if (f->stack) {
        memcpy((void *)(uintptr_t)sp, f->stack, 192);
    }
    sh_call_guest_cpu(c, e->guest_va);
    f->ret_gp[0] = c->r[SH_RAX];
    f->ret_gp[1] = c->r[SH_RDX];
    memcpy(&f->ret_fp[0], c->xmm[0], 8);
    memcpy(&f->ret_fp[1], c->xmm[1], 8);
#elif defined(__aarch64__)
    /* AAPCS64 -> SysV x86-64:
     * x0..x5 -> rdi,rsi,rdx,rcx,r8,r9
     * x6,x7 -> stack[0], stack[1], then host stack[0..23] -> stack[2..25]
     * d0..d7 -> xmm0..xmm7 (low 64 bits)
     */
    c->r[SH_RDI] = f->gp[0];
    c->r[SH_RSI] = f->gp[1];
    c->r[SH_RDX] = f->gp[2];
    c->r[SH_RCX] = f->gp[3];
    c->r[SH_R8]  = f->gp[4];
    c->r[SH_R9]  = f->gp[5];
    uint64_t *gst = (uint64_t *)(uintptr_t)sp;
    gst[0] = f->gp[6];
    gst[1] = f->gp[7];
    if (f->stack) {
        memcpy(gst + 2, f->stack, 192);
    }
    for (int i = 0; i < 8; i++) {
        memset(c->xmm[i], 0, 16);
        memcpy(c->xmm[i], &f->fp[i], 8);
    }
    sh_call_guest_cpu(c, e->guest_va);
    f->ret_gp[0] = c->r[SH_RAX];
    f->ret_gp[1] = c->r[SH_RDX];
    memcpy(&f->ret_fp[0], c->xmm[0], 8);
    memcpy(&f->ret_fp[1], c->xmm[1], 8);
#endif

    memcpy(c->r, saved_r, sizeof(saved_r));
    memcpy(c->xmm, saved_xmm, sizeof(saved_xmm));
}

/* ============================================================================
 * Special mono_* wrappers (callbacks & icall registration)
 * ============================================================================ */
static int32_t shim_mono_add_internal_call(SeCpu *c)
{
    typedef void (*Fn)(const char *, const void *);
    static Fn real_fn = NULL;
    if (!real_fn) real_fn = (Fn)mono_sym("mono_add_internal_call");
    const char *name = (const char *)(uintptr_t)ARG0(c);
    uint64_t guest_fn = ARG1(c);
    if (real_fn && name && guest_fn) {
        void *tramp = alloc_trampoline(name, guest_fn);
        real_fn(name, tramp);
    }
    return sh_ret_void(c);
}

/* Native C# P/Invoke fallback resolver (CSteamworks / steam_api / MonoPosixHelper) */
extern void *sh_steam_native_sym(const char *name);

/* Clean-room System.IO.Compression.DeflateStreamNative helpers over system zlib */
typedef int (*sh_z_io_fn)(unsigned char *buf, int len, void *gchandle);
typedef struct {
    z_stream   zs;
    unsigned char buf[4096];
    sh_z_io_fn fn;
    void      *gchandle;
    int        compress;
    int        eof;
    uint32_t   total_in;
} ShZStream;

static ShZStream *sh_z_create(int compress, unsigned char gzip, sh_z_io_fn fn, void *gchandle)
{
    if (!fn) return NULL;
    ShZStream *s = (ShZStream *)calloc(1, sizeof(ShZStream));
    if (!s) return NULL;
    int rc = compress
        ? deflateInit2(&s->zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, gzip ? 31 : -15, 8, Z_DEFAULT_STRATEGY)
        : inflateInit2(&s->zs, gzip ? 31 : -15);
    if (rc != Z_OK) { free(s); return NULL; }
    s->fn = fn;
    s->gchandle = gchandle;
    s->compress = compress;
    s->zs.next_out = s->buf;
    s->zs.avail_out = sizeof(s->buf);
    return s;
}

static int sh_z_write_managed(ShZStream *s)
{
    if (s->zs.avail_out != sizeof(s->buf)) {
        int n = s->fn(s->buf, (int)(sizeof(s->buf) - s->zs.avail_out), s->gchandle);
        s->zs.next_out = s->buf;
        s->zs.avail_out = sizeof(s->buf);
        if (n < 0) return -11;
    }
    return 0;
}

static int sh_z_flush_ex(ShZStream *s, int is_final)
{
    if (!s || !s->compress) return 0;
    if (!is_final && s->zs.avail_in != 0) {
        int st = deflate(&s->zs, Z_PARTIAL_FLUSH);
        if (st != Z_OK && st != Z_STREAM_END) return st;
    }
    return sh_z_write_managed(s);
}

static int sh_z_flush(ShZStream *s) { return sh_z_flush_ex(s, 0); }

static int sh_z_close(ShZStream *s)
{
    if (!s) return -10;
    int status = 0;
    if (s->compress) {
        if (s->zs.total_in > 0) {
            int fs = 0;
            do {
                status = deflate(&s->zs, Z_FINISH);
                fs = sh_z_flush_ex(s, 1);
            } while (status == Z_OK);
            if (status == Z_STREAM_END) status = fs;
        }
        deflateEnd(&s->zs);
    } else {
        inflateEnd(&s->zs);
    }
    free(s);
    return status;
}

static int sh_z_read(ShZStream *s, unsigned char *buf, int len)
{
    if (!s || !buf || len < 0) return -10;
    if (s->eof) return 0;
    s->zs.next_out = buf;
    s->zs.avail_out = (uInt)len;
    while (s->zs.avail_out > 0) {
        if (s->zs.avail_in == 0) {
            int n = s->fn(s->buf, (int)sizeof(s->buf), s->gchandle);
            if (n < 0) n = 0;
            s->total_in += (uint32_t)n;
            s->zs.next_in = s->buf;
            s->zs.avail_in = (uInt)n;
        }
        if (s->zs.avail_in == 0 && s->zs.total_in == 0) return 0;
        int st = inflate(&s->zs, Z_SYNC_FLUSH);
        if (st == Z_STREAM_END) { s->eof = 1; break; }
        if (st == Z_BUF_ERROR && s->total_in == (uint32_t)s->zs.total_in) { s->eof = 1; break; }
        if (st != Z_OK) return st;
    }
    return len - (int)s->zs.avail_out;
}

static int sh_z_write(ShZStream *s, unsigned char *buf, int len)
{
    if (!s || !buf || len < 0) return -10;
    if (s->eof) return -11;
    s->zs.next_in = buf;
    s->zs.avail_in = (uInt)len;
    while (s->zs.avail_in > 0) {
        if (s->zs.avail_out == 0) {
            s->zs.next_out = s->buf;
            s->zs.avail_out = sizeof(s->buf);
        }
        int st = deflate(&s->zs, Z_NO_FLUSH);
        if (st != Z_OK && st != Z_STREAM_END) return st;
        if (s->zs.avail_out == 0) {
            int n = sh_z_write_managed(s);
            if (n < 0) return n;
        }
    }
    return len;
}

static void *dl_fb_open(const char *name, int flags, char **err, void *ud)
{
    (void)flags; (void)err; (void)ud;
    if (!name) return NULL;
    if (strstr(name, "CSteamworks") || strstr(name, "steam_api") || strstr(name, "sh_steam_stub"))
        return (void *)0x57EA0001ULL;
    if (strstr(name, "MonoPosixHelper"))
        return (void *)0x57EA0002ULL;
    return NULL;
}

static void *dl_fb_sym(void *handle, const char *name, char **err, void *ud)
{
    (void)err; (void)ud;
    if (handle == (void *)0x57EA0001ULL) {
        return sh_steam_native_sym(name);
    }
    if (handle == (void *)0x57EA0002ULL && name) {
        if (strcmp(name, "CreateZStream") == 0) return (void *)sh_z_create;
        if (strcmp(name, "CloseZStream")  == 0) return (void *)sh_z_close;
        if (strcmp(name, "Flush")         == 0) return (void *)sh_z_flush;
        if (strcmp(name, "ReadZStream")   == 0) return (void *)sh_z_read;
        if (strcmp(name, "WriteZStream")  == 0) return (void *)sh_z_write;
    }
    return NULL;
}

static void *dl_fb_close(void *handle, void *ud) { (void)handle; (void)ud; return NULL; }

static int g_dl_fb_registered = 0;

typedef void (*GcPushRootsFn)(void);
typedef void (*GcPushAllFn)(void *, void *);
static GcPushRootsFn g_prev_gc_push_roots = NULL;
static GcPushAllFn   g_gc_push_all_eager  = NULL;

static void sh_boehm_push_roots(void)
{
    if (g_prev_gc_push_roots) g_prev_gc_push_roots();
    if (g_gc_push_all_eager) sh_gc_push_guest_roots(g_gc_push_all_eager);
}

static int32_t shim_mono_jit_init_version(SeCpu *c)
{
    typedef void *(*Fn)(const char *, const char *);
    typedef void *(*RegFn)(void *, void *, void *, void *);
    Fn real_fn = (Fn)mono_sym("mono_jit_init_version");
    if (!g_dl_fb_registered) {
        g_dl_fb_registered = 1;
        RegFn reg = (RegFn)mono_sym("mono_dl_fallback_register");
        if (reg) reg((void *)dl_fb_open, (void *)dl_fb_sym, (void *)dl_fb_close, NULL);
        typedef void (*DllMapFn)(void *, const char *, const char *, const char *, const char *);
        DllMapFn dm = (DllMapFn)mono_sym("mono_dllmap_insert");
        if (dm) {
            dm(NULL, "CSteamworks", NULL, "libsh_steam_stub.so", NULL);
            dm(NULL, "libCSteamworks.so", NULL, "libsh_steam_stub.so", NULL);
            dm(NULL, "steam_api", NULL, "libsh_steam_stub.so", NULL);
            dm(NULL, "libsteam_api.so", NULL, "libsh_steam_stub.so", NULL);
            dm(NULL, "MonoPosixHelper", NULL, "libMonoPosixHelper.so", NULL);
        }
    }
    const char *domain = (const char *)(uintptr_t)ARG0(c);
    const char *ver    = (const char *)(uintptr_t)ARG1(c);
    sh_log("[MONO] mono_jit_init_version(%s, %s)", domain ? domain : "?", ver ? ver : "?");
    void *res = real_fn ? real_fn(domain, ver) : NULL;
    /* Chain Boehm GC root callback so GC scans guest x86-64 stacks, registers, and UnityPlayer .data/.bss */
    if (!g_gc_push_all_eager) {
        typedef GcPushRootsFn (*GetFn)(void);
        typedef void (*SetFn)(GcPushRootsFn);
        GetFn get_r = (GetFn)mono_sym("GC_get_push_other_roots");
        SetFn set_r = (SetFn)mono_sym("GC_set_push_other_roots");
        GcPushAllFn push_e = (GcPushAllFn)mono_sym("GC_push_all_eager");
        if (get_r && set_r && push_e) {
            g_gc_push_all_eager = push_e;
            g_prev_gc_push_roots = get_r();
            set_r(sh_boehm_push_roots);
            sh_log("[MONO] registered Boehm GC guest-stack + ELF root scanner");
        }
    }
    return sh_ret(c, (uint64_t)(uintptr_t)res);
}

/* Callback-taking mono_* APIs wrapped via static trampolines */
static int32_t shim_mono_cb_arg0(SeCpu *c)
{
    /* void fn(cb) or void fn(cb, user_data) */
    typedef uint64_t (*Fn2)(uint64_t, uint64_t);
    Fn2 fn = (Fn2)sh_thunk_ctx(c->rip);
    uint64_t cb = ARG0(c);
    void *tramp = cb ? alloc_trampoline(sh_thunk_name(c->rip), cb) : NULL;
    uint64_t r = fn ? fn((uint64_t)(uintptr_t)tramp, ARG1(c)) : 0;
    return sh_ret(c, r);
}

static int32_t shim_mono_unity_liveness_begin(SeCpu *c)
{
    typedef void *(*Fn6)(void *, int, void *, void *, void *, void *);
    Fn6 fn = (Fn6)sh_thunk_ctx(c->rip);
    void *t_cb = ARG2(c) ? alloc_trampoline("liveness_cb", ARG2(c)) : NULL;
    void *t_ws = ARG4(c) ? alloc_trampoline("liveness_ws", ARG4(c)) : NULL;
    void *t_we = ARG5(c) ? alloc_trampoline("liveness_we", ARG5(c)) : NULL;
    void *r = fn ? fn((void *)(uintptr_t)ARG0(c), (int)ARG1(c), t_cb, (void *)(uintptr_t)ARG3(c), t_ws, t_we) : NULL;
    return sh_ret(c, (uint64_t)(uintptr_t)r);
}

static int32_t shim_mono_unity_liveness_alloc(SeCpu *c)
{
    typedef void *(*Fn4)(void *, int, void *, void *);
    Fn4 fn = (Fn4)sh_thunk_ctx(c->rip);
    void *t_cb = ARG2(c) ? alloc_trampoline("liveness_alloc_cb", ARG2(c)) : NULL;
    void *r = fn ? fn((void *)(uintptr_t)ARG0(c), (int)ARG1(c), t_cb, (void *)(uintptr_t)ARG3(c)) : NULL;
    return sh_ret(c, (uint64_t)(uintptr_t)r);
}

static int32_t shim_mono_dl_fallback_register(SeCpu *c)
{
    typedef void *(*Fn4)(void *, void *, void *, void *);
    Fn4 fn = (Fn4)sh_thunk_ctx(c->rip);
    void *t_load  = ARG0(c) ? alloc_trampoline("dl_fb_load",  ARG0(c)) : NULL;
    void *t_sym   = ARG1(c) ? alloc_trampoline("dl_fb_sym",   ARG1(c)) : NULL;
    void *t_close = ARG2(c) ? alloc_trampoline("dl_fb_close", ARG2(c)) : NULL;
    void *r = fn ? fn(t_load, t_sym, t_close, (void *)(uintptr_t)ARG3(c)) : NULL;
    return sh_ret(c, (uint64_t)(uintptr_t)r);
}

static int32_t shim_mono_noop(SeCpu *c) { return sh_ret(c, 0); }

/* Generic 0..8 integer/pointer forwarder for all standard mono_* C API calls */
static int32_t shim_mono_generic(SeCpu *c)
{
    typedef uint64_t (*Fn8)(uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t);
    Fn8 fn = (Fn8)sh_thunk_ctx(c->rip);
    if (!fn) return sh_ret(c, 0);
    uint64_t r = fn(ARG0(c), ARG1(c), ARG2(c), ARG3(c), ARG4(c), ARG5(c), SARG(c, 0), SARG(c, 1));
    return sh_ret(c, r);
}

uint64_t sh_mono_dlsym(const char *name)
{
    if (!name) return 0;
    if (strcmp(name, "mono_add_internal_call") == 0)
        return sh_register_thunk(name, shim_mono_add_internal_call);
    if (strcmp(name, "mono_jit_init_version") == 0)
        return sh_register_thunk(name, shim_mono_jit_init_version);
    /* Ignore vprintf/log/profiler/unitytls callbacks that pass va_list or struct tables across ABIs */
    if (strcmp(name, "mono_unity_set_vprintf_func") == 0 ||
        strcmp(name, "mono_trace_set_log_handler") == 0 ||
        strcmp(name, "mono_trace_set_print_handler") == 0 ||
        strcmp(name, "mono_trace_set_printerr_handler") == 0 ||
        strncmp(name, "mono_profiler_", 14) == 0 ||
        strcmp(name, "mono_unity_install_unitytls_interface") == 0)
        return sh_register_thunk(name, shim_mono_noop);

    void *sym = mono_sym(name);
    if (!sym) return 0;

    if (strcmp(name, "mono_dl_fallback_register") == 0)
        return sh_register_thunk_with_ctx(name, shim_mono_dl_fallback_register, sym);

    if (strcmp(name, "mono_unity_liveness_calculation_begin") == 0)
        return sh_register_thunk_with_ctx(name, shim_mono_unity_liveness_begin, sym);
    if (strcmp(name, "mono_unity_liveness_allocate_struct") == 0)
        return sh_register_thunk_with_ctx(name, shim_mono_unity_liveness_alloc, sym);
    if (strcmp(name, "mono_assembly_foreach") == 0 ||
        strcmp(name, "mono_install_assembly_preload_hook") == 0 ||
        strcmp(name, "mono_install_assembly_search_hook") == 0 ||
        strcmp(name, "mono_install_assembly_load_hook") == 0 ||
        strcmp(name, "mono_unity_set_unhandled_exception_handler") == 0 ||
        strcmp(name, "mono_set_find_plugin_callback") == 0)
        return sh_register_thunk_with_ctx(name, shim_mono_cb_arg0, sym);

    return sh_register_thunk_with_ctx(name, shim_mono_generic, sym);
}
