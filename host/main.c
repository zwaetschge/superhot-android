/*
 * host/main.c - Linux x86-64 debug host for SUPERHOT clean-room ELF Lazy JIT runtime.
 * Usage: superhothost <gamedir> <userdir> [extra unity args...]
 */
#define _GNU_SOURCE
#include "../runtime/src/sh_rt.h"

#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static void on_crash(int sig, siginfo_t *si, void *uc)
{
    (void)uc;
    SeCpu *c = sh_cpu();
    fprintf(stderr, "\n[CRASH] sig=%d fault=%p rip=0x%llx (%s) rsp=0x%llx rax=0x%llx rdi=0x%llx rsi=0x%llx rdx=0x%llx\n",
            sig, si ? si->si_addr : NULL,
            (unsigned long long)c->rip, sh_thunk_name(c->rip) ? sh_thunk_name(c->rip) : "guest",
            (unsigned long long)c->r[SH_RSP], (unsigned long long)c->r[SH_RAX],
            (unsigned long long)c->r[SH_RDI], (unsigned long long)c->r[SH_RSI], (unsigned long long)c->r[SH_RDX]);
    const uint64_t *sp = (const uint64_t *)(uintptr_t)c->r[SH_RSP];
    if (sp && (uintptr_t)sp > 0x10000) {
        fprintf(stderr, "[CRASH] bt:");
        int found = 0;
        for (int i = 0; i < 256 && found < 20; i++) {
            uint64_t v = sp[i];
            if (v >= 0x140700000ULL && v < 0x142000000ULL) {
                fprintf(stderr, " 0x%llx", (unsigned long long)v);
                found++;
            }
        }
        fprintf(stderr, "\n");
    }
    _exit(128 + sig);
}

static void on_alarm(int sig)
{
    (void)sig;
    SeCpu *c = sh_cpu();
    fprintf(stderr, "\n[ALARM] rip=0x%llx rsp=0x%llx rax=0x%llx\n",
            (unsigned long long)c->rip, (unsigned long long)c->r[SH_RSP],
            (unsigned long long)c->r[SH_RAX]);
    _exit(124);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <SUPERHOT_dir> <user_dir> [unity args...]\n", argv[0]);
        return 1;
    }
    snprintf(sh_gamedir, sizeof(sh_gamedir), "%s", argv[1]);
    snprintf(sh_userdir, sizeof(sh_userdir), "%s", argv[2]);
    mkdir(sh_userdir, 0755);

    char cache_dir[1100];
    snprintf(cache_dir, sizeof(cache_dir), "%s/jit_cache", sh_userdir);
    mkdir(cache_dir, 0755);

    setenv("HOME", sh_userdir, 1);
    setenv("XDG_CONFIG_HOME", sh_userdir, 1);
    setenv("XDG_DATA_HOME", sh_userdir, 1);
    setenv("XDG_RUNTIME_DIR", sh_userdir, 1);

    char so_path[1200];
    snprintf(so_path, sizeof(so_path), "%s/UnityPlayer.so", sh_gamedir);
    if (sh_elf_load(so_path, cache_dir) != 0) {
        sh_log("[HOST] failed to load %s", so_path);
        return 1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    if (getenv("SH_ALARM_SEC")) {
        signal(SIGALRM, on_alarm);
        alarm((unsigned)atoi(getenv("SH_ALARM_SEC")));
    }
    sh_elf_run_init_array();

    uint64_t player_main = sh_elf_find_export("_Z10PlayerMainiPPc");
    if (!player_main) {
        sh_log("[HOST] _Z10PlayerMainiPPc not found!");
        return 1;
    }

    char exe_path[1200];
    snprintf(exe_path, sizeof(exe_path), "%s/SUPERHOT.x86_64", sh_gamedir);

    char *uargv[64];
    int uargc = 0;
    uargv[uargc++] = exe_path;
    uargv[uargc++] = "-force-vulkan";
    uargv[uargc++] = "-screen-width";
    uargv[uargc++] = "1280";
    uargv[uargc++] = "-screen-height";
    uargv[uargc++] = "720";
    uargv[uargc++] = "-screen-fullscreen";
    uargv[uargc++] = "0";
    uargv[uargc++] = "-logFile";
    uargv[uargc++] = "-";
    for (int i = 3; i < argc && uargc < 62; i++) uargv[uargc++] = argv[i];
    uargv[uargc] = NULL;

    sh_log("[HOST] entering _Z10PlayerMainiPPc (va=0x%llx, argc=%d)", (unsigned long long)player_main, uargc);
    uint64_t rc = sh_call_guest(player_main, 2, (uint64_t)uargc, (uint64_t)(uintptr_t)uargv, 0, 0, 0, 0);
    uint64_t comp = 0, cached = 0;
    w64_jit_stats(&comp, &cached);
    sh_log("[HOST] PlayerMain returned %llu (jit compiled=%llu cached=%llu)",
           (unsigned long long)rc, (unsigned long long)comp, (unsigned long long)cached);
    return (int)rc;
}
