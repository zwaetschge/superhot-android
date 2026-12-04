/*
 * elf_loader.c - Clean-room ELF64 x86-64 loader, TLS setup, host thunk table,
 *                and Cranelift Lazy JIT execution engine for UnityPlayer.so.
 */
#define _GNU_SOURCE
#include "sh_rt.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

char     sh_gamedir[1024];
char     sh_userdir[1024];
uint64_t sh_elf_base = 0;
size_t   sh_elf_size = 0;
uint8_t *sh_elf_mem  = NULL;
uint64_t sh_eh_frame_hdr_va = 0;
size_t   sh_eh_frame_hdr_size = 0;

/* Export table from UnityPlayer.so (.dynsym) */
static Elf64_Sym *g_dynsym = NULL;
static size_t     g_dynsym_count = 0;
static const char *g_dynstr = NULL;
static uint64_t  *g_init_array = NULL;
static size_t     g_init_array_count = 0;
static uint64_t   g_init_va = 0;
static size_t     g_tls_memsz = 64;

/* Logging */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_log_fp = NULL;

#ifdef __ANDROID__
#include <android/log.h>
#endif

void sh_log(const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&g_log_mu);
    va_start(ap, fmt);
#ifdef __ANDROID__
    __android_log_vprint(ANDROID_LOG_INFO, "SUPERHOT", fmt, ap);
#else
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
#endif
    va_end(ap);
    if (g_log_fp) {
        va_start(ap, fmt);
        vfprintf(g_log_fp, fmt, ap);
        fputc('\n', g_log_fp);
        fflush(g_log_fp);
        va_end(ap);
    }
    pthread_mutex_unlock(&g_log_mu);
}

/* ---- Host thunk registry ---- */
typedef struct {
    const char *name;
    SeNtFn64    fn;
    void       *ctx;
} ThunkEntry;

static ThunkEntry g_thunks[SH_THUNK_MAX];
static uint32_t   g_thunk_count = 0;
static pthread_mutex_t g_thunk_mu = PTHREAD_MUTEX_INITIALIZER;

static int32_t unimpl_thunk(SeCpu *c)
{
    uint64_t va = c->rip;
    const char *nm = sh_thunk_name(va);
    static int warn_cnt = 0;
    if (++warn_cnt <= 200)
        sh_log("[UNIMPL] %s (va=0x%llx, rdi=0x%llx rsi=0x%llx rdx=0x%llx)",
               nm ? nm : "?", (unsigned long long)va,
               (unsigned long long)ARG0(c), (unsigned long long)ARG1(c), (unsigned long long)ARG2(c));
    return sh_ret(c, 0);
}

uint64_t sh_register_thunk_with_ctx(const char *name, SeNtFn64 fn, void *ctx)
{
    pthread_mutex_lock(&g_thunk_mu);
    if (!ctx && name) {
        for (uint32_t i = 0; i < g_thunk_count; i++) {
            if (g_thunks[i].name && strcmp(g_thunks[i].name, name) == 0 && g_thunks[i].fn == fn && !g_thunks[i].ctx) {
                uint64_t va = SH_THUNK_BASE + (uint64_t)i * SH_THUNK_STRIDE;
                pthread_mutex_unlock(&g_thunk_mu);
                return va;
            }
        }
    }
    if (g_thunk_count >= SH_THUNK_MAX) {
        sh_log("[FATAL] thunk table overflow (%s)", name ? name : "?");
        abort();
    }
    uint32_t idx = g_thunk_count++;
    g_thunks[idx].name = name ? strdup(name) : NULL;
    g_thunks[idx].fn   = fn ? fn : unimpl_thunk;
    g_thunks[idx].ctx  = ctx;
    uint64_t va = SH_THUNK_BASE + (uint64_t)idx * SH_THUNK_STRIDE;
    w64_jit_register_host(va, g_thunks[idx].fn);
    pthread_mutex_unlock(&g_thunk_mu);
    return va;
}

uint64_t sh_register_thunk(const char *name, SeNtFn64 fn)
{
    return sh_register_thunk_with_ctx(name, fn, NULL);
}

void *sh_thunk_ctx(uint64_t va)
{
    if (va < SH_THUNK_BASE) return NULL;
    uint64_t idx = (va - SH_THUNK_BASE) / SH_THUNK_STRIDE;
    if (idx >= g_thunk_count) return NULL;
    return g_thunks[idx].ctx;
}

const char *sh_thunk_name(uint64_t va)
{
    if (va < SH_THUNK_BASE) return NULL;
    uint64_t idx = (va - SH_THUNK_BASE) / SH_THUNK_STRIDE;
    if (idx >= g_thunk_count) return NULL;
    return g_thunks[idx].name;
}

/* ---- CPUID / XGETBV callbacks (baseline x86-64 + SSE4.2) ---- */
static int32_t do_cpuid(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t *out)
{
    (void)ctx; (void)subleaf;
    out[0] = out[1] = out[2] = out[3] = 0;
    if (leaf == 0) {
        out[0] = 7;
        out[1] = 0x756e6547; /* Genu */
        out[3] = 0x49656e69; /* ineI */
        out[2] = 0x6c65746e; /* ntel */
    } else if (leaf == 1) {
        out[0] = 0x000306c3;
        out[1] = 0x00100800;
        /* SSE3, SSSE3, SSE4.1, SSE4.2, POPCNT, CMPXCHG16B (no AVX so Unity uses SSE2/SSE4 paths) */
        out[2] = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23);
        /* FPU, TSC, MSR, CX8, CMOV, CLFLUSH, MMX, FXSR, SSE, SSE2 */
        out[3] = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 15) |
                 (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
    } else if (leaf == 0x80000000u) {
        out[0] = 0x80000004u;
    } else if (leaf == 0x80000001u) {
        out[3] = (1u << 29) | (1u << 27); /* LM, RDTSCP */
    } else if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
        static const char brand[48] = "Cranelift ARM64 x86-64 Compatibility CPU        ";
        memcpy(out, brand + (leaf - 0x80000002u) * 16, 16);
    }
    return 1;
}

static int32_t do_xgetbv(void *ctx, uint32_t xcr, uint64_t *out)
{
    (void)ctx; (void)xcr;
    *out = 3; /* x87 + SSE */
    return 1;
}

/* Fallback dispatcher for any indirect jump/call not in CodeTable */
static int32_t guest_dispatch_fallback(SeCpu *c, uint64_t target)
{
    if (target == SH_GUEST_RETURN_VA) {
        c->rip = target;
        c->error = SE_OK;
        return SE_OK;
    }
    if (target >= SH_THUNK_BASE && target < SH_THUNK_BASE + g_thunk_count * SH_THUNK_STRIDE) {
        uint64_t idx = (target - SH_THUNK_BASE) / SH_THUNK_STRIDE;
        c->rip = target;
        return g_thunks[idx].fn(c);
    }
    sh_log("[FATAL] Unhandled indirect call/jump target=0x%llx rip=0x%llx rsp=0x%llx",
           (unsigned long long)target, (unsigned long long)c->rip, (unsigned long long)c->r[SH_RSP]);
    c->rip = target;
    c->error = SE_TARGET;
    return SE_TARGET;
}

/* ---- Thread-local guest CPU + guest stack + guest FS: TLS block ---- */
typedef struct {
    SeCpu   cpu;
    uint8_t *stack;
    size_t   stack_size;
    uint8_t  tls_block[4096]; /* [0..2048) = negative offsets (.tbss), [2048..4096) = TCB (fs:0 = self, fs:0x28 = canary) */
    int      inited;
    int      reg_slot;
} ThreadGuest;

static __thread ThreadGuest g_tg;

/* Lock-free registry of live guest threads + writable ELF segments for Boehm GC root scanning */
#define SH_MAX_GUEST_THREADS 256
static ThreadGuest *g_guest_threads[SH_MAX_GUEST_THREADS];
static pthread_key_t g_tg_cleanup_key;
static pthread_once_t g_tg_key_once = PTHREAD_ONCE_INIT;

typedef struct { void *lo, *hi; } ElfDataRange;
static ElfDataRange g_elf_data_ranges[16];
static int g_elf_data_range_count = 0;

static void tg_thread_cleanup(void *arg)
{
    ThreadGuest *tg = (ThreadGuest *)arg;
    if (tg && tg->reg_slot >= 0 && tg->reg_slot < SH_MAX_GUEST_THREADS) {
        __atomic_store_n(&g_guest_threads[tg->reg_slot], NULL, __ATOMIC_RELEASE);
        tg->reg_slot = -1;
    }
}

static void tg_key_init(void)
{
    pthread_key_create(&g_tg_cleanup_key, tg_thread_cleanup);
}

void sh_gc_push_guest_roots(void (*push_fn)(void *, void *))
{
    if (!push_fn) return;
    /* Push UnityPlayer.so writable .data/.bss segments */
    for (int i = 0; i < g_elf_data_range_count; i++) {
        push_fn(g_elf_data_ranges[i].lo, g_elf_data_ranges[i].hi);
    }
    /* Push every active guest thread's registers and live x86-64 stack */
    for (int i = 0; i < SH_MAX_GUEST_THREADS; i++) {
        ThreadGuest *tg = __atomic_load_n(&g_guest_threads[i], __ATOMIC_ACQUIRE);
        if (!tg || !tg->stack) continue;
        push_fn(&tg->cpu.r[0], &tg->cpu.r[16]);
        uintptr_t lo = (uintptr_t)tg->stack + 4096u;
        uintptr_t hi = (uintptr_t)tg->stack + tg->stack_size;
        uintptr_t sp = (uintptr_t)tg->cpu.r[SH_RSP];
        if (sp >= lo && sp < hi) {
            /* Scan from active RSP (minus small red zone) up to top of guest stack */
            uintptr_t scan_lo = (sp >= lo + 256u) ? (sp - 256u) : lo;
            push_fn((void *)scan_lo, (void *)hi);
        } else {
            /* Fallback: scan top 256 KiB */
            uintptr_t scan_lo = (hi > lo + 262144u) ? (hi - 262144u) : lo;
            push_fn((void *)scan_lo, (void *)hi);
        }
    }
}

void sh_cpu_init_thread(SeCpu *c)
{
    memset(c, 0, sizeof(*c));
    c->flags = 0x202;
    c->defined_flags = 0x8D5;
    c->mxcsr = 0x1F80u;
    c->call_limit = 4096;
    c->step_limit = UINT64_MAX;
    c->dispatch = guest_dispatch_fallback;
    c->cpuid = do_cpuid;
    c->xgetbv = do_xgetbv;
    /* Guest FS: TLS block: TCB sits at tls_block + 2048 so fs:-0x10..fs:-0x1 (.tbss) is valid */
    uint8_t *tcb = g_tg.tls_block + 2048;
    memset(g_tg.tls_block, 0, sizeof(g_tg.tls_block));
    *(uint64_t *)(tcb + 0x00) = (uint64_t)(uintptr_t)tcb;      /* self pointer */
    *(uint64_t *)(tcb + 0x28) = 0x5A5A5A5A5A5A5A00ULL;         /* stack canary */
    c->fs_base = (uint64_t)(uintptr_t)tcb;
}

SeCpu *sh_cpu(void)
{
    if (!g_tg.inited) {
        g_tg.stack_size = 4u * 1024u * 1024u;
        g_tg.stack = mmap(NULL, g_tg.stack_size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g_tg.stack == MAP_FAILED) {
            sh_log("[FATAL] guest stack mmap failed");
            abort();
        }
        /* Guard page at bottom */
        mprotect(g_tg.stack, 4096, PROT_NONE);
        sh_cpu_init_thread(&g_tg.cpu);
        /* 16-byte aligned top of stack */
        g_tg.cpu.r[SH_RSP] = ((uint64_t)(uintptr_t)(g_tg.stack + g_tg.stack_size - 256)) & ~15ULL;
        g_tg.reg_slot = -1;
        pthread_once(&g_tg_key_once, tg_key_init);
        for (int i = 0; i < SH_MAX_GUEST_THREADS; i++) {
            ThreadGuest *expected = NULL;
            if (__atomic_compare_exchange_n(&g_guest_threads[i], &expected, &g_tg, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                g_tg.reg_slot = i;
                pthread_setspecific(g_tg_cleanup_key, &g_tg);
                break;
            }
        }
        g_tg.inited = 1;
    }
    return &g_tg.cpu;
}

void sh_call_guest_cpu(SeCpu *c, uint64_t fn_va)
{
    uint64_t saved_rip = c->rip;
    /* Push sentinel return address onto guest stack */
    c->r[SH_RSP] -= 8;
    *(uint64_t *)(uintptr_t)c->r[SH_RSP] = SH_GUEST_RETURN_VA;
    c->rip = fn_va;
    c->error = SE_OK;
    int32_t rc = w64_jit_call(c, fn_va);
    if (rc != SE_OK && c->rip != SH_GUEST_RETURN_VA) {
        sh_log("[WARN] sh_call_guest_cpu(0x%llx) ended rc=%d err=%d rip=0x%llx",
               (unsigned long long)fn_va, rc, c->error, (unsigned long long)c->rip);
    }
    c->rip = saved_rip;
}

uint64_t sh_call_guest(uint64_t fn_va, int nargs,
                       uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5)
{
    SeCpu *c = sh_cpu();
    uint64_t saved_r[16];
    memcpy(saved_r, c->r, sizeof(saved_r));
    /* Keep RSP 16-byte aligned before CALL pushes return address */
    uint64_t sp = (c->r[SH_RSP] - 64) & ~15ULL;
    c->r[SH_RSP] = sp;
    if (nargs >= 1) c->r[SH_RDI] = a0;
    if (nargs >= 2) c->r[SH_RSI] = a1;
    if (nargs >= 3) c->r[SH_RDX] = a2;
    if (nargs >= 4) c->r[SH_RCX] = a3;
    if (nargs >= 5) c->r[SH_R8]  = a4;
    if (nargs >= 6) c->r[SH_R9]  = a5;
    sh_call_guest_cpu(c, fn_va);
    uint64_t ret = c->r[SH_RAX];
    memcpy(c->r, saved_r, sizeof(saved_r));
    return ret;
}

/* ---- ELF64 Loader ---- */
static int32_t guest_return_sentinel(SeCpu *c)
{
    c->rip = SH_GUEST_RETURN_VA;
    c->error = SE_OK;
    return SE_OK;
}

int sh_elf_load(const char *so_path, const char *cache_dir)
{
    if (sh_userdir[0]) {
        char lp[1100];
        snprintf(lp, sizeof(lp), "%s/runtime.log", sh_userdir);
        g_log_fp = fopen(lp, "w");
    }

    int fd = open(so_path, O_RDONLY);
    if (fd < 0) {
        sh_log("[ELF] cannot open %s: %s", so_path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        return -1;
    }
    uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) return -1;

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_machine != EM_X86_64) {
        sh_log("[ELF] not an x86-64 ELF64: %s", so_path);
        munmap(file, (size_t)st.st_size);
        return -1;
    }

    const Elf64_Phdr *ph = (const Elf64_Phdr *)(file + eh->e_phoff);
    uint64_t max_vaddr = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            uint64_t end = ph[i].p_vaddr + ph[i].p_memsz;
            if (end > max_vaddr) max_vaddr = end;
        } else if (ph[i].p_type == PT_TLS) {
            g_tls_memsz = ph[i].p_memsz;
        }
    }
    size_t map_size = (size_t)((max_vaddr + 0xFFFFULL) & ~0xFFFFULL);

    /* Prefer fixed 0x140000000 for cache determinism & fast JIT range check */
    void *mem = mmap((void *)(uintptr_t)SH_ELF_BASE, map_size,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem == MAP_FAILED) {
        mem = mmap((void *)(uintptr_t)SH_ELF_BASE, map_size,
                   PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (mem == MAP_FAILED) {
        sh_log("[ELF] mmap %zu bytes failed: %s", map_size, strerror(errno));
        munmap(file, (size_t)st.st_size);
        return -1;
    }
    sh_elf_mem  = (uint8_t *)mem;
    sh_elf_base = (uint64_t)(uintptr_t)mem;
    sh_elf_size = map_size;

    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            if (ph[i].p_filesz > 0)
                memcpy(sh_elf_mem + ph[i].p_vaddr, file + ph[i].p_offset, (size_t)ph[i].p_filesz);
            if (ph[i].p_memsz > ph[i].p_filesz)
                memset(sh_elf_mem + ph[i].p_vaddr + ph[i].p_filesz, 0, (size_t)(ph[i].p_memsz - ph[i].p_filesz));
            if ((ph[i].p_flags & PF_W) && g_elf_data_range_count < 16) {
                g_elf_data_ranges[g_elf_data_range_count].lo = sh_elf_mem + ph[i].p_vaddr;
                g_elf_data_ranges[g_elf_data_range_count].hi = sh_elf_mem + ph[i].p_vaddr + ph[i].p_memsz;
                g_elf_data_range_count++;
            }
        } else if (ph[i].p_type == PT_GNU_EH_FRAME) {
            sh_eh_frame_hdr_va = sh_elf_base + ph[i].p_vaddr;
            sh_eh_frame_hdr_size = (size_t)ph[i].p_memsz;
        }
    }

    sh_log("[ELF] mapped %s at 0x%llx (size=0x%zx, tls=%zu)",
           so_path, (unsigned long long)sh_elf_base, sh_elf_size, g_tls_memsz);

    /* Initialize JIT BEFORE applying relocations so the image hash is deterministic! */
    if (w64_jit_init(sh_elf_base, sh_elf_mem, sh_elf_size, cache_dir) != 0) {
        sh_log("[ELF] w64_jit_init failed");
        munmap(file, (size_t)st.st_size);
        return -1;
    }
    w64_jit_register_host(SH_GUEST_RETURN_VA, guest_return_sentinel);

    /* Parse section headers for .dynsym, .dynstr, .rela.dyn, .rela.plt, .init_array */
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(file + eh->e_shoff);
    const char *shstr = (const char *)(file + sh[eh->e_shstrndx].sh_offset);

    const Elf64_Rela *rela_dyn = NULL, *rela_plt = NULL;
    size_t rela_dyn_cnt = 0, rela_plt_cnt = 0;

    for (int i = 0; i < eh->e_shnum; i++) {
        const char *sn = shstr + sh[i].sh_name;
        if (strcmp(sn, ".dynsym") == 0) {
            g_dynsym = (Elf64_Sym *)(sh_elf_mem + sh[i].sh_addr);
            g_dynsym_count = sh[i].sh_size / sizeof(Elf64_Sym);
        } else if (strcmp(sn, ".dynstr") == 0) {
            g_dynstr = (const char *)(sh_elf_mem + sh[i].sh_addr);
        } else if (strcmp(sn, ".rela.dyn") == 0) {
            rela_dyn = (const Elf64_Rela *)(sh_elf_mem + sh[i].sh_addr);
            rela_dyn_cnt = sh[i].sh_size / sizeof(Elf64_Rela);
        } else if (strcmp(sn, ".rela.plt") == 0) {
            rela_plt = (const Elf64_Rela *)(sh_elf_mem + sh[i].sh_addr);
            rela_plt_cnt = sh[i].sh_size / sizeof(Elf64_Rela);
        } else if (strcmp(sn, ".init_array") == 0) {
            g_init_array = (uint64_t *)(sh_elf_mem + sh[i].sh_addr);
            g_init_array_count = sh[i].sh_size / sizeof(uint64_t);
        } else if (strcmp(sn, ".init") == 0 && sh[i].sh_size > 0) {
            g_init_va = sh_elf_base + sh[i].sh_addr;
        }
    }

    sh_eh_init();

    /* Apply relocations */
    size_t n_rel = 0, n_sym = 0, n_unres = 0;
    const Elf64_Rela *tables[2] = { rela_dyn, rela_plt };
    size_t counts[2] = { rela_dyn_cnt, rela_plt_cnt };

    for (int t = 0; t < 2; t++) {
        if (!tables[t]) continue;
        for (size_t i = 0; i < counts[t]; i++) {
            const Elf64_Rela *r = &tables[t][i];
            uint32_t rtype = ELF64_R_TYPE(r->r_info);
            uint32_t symi  = ELF64_R_SYM(r->r_info);
            uint64_t *slot = (uint64_t *)(sh_elf_mem + r->r_offset);

            if (rtype == R_X86_64_RELATIVE) {
                *slot = sh_elf_base + (uint64_t)r->r_addend;
                n_rel++;
            } else if (rtype == R_X86_64_DTPMOD64) {
                *slot = 1; /* module id 1 */
                n_rel++;
            } else if (rtype == R_X86_64_DTPOFF64) {
                *slot = (uint64_t)r->r_addend;
                n_rel++;
            } else if (rtype == R_X86_64_TPOFF64) {
                *slot = (uint64_t)((int64_t)r->r_addend - (int64_t)((g_tls_memsz + 15) & ~15ULL));
                n_rel++;
            } else if (rtype == R_X86_64_JUMP_SLOT || rtype == R_X86_64_GLOB_DAT || rtype == R_X86_64_64) {
                const Elf64_Sym *sym = &g_dynsym[symi];
                const char *sname = g_dynstr + sym->st_name;
                if (sym->st_shndx != SHN_UNDEF) {
                    *slot = sh_elf_base + sym->st_value + (rtype == R_X86_64_64 ? (uint64_t)r->r_addend : 0ULL);
                    n_sym++;
                } else {
                    int is_data = 0;
                    void *data_addr = NULL;
                    uint64_t va = sh_eh_resolve(sname);
                    if (!va) va = sh_resolve_libc_sym(sname, &is_data, &data_addr);
                    if (is_data) {
                        *slot = (uint64_t)(uintptr_t)data_addr + (rtype == R_X86_64_64 ? (uint64_t)r->r_addend : 0ULL);
                        n_sym++;
                    } else if (va) {
                        *slot = va;
                        n_sym++;
                    } else {
                        /* Weak undefined symbols like __gmon_start__, _ITM_* -> 0 */
                        if (ELF64_ST_BIND(sym->st_info) == STB_WEAK ||
                            strcmp(sname, "__gmon_start__") == 0 ||
                            strncmp(sname, "_ITM_", 5) == 0) {
                            *slot = 0;
                        } else {
                            *slot = sh_register_thunk(sname, unimpl_thunk);
                            n_unres++;
                            if (n_unres <= 40)
                                sh_log("[ELF] unresolved import -> stub: %s", sname);
                        }
                    }
                }
            } else {
                sh_log("[ELF] unknown reloc type %u at 0x%llx", rtype, (unsigned long long)r->r_offset);
            }
        }
    }

    sh_log("[ELF] relocations done: rel=%zu sym=%zu stubs=%zu init_array=%zu",
           n_rel, n_sym, n_unres, g_init_array_count);
    munmap(file, (size_t)st.st_size);
    return 0;
}

uint64_t sh_elf_find_export(const char *name)
{
    if (!g_dynsym || !g_dynstr) return 0;
    for (size_t i = 0; i < g_dynsym_count; i++) {
        if (g_dynsym[i].st_shndx != SHN_UNDEF && strcmp(g_dynstr + g_dynsym[i].st_name, name) == 0)
            return sh_elf_base + g_dynsym[i].st_value;
    }
    return 0;
}

int sh_elf_run_init_array(void)
{
    if (g_init_va) {
        sh_log("[ELF] running DT_INIT (.init) at 0x%llx...", (unsigned long long)g_init_va);
        sh_call_guest(g_init_va, 0, 0, 0, 0, 0, 0, 0);
    }
    sh_log("[ELF] running %zu .init_array constructors...", g_init_array_count);
    for (size_t i = 0; i < g_init_array_count; i++) {
        uint64_t fn = g_init_array[i];
        if (fn && fn != (uint64_t)-1) {
            if ((i & 63) == 0 || i == g_init_array_count - 1)
                sh_log("[ELF] init_array[%zu/%zu] fn=0x%llx", i, g_init_array_count, (unsigned long long)fn);
            sh_call_guest(fn, 0, 0, 0, 0, 0, 0, 0);
        }
    }
    sh_log("[ELF] .init_array complete");
    return 0;
}
