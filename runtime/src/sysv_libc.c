/*
 * sysv_libc.c - Clean-room SysV x86-64 glibc/POSIX/libm/libpthread/libdl shim layer
 *               for UnityPlayer.so (Unity 2020.3.24f1 Linux x86-64).
 *
 * Works identically on Linux x86-64 host and Android arm64-v8a (Bionic).
 */
#define _GNU_SOURCE
#include "sh_rt.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <ifaddrs.h>
#include <locale.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sched.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include <wchar.h>
#include <wctype.h>

/* ============================================================================
 * SysV x86-64 varargs printf/scanf formatter (works on both x86-64 and ARM64!)
 * ============================================================================ */
typedef struct {
    const SeCpu *c;
    int gp_idx;   /* next GP arg index (0..5 -> rdi,rsi,rdx,rcx,r8,r9; >=6 -> stack) */
    int fp_idx;   /* next FP arg index (0..7 -> xmm0..xmm7; >=8 -> stack) */
    int st_idx;   /* next stack slot index (0..) */
} SysvVa;

static uint64_t va_next_gp(SysvVa *v)
{
    static const int gpregs[6] = { SH_RDI, SH_RSI, SH_RDX, SH_RCX, SH_R8, SH_R9 };
    if (v->gp_idx < 6) return v->c->r[gpregs[v->gp_idx++]];
    return SARG(v->c, v->st_idx++);
}

static double va_next_fp(SysvVa *v)
{
    if (v->fp_idx < 8) return farg_d(v->c, v->fp_idx++);
    uint64_t raw = SARG(v->c, v->st_idx++);
    double d;
    memcpy(&d, &raw, 8);
    return d;
}

static int format_sysv_printf(char *out, size_t cap, const char *fmt, SysvVa *va)
{
    size_t pos = 0;
    if (!fmt) { if (cap) out[0] = 0; return 0; }
    for (const char *p = fmt; *p; ) {
        if (*p != '%') {
            if (pos + 1 < cap) out[pos] = *p;
            pos++; p++;
            continue;
        }
        const char *start = p++;
        if (*p == '%') {
            if (pos + 1 < cap) out[pos] = '%';
            pos++; p++;
            continue;
        }
        char spec[64];
        int si = 0;
        spec[si++] = '%';
        /* flags */
        while (*p && strchr("-+ #0'", *p) && si < 50) spec[si++] = *p++;
        /* width */
        int star_w = 0, wval = 0;
        if (*p == '*') { star_w = 1; wval = (int)va_next_gp(va); p++; spec[si++] = '*'; }
        else while (*p >= '0' && *p <= '9' && si < 50) spec[si++] = *p++;
        /* precision */
        int star_p = 0, pval = 0;
        if (*p == '.') {
            spec[si++] = *p++;
            if (*p == '*') { star_p = 1; pval = (int)va_next_gp(va); p++; spec[si++] = '*'; }
            else while (*p >= '0' && *p <= '9' && si < 50) spec[si++] = *p++;
        }
        /* length */
        int len_l = 0;
        while (*p && strchr("hljztL", *p) && si < 58) {
            if (*p == 'l') len_l++;
            spec[si++] = *p++;
        }
        char conv = *p ? *p++ : 0;
        if (!conv) break;
        spec[si++] = conv;
        spec[si] = 0;

        char tmp[1024];
        int n = 0;
        if (strchr("fFeEgGaA", conv)) {
            double dv = va_next_fp(va);
            if (star_w && star_p) n = snprintf(tmp, sizeof(tmp), spec, wval, pval, dv);
            else if (star_w)      n = snprintf(tmp, sizeof(tmp), spec, wval, dv);
            else if (star_p)      n = snprintf(tmp, sizeof(tmp), spec, pval, dv);
            else                  n = snprintf(tmp, sizeof(tmp), spec, dv);
        } else if (conv == 's' || conv == 'p') {
            void *pv = (void *)(uintptr_t)va_next_gp(va);
            if (conv == 's' && !pv) pv = "(null)";
            if (star_w && star_p) n = snprintf(tmp, sizeof(tmp), spec, wval, pval, pv);
            else if (star_w)      n = snprintf(tmp, sizeof(tmp), spec, wval, pv);
            else if (star_p)      n = snprintf(tmp, sizeof(tmp), spec, pval, pv);
            else                  n = snprintf(tmp, sizeof(tmp), spec, pv);
        } else if (conv == 'n') {
            int *np = (int *)(uintptr_t)va_next_gp(va);
            if (np) *np = (int)pos;
            n = 0;
        } else {
            uint64_t iv = va_next_gp(va);
            if (star_w && star_p) n = snprintf(tmp, sizeof(tmp), spec, wval, pval, iv);
            else if (star_w)      n = snprintf(tmp, sizeof(tmp), spec, wval, iv);
            else if (star_p)      n = snprintf(tmp, sizeof(tmp), spec, pval, iv);
            else                  n = snprintf(tmp, sizeof(tmp), spec, iv);
        }
        (void)start; (void)len_l;
        if (n > 0) {
            for (int i = 0; i < n && i < (int)sizeof(tmp); i++) {
                if (pos + 1 < cap) out[pos] = tmp[i];
                pos++;
            }
        }
    }
    if (cap) out[pos < cap ? pos : cap - 1] = 0;
    return (int)pos;
}

/* Read SysV x86-64 va_list struct (24 bytes: gp_offset(4), fp_offset(4), overflow_arg_area(8), reg_save_area(8)) */
typedef struct {
    uint32_t gp_offset;
    uint32_t fp_offset;
    uint8_t *overflow_arg_area;
    uint8_t *reg_save_area;
} X64VaList;

static int format_x64_valist(char *out, size_t cap, const char *fmt, X64VaList *ap_in)
{
    X64VaList ap = *ap_in;
    size_t pos = 0;
    if (!fmt) { if (cap) out[0] = 0; return 0; }
    for (const char *p = fmt; *p; ) {
        if (*p != '%') {
            if (pos + 1 < cap) out[pos] = *p;
            pos++; p++;
            continue;
        }
        p++;
        if (*p == '%') {
            if (pos + 1 < cap) out[pos] = '%';
            pos++; p++;
            continue;
        }
        char spec[64];
        int si = 0;
        spec[si++] = '%';
        while (*p && strchr("-+ #0'", *p) && si < 50) spec[si++] = *p++;
        int star_w = 0, wval = 0;
        if (*p == '*') {
            star_w = 1; p++; spec[si++] = '*';
            uint64_t v = (ap.gp_offset <= 40) ? *(uint64_t *)(ap.reg_save_area + ap.gp_offset) : *(uint64_t *)ap.overflow_arg_area;
            if (ap.gp_offset <= 40) ap.gp_offset += 8; else ap.overflow_arg_area += 8;
            wval = (int)v;
        } else while (*p >= '0' && *p <= '9' && si < 50) spec[si++] = *p++;
        int star_p = 0, pval = 0;
        if (*p == '.') {
            spec[si++] = *p++;
            if (*p == '*') {
                star_p = 1; p++; spec[si++] = '*';
                uint64_t v = (ap.gp_offset <= 40) ? *(uint64_t *)(ap.reg_save_area + ap.gp_offset) : *(uint64_t *)ap.overflow_arg_area;
                if (ap.gp_offset <= 40) ap.gp_offset += 8; else ap.overflow_arg_area += 8;
                pval = (int)v;
            } else while (*p >= '0' && *p <= '9' && si < 50) spec[si++] = *p++;
        }
        while (*p && strchr("hljztL", *p) && si < 58) spec[si++] = *p++;
        char conv = *p ? *p++ : 0;
        if (!conv) break;
        spec[si++] = conv;
        spec[si] = 0;

        char tmp[1024];
        int n = 0;
        if (strchr("fFeEgGaA", conv)) {
            double dv;
            if (ap.fp_offset <= 160) { memcpy(&dv, ap.reg_save_area + ap.fp_offset, 8); ap.fp_offset += 16; }
            else { memcpy(&dv, ap.overflow_arg_area, 8); ap.overflow_arg_area += 8; }
            if (star_w && star_p) n = snprintf(tmp, sizeof(tmp), spec, wval, pval, dv);
            else if (star_w)      n = snprintf(tmp, sizeof(tmp), spec, wval, dv);
            else if (star_p)      n = snprintf(tmp, sizeof(tmp), spec, pval, dv);
            else                  n = snprintf(tmp, sizeof(tmp), spec, dv);
        } else {
            uint64_t iv;
            if (ap.gp_offset <= 40) { iv = *(uint64_t *)(ap.reg_save_area + ap.gp_offset); ap.gp_offset += 8; }
            else { iv = *(uint64_t *)ap.overflow_arg_area; ap.overflow_arg_area += 8; }
            if (conv == 's' && !iv) iv = (uint64_t)(uintptr_t)"(null)";
            if (star_w && star_p) n = snprintf(tmp, sizeof(tmp), spec, wval, pval, iv);
            else if (star_w)      n = snprintf(tmp, sizeof(tmp), spec, wval, iv);
            else if (star_p)      n = snprintf(tmp, sizeof(tmp), spec, pval, iv);
            else                  n = snprintf(tmp, sizeof(tmp), spec, iv);
        }
        if (n > 0) {
            for (int i = 0; i < n && i < (int)sizeof(tmp); i++) {
                if (pos + 1 < cap) out[pos] = tmp[i];
                pos++;
            }
        }
    }
    if (cap) out[pos < cap ? pos : cap - 1] = 0;
    return (int)pos;
}

/* ============================================================================
 * glibc x86-64 struct stat (144 bytes) converter
 * ============================================================================ */
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t  __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atim_sec, st_atim_nsec;
    int64_t  st_mtim_sec, st_mtim_nsec;
    int64_t  st_ctim_sec, st_ctim_nsec;
    int64_t  __glibc_reserved[3];
} X64Stat;
_Static_assert(sizeof(X64Stat) == 144, "X64Stat must be 144 bytes");

static void fill_x64_stat(void *dst, const struct stat *s)
{
    X64Stat *x = (X64Stat *)dst;
    memset(x, 0, sizeof(*x));
    x->st_dev = (uint64_t)s->st_dev;
    x->st_ino = (uint64_t)s->st_ino;
    x->st_nlink = (uint64_t)s->st_nlink;
    x->st_mode = (uint32_t)s->st_mode;
    x->st_uid = (uint32_t)s->st_uid;
    x->st_gid = (uint32_t)s->st_gid;
    x->st_rdev = (uint64_t)s->st_rdev;
    x->st_size = (int64_t)s->st_size;
    x->st_blksize = (int64_t)s->st_blksize;
    x->st_blocks = (int64_t)s->st_blocks;
    x->st_atim_sec = (int64_t)s->st_atim.tv_sec;
    x->st_atim_nsec = (int64_t)s->st_atim.tv_nsec;
    x->st_mtim_sec = (int64_t)s->st_mtim.tv_sec;
    x->st_mtim_nsec = (int64_t)s->st_mtim.tv_nsec;
    x->st_ctim_sec = (int64_t)s->st_ctim.tv_sec;
    x->st_ctim_nsec = (int64_t)s->st_ctim.tv_nsec;
}

/* ============================================================================
 * glibc ctype tables (__ctype_b_loc, __ctype_tolower_loc)
 * ============================================================================ */
static unsigned short g_ctype_b_arr[384];
static int32_t        g_ctype_tolower_arr[384];
static const unsigned short *g_ctype_b_ptr = NULL;
static const int32_t        *g_ctype_tolower_ptr = NULL;

static void init_ctype_tables(void)
{
    if (g_ctype_b_ptr) return;
    for (int i = -128; i < 256; i++) {
        unsigned short m = 0;
        int ch = (i >= 0 && i < 256) ? i : -1;
        if (ch >= 0) {
            if (isupper(ch))  m |= 0x0100;
            if (islower(ch))  m |= 0x0200;
            if (isalpha(ch))  m |= 0x0400;
            if (isdigit(ch))  m |= 0x0800;
            if (isxdigit(ch)) m |= 0x1000;
            if (isspace(ch))  m |= 0x2000;
            if (isprint(ch))  m |= 0x4000;
            if (isgraph(ch))  m |= 0x8000;
            if (isblank(ch))  m |= 0x0001;
            if (iscntrl(ch))  m |= 0x0002;
            if (ispunct(ch))  m |= 0x0004;
            if (isalnum(ch))  m |= 0x0008;
        }
        g_ctype_b_arr[i + 128] = m;
        g_ctype_tolower_arr[i + 128] = (ch >= 0) ? tolower(ch) : i;
    }
    g_ctype_b_ptr = g_ctype_b_arr + 128;
    g_ctype_tolower_ptr = g_ctype_tolower_arr + 128;
}

/* ============================================================================
 * dlopen / dlsym subsystem router
 * ============================================================================ */
enum {
    DL_H_SELF  = 0x7001,
    DL_H_VK    = 0x7002,
    DL_H_X11   = 0x7003,
    DL_H_PULSE = 0x7004,
    DL_H_UDEV  = 0x7005,
    DL_H_MONO  = 0x7006,
    DL_H_STEAM = 0x7007,
    DL_H_LIBC  = 0x7008,
    DL_H_GLX   = 0x7009,
};

static __thread char g_dlerr[256];

void *sh_dlopen_impl(const char *filename, int flags)
{
    (void)flags;
    g_dlerr[0] = 0;
    if (!filename) return (void *)(uintptr_t)DL_H_SELF;
    if (strstr(filename, "libsh_steam_stub"))
        return (void *)(uintptr_t)DL_H_STEAM;
    sh_log("[DL] dlopen(\"%s\", 0x%x)", filename, flags);
    if (strstr(filename, "libvulkan")) return (void *)(uintptr_t)DL_H_VK;
    if (strstr(filename, "libGL.so"))  return (void *)(uintptr_t)DL_H_GLX;
    if (strstr(filename, "libX11") || strstr(filename, "libXext") ||
        strstr(filename, "libXi") || strstr(filename, "libXrandr") ||
        strstr(filename, "libXcursor") || strstr(filename, "libXinerama") ||
        strstr(filename, "libXss") || strstr(filename, "libXxf86vm"))
        return (void *)(uintptr_t)DL_H_X11;
    if (strstr(filename, "libpulse")) return (void *)(uintptr_t)DL_H_PULSE;
    if (strstr(filename, "libudev")) return (void *)(uintptr_t)DL_H_UDEV;
    if (strstr(filename, "libmonobdwgc")) return (void *)(uintptr_t)DL_H_MONO;
    if (strstr(filename, "libCSteamworks") || strstr(filename, "libsteam_api") || strstr(filename, "libsh_steam_stub"))
        return (void *)(uintptr_t)DL_H_STEAM;
    if (strstr(filename, "libc.so") || strstr(filename, "libpthread") || strstr(filename, "libm.so") || strstr(filename, "librt.so"))
        return (void *)(uintptr_t)DL_H_LIBC;
    if (strstr(filename, "UnityPlayer.so")) return (void *)(uintptr_t)DL_H_SELF;
    /* Deliberately fail ALSA, ScreenSelector, GL/EGL so Unity chooses Vulkan + PulseAudio Simple! */
    snprintf(g_dlerr, sizeof(g_dlerr), "library not available: %s", filename);
    return NULL;
}

uint64_t sh_resolve_dl_sym(void *handle, const char *name)
{
    if (!name) return 0;
    uintptr_t h = (uintptr_t)handle;
    if (h == DL_H_VK)    return sh_vk_dlsym(name);
    if (h == DL_H_GLX)   return sh_glx_dlsym(name);
    if (h == DL_H_X11)   return sh_x11_dlsym(name);
    if (h == DL_H_PULSE) return sh_pulse_dlsym(name);
    if (h == DL_H_UDEV)  return sh_udev_dlsym(name);
    if (h == DL_H_MONO)  return sh_mono_dlsym(name);
    if (h == DL_H_STEAM) return sh_steam_dlsym(name);
    if (h == DL_H_SELF || handle == RTLD_DEFAULT || handle == RTLD_NEXT) {
        uint64_t va = sh_elf_find_export(name);
        if (va) return va;
    }
    int is_data = 0; void *da = NULL;
    uint64_t va = sh_resolve_libc_sym(name, &is_data, &da);
    if (is_data) return (uint64_t)(uintptr_t)da;
    return va;
}

int sh_dlclose_impl(void *handle) { (void)handle; return 0; }
const char *sh_dlerror_impl(void) { return g_dlerr[0] ? g_dlerr : NULL; }

/* ============================================================================
 * Generic wrappers & special libc/pthread/math/stdio shims
 * ============================================================================ */
static int32_t wrap_generic_i6(SeCpu *c)
{
    typedef uint64_t (*Fn6)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    Fn6 fn = (Fn6)sh_thunk_ctx(c->rip);
    return sh_ret(c, fn(ARG0(c), ARG1(c), ARG2(c), ARG3(c), ARG4(c), ARG5(c)));
}

static int32_t wrap_f1_d(SeCpu *c) { typedef double (*F)(double); F fn = (F)sh_thunk_ctx(c->rip); return sh_ret_d(c, fn(farg_d(c, 0))); }
static int32_t wrap_f2_d(SeCpu *c) { typedef double (*F)(double, double); F fn = (F)sh_thunk_ctx(c->rip); return sh_ret_d(c, fn(farg_d(c, 0), farg_d(c, 1))); }
static int32_t wrap_f1_f(SeCpu *c) { typedef float  (*F)(float);  F fn = (F)sh_thunk_ctx(c->rip); return sh_ret_f(c, fn(farg_f(c, 0))); }
static int32_t wrap_f2_f(SeCpu *c) { typedef float  (*F)(float, float); F fn = (F)sh_thunk_ctx(c->rip); return sh_ret_f(c, fn(farg_f(c, 0), farg_f(c, 1))); }

static int32_t shim_modf(SeCpu *c)   { return sh_ret_d(c, modf(farg_d(c, 0), (double *)(uintptr_t)ARG0(c))); }
static int32_t shim_modff(SeCpu *c)  { return sh_ret_f(c, modff(farg_f(c, 0), (float *)(uintptr_t)ARG0(c))); }
static int32_t shim_frexp(SeCpu *c)  { return sh_ret_d(c, frexp(farg_d(c, 0), (int *)(uintptr_t)ARG0(c))); }
static int32_t shim_ldexp(SeCpu *c)  { return sh_ret_d(c, ldexp(farg_d(c, 0), (int)ARG0(c))); }
static int32_t shim_scalbn(SeCpu *c) { return sh_ret_d(c, scalbn(farg_d(c, 0), (int)ARG0(c))); }
static int32_t shim_difftime(SeCpu *c){ return sh_ret_d(c, difftime((time_t)ARG0(c), (time_t)ARG1(c))); }
static int32_t shim_atof(SeCpu *c)   { return sh_ret_d(c, atof((const char *)(uintptr_t)ARG0(c))); }
static int32_t shim_strtod(SeCpu *c) { return sh_ret_d(c, strtod((const char *)(uintptr_t)ARG0(c), (char **)(uintptr_t)ARG1(c))); }
static int32_t shim_strtod_l(SeCpu *c){ return sh_ret_d(c, strtod((const char *)(uintptr_t)ARG0(c), (char **)(uintptr_t)ARG1(c))); }
static int32_t shim_strtof_l(SeCpu *c){ return sh_ret_f(c, strtof((const char *)(uintptr_t)ARG0(c), (char **)(uintptr_t)ARG1(c))); }
static int32_t shim_sincos(SeCpu *c) {
    double x = farg_d(c, 0);
    double *sp = (double *)(uintptr_t)ARG0(c), *cp = (double *)(uintptr_t)ARG1(c);
    if (sp) *sp = sin(x);
    if (cp) *cp = cos(x);
    return sh_ret_void(c);
}
static int32_t shim_sincosf(SeCpu *c) {
    float x = farg_f(c, 0);
    float *sp = (float *)(uintptr_t)ARG0(c), *cp = (float *)(uintptr_t)ARG1(c);
    if (sp) *sp = sinf(x);
    if (cp) *cp = cosf(x);
    return sh_ret_void(c);
}

/* ---- Printf / Scanf family ---- */
static int32_t shim_printf(SeCpu *c) {
    char buf[4096]; SysvVa va = { c, 1, 0, 0 };
    int n = format_sysv_printf(buf, sizeof(buf), (const char *)(uintptr_t)ARG0(c), &va);
    fputs(buf, stdout); fflush(stdout);
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_printf_chk(SeCpu *c) {
    char buf[4096]; SysvVa va = { c, 2, 0, 0 };
    int n = format_sysv_printf(buf, sizeof(buf), (const char *)(uintptr_t)ARG1(c), &va);
    fputs(buf, stdout); fflush(stdout);
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_fprintf(SeCpu *c) {
    FILE *f = (FILE *)(uintptr_t)ARG0(c);
    char buf[4096]; SysvVa va = { c, 2, 0, 0 };
    int n = format_sysv_printf(buf, sizeof(buf), (const char *)(uintptr_t)ARG1(c), &va);
    if (f) { fputs(buf, f); fflush(f); }
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_fprintf_chk(SeCpu *c) {
    FILE *f = (FILE *)(uintptr_t)ARG0(c);
    char buf[4096]; SysvVa va = { c, 3, 0, 0 };
    int n = format_sysv_printf(buf, sizeof(buf), (const char *)(uintptr_t)ARG2(c), &va);
    if (f) { fputs(buf, f); fflush(f); }
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_sprintf(SeCpu *c) {
    SysvVa va = { c, 2, 0, 0 };
    int n = format_sysv_printf((char *)(uintptr_t)ARG0(c), 65536, (const char *)(uintptr_t)ARG1(c), &va);
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_sprintf_chk(SeCpu *c) {
    size_t cap = (size_t)ARG2(c); if (cap == (size_t)-1 || cap == 0) cap = 65536;
    SysvVa va = { c, 4, 0, 0 };
    int n = format_sysv_printf((char *)(uintptr_t)ARG0(c), cap, (const char *)(uintptr_t)ARG3(c), &va);
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_snprintf(SeCpu *c) {
    SysvVa va = { c, 3, 0, 0 };
    int n = format_sysv_printf((char *)(uintptr_t)ARG0(c), (size_t)ARG1(c), (const char *)(uintptr_t)ARG2(c), &va);
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_snprintf_chk(SeCpu *c) {
    SysvVa va = { c, 5, 0, 0 };
    int n = format_sysv_printf((char *)(uintptr_t)ARG0(c), (size_t)ARG1(c), (const char *)(uintptr_t)ARG4(c), &va);
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_vsnprintf(SeCpu *c) {
    X64VaList *ap = (X64VaList *)(uintptr_t)ARG3(c);
    int n = ap ? format_x64_valist((char *)(uintptr_t)ARG0(c), (size_t)ARG1(c), (const char *)(uintptr_t)ARG2(c), ap) : 0;
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_vsnprintf_chk(SeCpu *c) {
    X64VaList *ap = (X64VaList *)(uintptr_t)ARG5(c);
    int n = ap ? format_x64_valist((char *)(uintptr_t)ARG0(c), (size_t)ARG1(c), (const char *)(uintptr_t)ARG4(c), ap) : 0;
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_vfprintf(SeCpu *c) {
    FILE *f = (FILE *)(uintptr_t)ARG0(c);
    X64VaList *ap = (X64VaList *)(uintptr_t)ARG2(c);
    char buf[4096];
    int n = ap ? format_x64_valist(buf, sizeof(buf), (const char *)(uintptr_t)ARG1(c), ap) : 0;
    if (f) { fputs(buf, f); fflush(f); }
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_vfprintf_chk(SeCpu *c) {
    FILE *f = (FILE *)(uintptr_t)ARG0(c);
    X64VaList *ap = (X64VaList *)(uintptr_t)ARG3(c);
    char buf[4096];
    int n = ap ? format_x64_valist(buf, sizeof(buf), (const char *)(uintptr_t)ARG2(c), ap) : 0;
    if (f) { fputs(buf, f); fflush(f); }
    return sh_ret(c, (uint64_t)n);
}
static int32_t shim_sscanf(SeCpu *c) {
    const char *str = (const char *)(uintptr_t)ARG0(c);
    const char *fmt = (const char *)(uintptr_t)ARG1(c);
    /* Support up to 8 output pointer args directly */
    int n = sscanf(str, fmt,
                   (void *)(uintptr_t)ARG2(c), (void *)(uintptr_t)ARG3(c),
                   (void *)(uintptr_t)ARG4(c), (void *)(uintptr_t)ARG5(c),
                   (void *)(uintptr_t)SARG(c, 0), (void *)(uintptr_t)SARG(c, 1),
                   (void *)(uintptr_t)SARG(c, 2), (void *)(uintptr_t)SARG(c, 3));
    return sh_ret(c, (uint64_t)(int64_t)n);
}
static int32_t shim_fscanf(SeCpu *c) {
    FILE *f = (FILE *)(uintptr_t)ARG0(c);
    const char *fmt = (const char *)(uintptr_t)ARG1(c);
    int n = fscanf(f, fmt,
                   (void *)(uintptr_t)ARG2(c), (void *)(uintptr_t)ARG3(c),
                   (void *)(uintptr_t)ARG4(c), (void *)(uintptr_t)ARG5(c));
    return sh_ret(c, (uint64_t)(int64_t)n);
}

/* ---- Stat / File / Path shims ---- */
static int32_t shim_xstat(SeCpu *c) {
    const char *path = (const char *)(uintptr_t)ARG1(c);
    if (sh_evdev_is_path(path)) {
        if (ARG2(c)) sh_evdev_fill_stat((void *)(uintptr_t)ARG2(c));
        return sh_ret(c, 0);
    }
    struct stat st;
    int r = stat(path, &st);
    if (r == 0 && ARG2(c)) fill_x64_stat((void *)(uintptr_t)ARG2(c), &st);
    return sh_ret(c, (uint64_t)(int64_t)r);
}
static int32_t shim_lxstat(SeCpu *c) {
    const char *path = (const char *)(uintptr_t)ARG1(c);
    if (sh_evdev_is_path(path)) {
        if (ARG2(c)) sh_evdev_fill_stat((void *)(uintptr_t)ARG2(c));
        return sh_ret(c, 0);
    }
    struct stat st;
    int r = lstat(path, &st);
    if (r == 0 && ARG2(c)) fill_x64_stat((void *)(uintptr_t)ARG2(c), &st);
    return sh_ret(c, (uint64_t)(int64_t)r);
}
static int32_t shim_fxstat(SeCpu *c) {
    int fd = (int)ARG1(c);
    if (sh_evdev_is_fd(fd)) {
        if (ARG2(c)) sh_evdev_fill_stat((void *)(uintptr_t)ARG2(c));
        return sh_ret(c, 0);
    }
    struct stat st;
    int r = fstat(fd, &st);
    if (r == 0 && ARG2(c)) fill_x64_stat((void *)(uintptr_t)ARG2(c), &st);
    return sh_ret(c, (uint64_t)(int64_t)r);
}
static int32_t shim_realpath(SeCpu *c) {
    const char *path = (const char *)(uintptr_t)ARG0(c);
    char *resolved = (char *)(uintptr_t)ARG1(c);
    if (path && strcmp(path, "/proc/self/exe") == 0) {
        char fake[1200];
        snprintf(fake, sizeof(fake), "%s/SUPERHOT.x86_64", sh_gamedir);
        if (resolved) { strcpy(resolved, fake); return sh_ret(c, (uint64_t)(uintptr_t)resolved); }
        return sh_ret(c, (uint64_t)(uintptr_t)strdup(fake));
    }
    return sh_ret(c, (uint64_t)(uintptr_t)realpath(path, resolved));
}
static int32_t shim_readlink(SeCpu *c) {
    const char *path = (const char *)(uintptr_t)ARG0(c);
    char *buf = (char *)(uintptr_t)ARG1(c);
    size_t sz = (size_t)ARG2(c);
    if (path && (strcmp(path, "/proc/self/exe") == 0 || strstr(path, "/exe") != NULL)) {
        char fake[1200];
        snprintf(fake, sizeof(fake), "%s/SUPERHOT.x86_64", sh_gamedir);
        size_t len = strlen(fake);
        if (len > sz) len = sz;
        memcpy(buf, fake, len);
        return sh_ret(c, (uint64_t)len);
    }
    return sh_ret(c, (uint64_t)readlink(path, buf, sz));
}
static int translate_x64_open_flags(int xf)
{
    int hf = xf & 3; /* O_RDONLY / O_WRONLY / O_RDWR */
    if (xf & 00000100) hf |= O_CREAT;
    if (xf & 00000200) hf |= O_EXCL;
    if (xf & 00000400) hf |= O_NOCTTY;
    if (xf & 00001000) hf |= O_TRUNC;
    if (xf & 00002000) hf |= O_APPEND;
    if (xf & 00004000) hf |= O_NONBLOCK;
    if (xf & 00010000) hf |= O_DSYNC;
#ifdef O_DIRECT
    if (xf & 00040000) hf |= O_DIRECT;
#endif
    if (xf & 00200000) hf |= O_DIRECTORY;
    if (xf & 00400000) hf |= O_NOFOLLOW;
#ifdef O_NOATIME
    if (xf & 01000000) hf |= O_NOATIME;
#endif
    if (xf & 02000000) hf |= O_CLOEXEC;
    if (xf & 04010000) hf |= O_SYNC;
    return hf;
}

static int32_t shim_open(SeCpu *c) {
    const char *path = (const char *)(uintptr_t)ARG0(c);
    if (sh_evdev_is_path(path)) {
        return sh_ret(c, (uint64_t)(int64_t)sh_evdev_open());
    }
    int flags = translate_x64_open_flags((int)ARG1(c));
    mode_t mode = (mode_t)ARG2(c);
    return sh_ret(c, (uint64_t)(int64_t)open(path, flags, mode));
}
static int32_t shim_close(SeCpu *c) {
    int fd = (int)ARG0(c);
    if (sh_evdev_is_fd(fd)) {
        return sh_ret(c, (uint64_t)(int64_t)sh_evdev_close(fd));
    }
    return sh_ret(c, (uint64_t)(int64_t)close(fd));
}

/* Clean-room iconv shim (Bionic iconv lacks full charset tables and can loop SDL_iconv_string) */
typedef struct {
    int to_kind;   /* 0=utf8/ascii, 1=utf16le, 2=utf32le */
    int from_kind; /* 0=utf8/ascii, 1=utf16le, 2=utf32le */
} ShIconv;

static int parse_iconv_enc(const char *s)
{
    if (!s) return 0;
    if (strstr(s, "32") || strstr(s, "UCS-4") || strstr(s, "UCS4")) return 2;
    if (strstr(s, "16") || strstr(s, "UCS-2") || strstr(s, "UCS2")) return 1;
    return 0;
}

static int32_t shim_iconv_open(SeCpu *c)
{
    const char *tocode   = (const char *)(uintptr_t)ARG0(c);
    const char *fromcode = (const char *)(uintptr_t)ARG1(c);
    ShIconv *ic = (ShIconv *)calloc(1, sizeof(ShIconv));
    ic->to_kind   = parse_iconv_enc(tocode);
    ic->from_kind = parse_iconv_enc(fromcode);
    return sh_ret(c, (uint64_t)(uintptr_t)ic);
}

static int32_t shim_iconv_close(SeCpu *c)
{
    void *ic = (void *)(uintptr_t)ARG0(c);
    if (ic && ic != (void *)(intptr_t)-1) free(ic);
    return sh_ret(c, 0);
}

static int32_t shim_iconv(SeCpu *c)
{
    ShIconv *ic = (ShIconv *)(uintptr_t)ARG0(c);
    const uint8_t **inbuf  = (const uint8_t **)(uintptr_t)ARG1(c);
    size_t *inleft         = (size_t *)(uintptr_t)ARG2(c);
    uint8_t **outbuf       = (uint8_t **)(uintptr_t)ARG3(c);
    size_t *outleft        = (size_t *)(uintptr_t)ARG4(c);
    if (!ic || !inbuf || !*inbuf || !inleft || !outbuf || !*outbuf || !outleft)
        return sh_ret(c, 0);

    while (*inleft > 0) {
        uint32_t cp = 0;
        size_t in_step = 1;
        if (ic->from_kind == 0) {
            uint8_t b0 = (*inbuf)[0];
            if (b0 < 0x80) { cp = b0; in_step = 1; }
            else if ((b0 & 0xE0) == 0xC0 && *inleft >= 2) {
                cp = ((uint32_t)(b0 & 0x1F) << 6) | ((*inbuf)[1] & 0x3F); in_step = 2;
            } else if ((b0 & 0xF0) == 0xE0 && *inleft >= 3) {
                cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)((*inbuf)[1] & 0x3F) << 6) | ((*inbuf)[2] & 0x3F); in_step = 3;
            } else if ((b0 & 0xF8) == 0xF0 && *inleft >= 4) {
                cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)((*inbuf)[1] & 0x3F) << 12) | ((uint32_t)((*inbuf)[2] & 0x3F) << 6) | ((*inbuf)[3] & 0x3F); in_step = 4;
            } else { cp = b0; in_step = 1; }
        } else if (ic->from_kind == 1) {
            if (*inleft < 2) break;
            cp = (uint32_t)(*inbuf)[0] | ((uint32_t)(*inbuf)[1] << 8);
            in_step = 2;
        } else {
            if (*inleft < 4) break;
            memcpy(&cp, *inbuf, 4);
            in_step = 4;
        }

        if (ic->to_kind == 0) {
            uint8_t tmp[4]; size_t olen = 0;
            if (cp < 0x80) { tmp[0] = (uint8_t)cp; olen = 1; }
            else if (cp < 0x800) { tmp[0] = (uint8_t)(0xC0 | (cp >> 6)); tmp[1] = (uint8_t)(0x80 | (cp & 0x3F)); olen = 2; }
            else if (cp < 0x10000) { tmp[0] = (uint8_t)(0xE0 | (cp >> 12)); tmp[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F)); tmp[2] = (uint8_t)(0x80 | (cp & 0x3F)); olen = 3; }
            else { tmp[0] = (uint8_t)(0xF0 | (cp >> 18)); tmp[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F)); tmp[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F)); tmp[3] = (uint8_t)(0x80 | (cp & 0x3F)); olen = 4; }
            if (*outleft < olen) { errno = E2BIG; return sh_ret(c, (uint64_t)-1); }
            memcpy(*outbuf, tmp, olen); *outbuf += olen; *outleft -= olen;
        } else if (ic->to_kind == 1) {
            if (*outleft < 2) { errno = E2BIG; return sh_ret(c, (uint64_t)-1); }
            uint16_t u16 = (uint16_t)(cp & 0xFFFF);
            memcpy(*outbuf, &u16, 2); *outbuf += 2; *outleft -= 2;
        } else {
            if (*outleft < 4) { errno = E2BIG; return sh_ret(c, (uint64_t)-1); }
            memcpy(*outbuf, &cp, 4); *outbuf += 4; *outleft -= 4;
        }
        *inbuf += in_step;
        *inleft -= in_step;
    }
    return sh_ret(c, 0);
}

static int32_t shim_newlocale(SeCpu *c) {
    /* Glibc LC_ALL_MASK (0x1fbf) != Bionic LC_ALL_MASK (0x3f); always return valid C locale */
    (void)c;
    locale_t loc = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    if (!loc) loc = (locale_t)1;
    return sh_ret(c, (uint64_t)(uintptr_t)loc);
}
static int32_t shim_duplocale(SeCpu *c) {
    (void)c;
    locale_t loc = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    if (!loc) loc = (locale_t)1;
    return sh_ret(c, (uint64_t)(uintptr_t)loc);
}
static int32_t shim_freelocale(SeCpu *c) {
    locale_t loc = (locale_t)(uintptr_t)ARG0(c);
    if (loc && loc != (locale_t)1 && loc != LC_GLOBAL_LOCALE) freelocale(loc);
    return sh_ret_void(c);
}
static int32_t shim_uselocale(SeCpu *c) {
    locale_t loc = (locale_t)(uintptr_t)ARG0(c);
    if (loc == (locale_t)1) loc = (locale_t)0;
    locale_t prev = uselocale(loc);
    return sh_ret(c, (uint64_t)(uintptr_t)(prev ? prev : (locale_t)1));
}
static int32_t shim_setlocale(SeCpu *c) {
    (void)c;
    static const char c_loc[] = "C";
    return sh_ret(c, (uint64_t)(uintptr_t)c_loc);
}
static int32_t shim_bcmp(SeCpu *c) {
    return sh_ret(c, (uint64_t)(int64_t)memcmp((const void *)(uintptr_t)ARG0(c), (const void *)(uintptr_t)ARG1(c), (size_t)ARG2(c)));
}
static int32_t shim_getdtablesize(SeCpu *c) { return sh_ret(c, 1024); }
static int32_t shim_fdelt_chk(SeCpu *c) { return sh_ret(c, ARG0(c) / 64u); }
static int32_t shim_udivti3(SeCpu *c) {
    __uint128_t a = ((__uint128_t)ARG1(c) << 64) | ARG0(c);
    __uint128_t b = ((__uint128_t)ARG3(c) << 64) | ARG2(c);
    __uint128_t q = b ? (a / b) : 0;
    c->r[SH_RDX] = (uint64_t)(q >> 64);
    return sh_ret(c, (uint64_t)q);
}
static int32_t shim_fcntl(SeCpu *c) {
    return sh_ret(c, (uint64_t)(int64_t)fcntl((int)ARG0(c), (int)ARG1(c), (long)ARG2(c)));
}
static int32_t shim_ioctl(SeCpu *c) {
    int fd = (int)ARG0(c);
    unsigned long req = (unsigned long)ARG1(c);
    void *arg = (void *)(uintptr_t)ARG2(c);
    if (sh_evdev_is_fd(fd)) {
        return sh_ret(c, (uint64_t)(int64_t)sh_evdev_ioctl(fd, req, arg));
    }
    return sh_ret(c, (uint64_t)(int64_t)ioctl(fd, req, arg));
}
static int32_t shim_statvfs(SeCpu *c) {
    return sh_ret(c, (uint64_t)(int64_t)statvfs((const char *)(uintptr_t)ARG0(c), (struct statvfs *)(uintptr_t)ARG1(c)));
}
static int32_t shim_errno_loc(SeCpu *c) {
    return sh_ret(c, (uint64_t)(uintptr_t)&errno);
}
static int32_t shim_ctype_b_loc(SeCpu *c) {
    init_ctype_tables();
    return sh_ret(c, (uint64_t)(uintptr_t)&g_ctype_b_ptr);
}
static int32_t shim_ctype_tolower_loc(SeCpu *c) {
    init_ctype_tables();
    return sh_ret(c, (uint64_t)(uintptr_t)&g_ctype_tolower_ptr);
}
static int32_t shim_ctype_mb_cur_max(SeCpu *c) { return sh_ret(c, 4); }

/* ---- Guest callback trampolines (pthread_create, pthread_once, qsort, __cxa_atexit) ---- */
typedef struct {
    uint64_t fn_va;
    uint64_t arg;
} GuestThreadArg;

static void *guest_thread_entry(void *p)
{
    GuestThreadArg a = *(GuestThreadArg *)p;
    free(p);
    uint64_t ret = sh_call_guest(a.fn_va, 1, a.arg, 0, 0, 0, 0, 0);
    return (void *)(uintptr_t)ret;
}

static int32_t shim_pthread_create(SeCpu *c)
{
    pthread_t *tid = (pthread_t *)(uintptr_t)ARG0(c);
    const pthread_attr_t *attr = (const pthread_attr_t *)(uintptr_t)ARG1(c);
    GuestThreadArg *a = malloc(sizeof(*a));
    a->fn_va = ARG2(c);
    a->arg   = ARG3(c);
    pthread_attr_t local_attr;
    pthread_attr_init(&local_attr);
    if (attr) {
        size_t ssz = 0;
        if (pthread_attr_getstacksize(attr, &ssz) == 0 && ssz >= 2 * 1024 * 1024)
            pthread_attr_setstacksize(&local_attr, ssz);
        else
            pthread_attr_setstacksize(&local_attr, 4 * 1024 * 1024);
        int ds = 0;
        if (pthread_attr_getdetachstate(attr, &ds) == 0)
            pthread_attr_setdetachstate(&local_attr, ds);
    } else {
        pthread_attr_setstacksize(&local_attr, 4 * 1024 * 1024);
    }
    int r = pthread_create(tid, &local_attr, guest_thread_entry, a);
    pthread_attr_destroy(&local_attr);
    if (r != 0) free(a);
    return sh_ret(c, (uint64_t)(int64_t)r);
}

static int32_t shim_pthread_once(SeCpu *c)
{
    int32_t *ctrl = (int32_t *)(uintptr_t)ARG0(c);
    uint64_t init_fn = ARG1(c);
    if (!ctrl) return sh_ret(c, 0);
    for (;;) {
        int32_t cur = __atomic_load_n(ctrl, __ATOMIC_ACQUIRE);
        if (cur == 2) return sh_ret(c, 0);
        if (cur == 0) {
            int32_t exp = 0;
            if (__atomic_compare_exchange_n(ctrl, &exp, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (init_fn) sh_call_guest(init_fn, 0, 0, 0, 0, 0, 0, 0);
                __atomic_store_n(ctrl, 2, __ATOMIC_RELEASE);
                return sh_ret(c, 0);
            }
        } else {
            sched_yield();
        }
    }
}

static int32_t shim_pthread_key_create(SeCpu *c)
{
    /* Destructor skipped on thread exit (safe; avoids running guest code during Bionic TLS teardown) */
    pthread_key_t *key = (pthread_key_t *)(uintptr_t)ARG0(c);
    int r = pthread_key_create(key, NULL);
    return sh_ret(c, (uint64_t)(int64_t)r);
}

static __thread uint64_t g_qsort_cmp_va = 0;
static int host_qsort_cmp(const void *a, const void *b)
{
    return (int)(int64_t)sh_call_guest(g_qsort_cmp_va, 2, (uint64_t)(uintptr_t)a, (uint64_t)(uintptr_t)b, 0, 0, 0, 0);
}
static int32_t shim_qsort(SeCpu *c)
{
    uint64_t prev = g_qsort_cmp_va;
    g_qsort_cmp_va = ARG3(c);
    qsort((void *)(uintptr_t)ARG0(c), (size_t)ARG1(c), (size_t)ARG2(c), host_qsort_cmp);
    g_qsort_cmp_va = prev;
    return sh_ret_void(c);
}

static int32_t shim_cxa_atexit(SeCpu *c) { (void)c; return sh_ret(c, 0); }
static int32_t shim_tls_get_addr(SeCpu *c) {
    /* ti = { uint64_t ti_module; uint64_t ti_offset; } -> return fs_base - 16 + ti_offset */
    const uint64_t *ti = (const uint64_t *)(uintptr_t)ARG0(c);
    uint64_t off = ti ? ti[1] : 0;
    return sh_ret(c, c->fs_base - 64 + off);
}

static int32_t shim_dlopen(SeCpu *c)  { return sh_ret(c, (uint64_t)(uintptr_t)sh_dlopen_impl((const char *)(uintptr_t)ARG0(c), (int)ARG1(c))); }
static int32_t shim_dlsym(SeCpu *c)   { return sh_ret(c, sh_resolve_dl_sym((void *)(uintptr_t)ARG0(c), (const char *)(uintptr_t)ARG1(c))); }
static int32_t shim_dlclose(SeCpu *c) { return sh_ret(c, (uint64_t)(int64_t)sh_dlclose_impl((void *)(uintptr_t)ARG0(c))); }
static int32_t shim_dlerror(SeCpu *c) { return sh_ret(c, (uint64_t)(uintptr_t)sh_dlerror_impl()); }

static int32_t shim_syscall(SeCpu *c) {
    long num = (long)ARG0(c);
    /* Linux x86-64 syscall numbers -> native host syscall */
    if (num == 186) return sh_ret(c, (uint64_t)syscall(SYS_gettid));
    if (num == 202) {
        long r = syscall(SYS_futex,
                         (void *)(uintptr_t)ARG1(c),
                         (int)ARG2(c),
                         (uint32_t)ARG3(c),
                         (const struct timespec *)(uintptr_t)ARG4(c),
                         (void *)(uintptr_t)ARG5(c),
                         (uint32_t)SARG(c, 0));
        return sh_ret(c, (uint64_t)r);
    }
    if (num == 228) {
        return sh_ret(c, (uint64_t)clock_gettime((clockid_t)ARG1(c), (struct timespec *)(uintptr_t)ARG2(c)));
    }
    if (num == 318) {
        /* SYS_getrandom */
        int fd = open("/dev/urandom", O_RDONLY);
        ssize_t n = -1;
        if (fd >= 0) { n = read(fd, (void *)(uintptr_t)ARG1(c), (size_t)ARG2(c)); close(fd); }
        return sh_ret(c, (uint64_t)n);
    }
    sh_log("[SYSCALL] unhandled x86-64 syscall %ld", num);
    errno = ENOSYS;
    return sh_ret(c, (uint64_t)-1);
}

#define SE_LONGJMP 258
typedef struct {
    uint64_t magic;
    uint64_t rbx, rbp, r12, r13, r14, r15, rsp, rip;
} GuestJmpBuf;

static int32_t shim_setjmp(SeCpu *c) {
    GuestJmpBuf *jb = (GuestJmpBuf *)(uintptr_t)ARG0(c);
    if (jb) {
        jb->magic = 0x53484A4D50425546ULL;
        jb->rbx = c->r[SH_RBX];
        jb->rbp = c->r[SH_RBP];
        jb->r12 = c->r[SH_R12];
        jb->r13 = c->r[SH_R13];
        jb->r14 = c->r[SH_R14];
        jb->r15 = c->r[SH_R15];
        jb->rip = *(const uint64_t *)(uintptr_t)c->r[SH_RSP];
        jb->rsp = c->r[SH_RSP] + 8;
    }
    return sh_ret(c, 0);
}

static int32_t shim_longjmp(SeCpu *c) {
    const GuestJmpBuf *jb = (const GuestJmpBuf *)(uintptr_t)ARG0(c);
    int val = (int)ARG1(c);
    if (!jb || jb->magic != 0x53484A4D50425546ULL) {
        sh_log("[FATAL] invalid guest longjmp buf=%p", (const void *)jb);
        abort();
    }
    c->r[SH_RBX] = jb->rbx;
    c->r[SH_RBP] = jb->rbp;
    c->r[SH_R12] = jb->r12;
    c->r[SH_R13] = jb->r13;
    c->r[SH_R14] = jb->r14;
    c->r[SH_R15] = jb->r15;
    c->r[SH_RSP] = jb->rsp;
    c->rip = jb->rip;
    c->r[SH_RAX] = (uint64_t)(val ? val : 1);
    c->error = SE_LONGJMP;
    return SE_LONGJMP;
}

static int32_t shim_sigaction(SeCpu *c) { (void)c; return sh_ret(c, 0); }
static int32_t shim_signal(SeCpu *c)    { (void)c; return sh_ret(c, 0); }
static int32_t shim_ret0(SeCpu *c)      { return sh_ret(c, 0); }
static int32_t shim_ret_m1(SeCpu *c)    { return sh_ret(c, (uint64_t)-1); }

static int32_t shim_memalign(SeCpu *c) {
    void *p = NULL;
    size_t align = (size_t)ARG0(c), sz = (size_t)ARG1(c);
    if (align < sizeof(void *)) align = sizeof(void *);
    if (posix_memalign(&p, align, sz) != 0) p = NULL;
    return sh_ret(c, (uint64_t)(uintptr_t)p);
}

static int32_t shim_memcpy_chk(SeCpu *c)  { return sh_ret(c, (uint64_t)(uintptr_t)memcpy((void *)(uintptr_t)ARG0(c), (const void *)(uintptr_t)ARG1(c), (size_t)ARG2(c))); }
static int32_t shim_memmove_chk(SeCpu *c) { return sh_ret(c, (uint64_t)(uintptr_t)memmove((void *)(uintptr_t)ARG0(c), (const void *)(uintptr_t)ARG1(c), (size_t)ARG2(c))); }
static int32_t shim_memset_chk(SeCpu *c)  { return sh_ret(c, (uint64_t)(uintptr_t)memset((void *)(uintptr_t)ARG0(c), (int)ARG1(c), (size_t)ARG2(c))); }
static int32_t shim_strcat_chk(SeCpu *c)  { return sh_ret(c, (uint64_t)(uintptr_t)strcat((char *)(uintptr_t)ARG0(c), (const char *)(uintptr_t)ARG1(c))); }
static int32_t shim_stack_chk_fail(SeCpu *c) { sh_log("[FATAL] __stack_chk_fail!"); abort(); return sh_ret_void(c); }
static int32_t shim_rawmemchr(SeCpu *c) {
    const unsigned char *p = (const unsigned char *)(uintptr_t)ARG0(c);
    unsigned char ch = (unsigned char)ARG1(c);
    while (*p != ch) p++;
    return sh_ret(c, (uint64_t)(uintptr_t)p);
}
static int32_t shim_xpg_basename(SeCpu *c){
    char *s = (char *)(uintptr_t)ARG0(c);
    if (!s || !*s) return sh_ret(c, (uint64_t)(uintptr_t)".");
    char *sl = strrchr(s, '/');
    return sh_ret(c, (uint64_t)(uintptr_t)(sl ? sl + 1 : s));
}
static int32_t shim_xpg_strerror_r(SeCpu *c) {
    int err = (int)ARG0(c); char *buf = (char *)(uintptr_t)ARG1(c); size_t sz = (size_t)ARG2(c);
    const char *s = strerror(err);
    if (buf && sz) { strncpy(buf, s ? s : "error", sz - 1); buf[sz - 1] = 0; }
    return sh_ret(c, 0);
}
static int32_t shim_gettext(SeCpu *c)  { return sh_ret(c, ARG0(c)); }
static int32_t shim_dgettext(SeCpu *c) { return sh_ret(c, ARG1(c)); }
static int32_t shim_mmap64(SeCpu *c) {
    void *p = mmap((void *)(uintptr_t)ARG0(c), (size_t)ARG1(c), (int)ARG2(c), (int)ARG3(c), (int)ARG4(c), (off_t)ARG5(c));
    return sh_ret(c, (uint64_t)(uintptr_t)p);
}
static int32_t shim_sysconf(SeCpu *c) {
    long name = (long)ARG0(c);
    /* Map Linux x86-64 sysconf constants to host */
    if (name == 30) return sh_ret(c, (uint64_t)sysconf(_SC_PAGESIZE));       /* _SC_PAGESIZE */
    if (name == 83 || name == 84) return sh_ret(c, (uint64_t)sysconf(_SC_NPROCESSORS_ONLN));
    if (name == 85) return sh_ret(c, (uint64_t)sysconf(_SC_PHYS_PAGES));
    if (name == 2)  return sh_ret(c, (uint64_t)sysconf(_SC_CLK_TCK));
    return sh_ret(c, (uint64_t)sysconf((int)name));
}

/* ============================================================================
 * Symbol resolution table (all 397 undefined imports of UnityPlayer.so)
 * ============================================================================ */
typedef struct { const char *name; SeNtFn64 fn; } CustomSym;
static const CustomSym g_custom[] = {
    { "dlopen", shim_dlopen }, { "dlsym", shim_dlsym }, { "dlclose", shim_dlclose }, { "dlerror", shim_dlerror },
    { "__errno_location", shim_errno_loc },
    { "__ctype_b_loc", shim_ctype_b_loc },
    { "__ctype_tolower_loc", shim_ctype_tolower_loc },
    { "__ctype_get_mb_cur_max", shim_ctype_mb_cur_max },
    { "__xstat", shim_xstat }, { "__xstat64", shim_xstat },
    { "__lxstat", shim_lxstat }, { "__lxstat64", shim_lxstat },
    { "__fxstat", shim_fxstat }, { "__fxstat64", shim_fxstat },
    { "readlink", shim_readlink },
    { "realpath", shim_realpath },
    { "open", shim_open }, { "open64", shim_open },
    { "close", shim_close },
    { "iconv_open", shim_iconv_open }, { "iconv", shim_iconv }, { "iconv_close", shim_iconv_close },
    { "newlocale", shim_newlocale }, { "__newlocale", shim_newlocale },
    { "duplocale", shim_duplocale }, { "__duplocale", shim_duplocale },
    { "freelocale", shim_freelocale }, { "__freelocale", shim_freelocale },
    { "uselocale", shim_uselocale }, { "__uselocale", shim_uselocale },
    { "setlocale", shim_setlocale },
    { "bcmp", shim_bcmp },
    { "getdtablesize", shim_getdtablesize },
    { "__fdelt_chk", shim_fdelt_chk },
    { "__udivti3", shim_udivti3 },
    { "pthread_setcanceltype", shim_ret0 },
    { "wordexp", shim_ret_m1 },
    { "wait3", shim_ret_m1 },
    { "fcntl", shim_fcntl }, { "ioctl", shim_ioctl },
    { "statvfs64", shim_statvfs },
    { "mmap64", shim_mmap64 },
    { "sysconf", shim_sysconf },
    { "syscall", shim_syscall },
    { "pthread_create", shim_pthread_create },
    { "pthread_once", shim_pthread_once },
    { "pthread_key_create", shim_pthread_key_create },
    { "__pthread_key_create", shim_pthread_key_create },
    { "qsort", shim_qsort },
    { "__cxa_atexit", shim_cxa_atexit },
    { "__cxa_finalize", shim_ret0 },
    { "__tls_get_addr", shim_tls_get_addr },
    { "sigaction", shim_sigaction }, { "signal", shim_signal },
    { "_setjmp", shim_setjmp }, { "setjmp", shim_setjmp }, { "__sigsetjmp", shim_setjmp },
    { "longjmp", shim_longjmp }, { "siglongjmp", shim_longjmp },
    { "memalign", shim_memalign },
    { "__memcpy_chk", shim_memcpy_chk }, { "__memmove_chk", shim_memmove_chk },
    { "__memset_chk", shim_memset_chk }, { "__strcat_chk", shim_strcat_chk },
    { "__stack_chk_fail", shim_stack_chk_fail },
    { "__rawmemchr", shim_rawmemchr },
    { "__xpg_basename", shim_xpg_basename },
    { "__xpg_strerror_r", shim_xpg_strerror_r },
    { "gettext", shim_gettext }, { "dgettext", shim_dgettext }, { "bind_textdomain_codeset", shim_ret0 },
    { "printf", shim_printf }, { "__printf_chk", shim_printf_chk },
    { "fprintf", shim_fprintf }, { "__fprintf_chk", shim_fprintf_chk },
    { "sprintf", shim_sprintf }, { "__sprintf_chk", shim_sprintf_chk },
    { "snprintf", shim_snprintf }, { "__snprintf_chk", shim_snprintf_chk },
    { "vsnprintf", shim_vsnprintf }, { "__vsnprintf_chk", shim_vsnprintf_chk },
    { "vfprintf", shim_vfprintf }, { "__vfprintf_chk", shim_vfprintf_chk },
    { "sscanf", shim_sscanf }, { "__isoc99_sscanf", shim_sscanf },
    { "fscanf", shim_fscanf },
    { "modf", shim_modf }, { "modff", shim_modff },
    { "frexp", shim_frexp }, { "ldexp", shim_ldexp }, { "scalbn", shim_scalbn },
    { "difftime", shim_difftime }, { "atof", shim_atof },
    { "strtod", shim_strtod }, { "__strtod_l", shim_strtod_l }, { "__strtof_l", shim_strtof_l },
    { "sincos", shim_sincos }, { "sincosf", shim_sincosf },
    { "fedisableexcept", shim_ret0 }, { "fegetenv", shim_ret0 }, { "fesetenv", shim_ret0 },
    { "initgroups", shim_ret0 }, { "setuid", shim_ret0 }, { "setgid", shim_ret0 },
    { "fork", shim_ret_m1 }, { "system", shim_ret_m1 },
    { NULL, NULL }
};

/* Floating-point math functions (SysV xmm0/xmm1 -> native host) */
typedef struct { const char *name; void *fn; int kind; } MathSym;
/* kind: 1=double(double), 2=double(double,double), 3=float(float), 4=float(float,float) */
static const MathSym g_math[] = {
    { "sin", (void *)sin, 1 }, { "cos", (void *)cos, 1 }, { "tan", (void *)tan, 1 },
    { "asin", (void *)asin, 1 }, { "acos", (void *)acos, 1 }, { "atan", (void *)atan, 1 },
    { "exp", (void *)exp, 1 }, { "exp2", (void *)exp2, 1 }, { "log", (void *)log, 1 }, { "log10", (void *)log10, 1 },
    { "sqrt", (void *)sqrt, 1 }, { "floor", (void *)floor, 1 }, { "ceil", (void *)ceil, 1 }, { "round", (void *)round, 1 },
    { "pow", (void *)pow, 2 }, { "fmod", (void *)fmod, 2 }, { "atan2", (void *)atan2, 2 },
    { "sinf", (void *)sinf, 3 }, { "cosf", (void *)cosf, 3 }, { "tanf", (void *)tanf, 3 },
    { "asinf", (void *)asinf, 3 }, { "acosf", (void *)acosf, 3 }, { "atanf", (void *)atanf, 3 },
    { "expf", (void *)expf, 3 }, { "exp2f", (void *)exp2f, 3 }, { "logf", (void *)logf, 3 },
    { "log10f", (void *)log10f, 3 }, { "log2f", (void *)log2f, 3 },
    { "sqrtf", (void *)sqrtf, 3 }, { "floorf", (void *)floorf, 3 }, { "ceilf", (void *)ceilf, 3 },
    { "roundf", (void *)roundf, 3 }, { "rintf", (void *)rintf, 3 }, { "nearbyintf", (void *)nearbyintf, 3 },
    { "truncf", (void *)truncf, 3 },
    { "powf", (void *)powf, 4 }, { "fmodf", (void *)fmodf, 4 }, { "atan2f", (void *)atan2f, 4 },
    { NULL, NULL, 0 }
};

/* Map glibc *64 aliases to standard 64-bit host libc symbols */
static const char *alias_64(const char *name)
{
    if (strcmp(name, "fopen64") == 0) return "fopen";
    if (strcmp(name, "fseeko64") == 0) return "fseeko";
    if (strcmp(name, "ftello64") == 0) return "ftello";
    if (strcmp(name, "ftruncate64") == 0) return "ftruncate";
    if (strcmp(name, "truncate64") == 0) return "truncate";
    if (strcmp(name, "lseek64") == 0) return "lseek";
    if (strcmp(name, "readdir64") == 0) return "readdir";
    if (strcmp(name, "__strtok_r") == 0) return "strtok_r";
    if (strcmp(name, "__newlocale") == 0) return "newlocale";
    if (strcmp(name, "__duplocale") == 0) return "duplocale";
    if (strcmp(name, "__freelocale") == 0) return "freelocale";
    if (strcmp(name, "__uselocale") == 0) return "uselocale";
    if (strcmp(name, "__strftime_l") == 0) return "strftime_l";
    if (strcmp(name, "__strcoll_l") == 0) return "strcoll_l";
    if (strcmp(name, "__strxfrm_l") == 0) return "strxfrm_l";
    if (strcmp(name, "__towlower_l") == 0) return "towlower_l";
    if (strcmp(name, "__towupper_l") == 0) return "towupper_l";
    if (strcmp(name, "__iswctype_l") == 0) return "iswctype_l";
    if (strcmp(name, "__wctype_l") == 0) return "wctype_l";
    if (strcmp(name, "__wcscoll_l") == 0) return "wcscoll_l";
    if (strcmp(name, "__wcsxfrm_l") == 0) return "wcsxfrm_l";
    if (strcmp(name, "__wcsftime_l") == 0) return "wcsftime_l";
    if (strcmp(name, "__nl_langinfo_l") == 0) return "nl_langinfo_l";
    return name;
}

uint64_t sh_resolve_libc_sym(const char *name, int *is_data, void **data_addr)
{
    if (is_data) *is_data = 0;
    if (data_addr) *data_addr = NULL;
    if (!name) return 0;

    /* Global data symbols */
    if (strcmp(name, "stdin") == 0)  { if (is_data) *is_data = 1; if (data_addr) *data_addr = &stdin;  return 0; }
    if (strcmp(name, "stdout") == 0) { if (is_data) *is_data = 1; if (data_addr) *data_addr = &stdout; return 0; }
    if (strcmp(name, "stderr") == 0) { if (is_data) *is_data = 1; if (data_addr) *data_addr = &stderr; return 0; }
    if (strcmp(name, "in6addr_any") == 0) { if (is_data) *is_data = 1; if (data_addr) *data_addr = (void *)&in6addr_any; return 0; }

    /* Custom shims */
    for (int i = 0; g_custom[i].name; i++) {
        if (strcmp(name, g_custom[i].name) == 0)
            return sh_register_thunk(name, g_custom[i].fn);
    }

    /* Floating-point math functions */
    for (int i = 0; g_math[i].name; i++) {
        if (strcmp(name, g_math[i].name) == 0) {
            SeNtFn64 w = (g_math[i].kind == 1) ? wrap_f1_d :
                         (g_math[i].kind == 2) ? wrap_f2_d :
                         (g_math[i].kind == 3) ? wrap_f1_f : wrap_f2_f;
            return sh_register_thunk_with_ctx(name, w, g_math[i].fn);
        }
    }

    /* Fall back to native host libc / libpthread / libm symbol via dlsym(RTLD_DEFAULT) */
    const char *mapped = alias_64(name);
    void *sym = dlsym(RTLD_DEFAULT, mapped);
    if (sym) {
        return sh_register_thunk_with_ctx(name, wrap_generic_i6, sym);
    }
    return 0;
}
