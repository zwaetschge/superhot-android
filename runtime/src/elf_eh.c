/*
 * elf_eh.c - DWARF .eh_frame lookup, dl_iterate_phdr, dladdr, and minimal
 *            Itanium C++ ABI _Unwind_* support for UnityPlayer.so.
 */
#define _GNU_SOURCE
#include "sh_rt.h"
#include <elf.h>
#include <link.h>
#include <stdlib.h>

typedef struct {
    uint64_t pc_begin;
    uint64_t pc_end;
    uint64_t personality;
    uint64_t lsda;
} FdeInfo;

static FdeInfo *g_fdes = NULL;
static size_t   g_fde_count = 0;

static uint64_t read_uleb128(const uint8_t **p, const uint8_t *end)
{
    uint64_t res = 0;
    unsigned shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        res |= (uint64_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0) break;
        shift += 7;
    }
    return res;
}

static int64_t read_sleb128(const uint8_t **p, const uint8_t *end)
{
    int64_t res = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (*p < end) {
        b = *(*p)++;
        res |= (int64_t)(b & 0x7f) << shift;
        shift += 7;
        if ((b & 0x80) == 0) break;
    }
    if (shift < 64 && (b & 0x40)) res |= -(1LL << shift);
    return res;
}

static uint64_t read_encoded_ptr(const uint8_t **p, const uint8_t *end, uint8_t enc, uint64_t base_va)
{
    if (enc == 0xff) return 0; /* DW_EH_PE_omit */
    uint64_t pos_va = base_va + (uint64_t)(*p - (const uint8_t *)(uintptr_t)base_va);
    uint64_t val = 0;
    switch (enc & 0x0f) {
        case 0x00: case 0x04: case 0x0c: /* absptr / udata8 / sdata8 */
            if (*p + 8 > end) return 0;
            memcpy(&val, *p, 8); *p += 8; break;
        case 0x01: val = read_uleb128(p, end); break;
        case 0x02: { uint16_t v; memcpy(&v, *p, 2); *p += 2; val = v; break; }
        case 0x03: { uint32_t v; memcpy(&v, *p, 4); *p += 4; val = v; break; }
        case 0x09: val = (uint64_t)read_sleb128(p, end); break;
        case 0x0a: { int16_t v; memcpy(&v, *p, 2); *p += 2; val = (uint64_t)(int64_t)v; break; }
        case 0x0b: { int32_t v; memcpy(&v, *p, 4); *p += 4; val = (uint64_t)(int64_t)v; break; }
        default: return 0;
    }
    if (val == 0) return 0;
    switch (enc & 0x70) {
        case 0x00: break; /* absptr */
        case 0x10: val += pos_va; break; /* pcrel */
        case 0x30: val += sh_eh_frame_hdr_va; break; /* datarel */
        default: break;
    }
    if (enc & 0x80) { /* indirect */
        val = *(const uint64_t *)(uintptr_t)val;
    }
    return val;
}

void sh_eh_init(void)
{
    if (!sh_eh_frame_hdr_va || sh_eh_frame_hdr_size < 12) return;
    const uint8_t *hdr = (const uint8_t *)(uintptr_t)sh_eh_frame_hdr_va;
    if (hdr[0] != 1 || hdr[3] != 0x3b) return;
    uint32_t fde_count = 0;
    memcpy(&fde_count, hdr + 8, 4);
    g_fdes = calloc(fde_count, sizeof(FdeInfo));
    if (!g_fdes) return;

    const uint8_t *img_end = sh_elf_mem + sh_elf_size;
    size_t out = 0;
    for (uint32_t i = 0; i < fde_count; i++) {
        int32_t fde_rel = 0;
        memcpy(&fde_rel, hdr + 12 + i * 8 + 4, 4);
        const uint8_t *fde = hdr + fde_rel;
        if (fde < sh_elf_mem || fde + 16 > img_end) continue;
        uint32_t fde_len = 0, cie_delta = 0;
        memcpy(&fde_len, fde, 4);
        memcpy(&cie_delta, fde + 4, 4);
        if (!fde_len || !cie_delta) continue;
        const uint8_t *cie = (fde + 4) - cie_delta;
        if (cie < sh_elf_mem || cie + 12 > img_end) continue;

        /* Parse CIE augmentation for personality & LSDA encoding */
        uint32_t cie_len = 0;
        memcpy(&cie_len, cie, 4);
        const uint8_t *cie_end = cie + 4 + cie_len;
        if (cie_end > img_end) continue;
        const char *aug = (const char *)(cie + 9);
        const uint8_t *cp = (const uint8_t *)aug + strlen(aug) + 1;
        read_uleb128(&cp, cie_end); /* code_align */
        read_sleb128(&cp, cie_end); /* data_align */
        if (cie[8] == 1) cp++; else read_uleb128(&cp, cie_end); /* ret reg */

        uint64_t pers = 0;
        uint8_t lsda_enc = 0xff, fde_enc = 0x1b;
        if (aug[0] == 'z') {
            uint64_t aug_len = read_uleb128(&cp, cie_end);
            const uint8_t *ae = cp + aug_len;
            for (const char *a = aug + 1; *a && cp < ae; a++) {
                if (*a == 'R') { fde_enc = *cp++; }
                else if (*a == 'L') { lsda_enc = *cp++; }
                else if (*a == 'P') {
                    uint8_t penc = *cp++;
                    pers = read_encoded_ptr(&cp, ae, penc, sh_elf_base);
                }
            }
        }
        int32_t pc_rel = 0;
        uint32_t pc_rng = 0;
        memcpy(&pc_rel, fde + 8, 4);
        memcpy(&pc_rng, fde + 12, 4);
        uint64_t pc_b = (uint64_t)(uintptr_t)(fde + 8) + (int64_t)pc_rel;
        uint64_t lsda = 0;
        if (aug[0] == 'z' && lsda_enc != 0xff) {
            const uint8_t *fp = fde + 16;
            const uint8_t *fe = fde + 4 + fde_len;
            uint64_t flen = read_uleb128(&fp, fe);
            if (flen > 0 && fp < fe)
                lsda = read_encoded_ptr(&fp, fp + flen, lsda_enc, sh_elf_base);
        }
        g_fdes[out].pc_begin = pc_b;
        g_fdes[out].pc_end = pc_b + pc_rng;
        g_fdes[out].personality = pers;
        g_fdes[out].lsda = lsda;
        out++;
    }
    g_fde_count = out;
    sh_log("[EH] parsed %zu FDEs from .eh_frame_hdr", g_fde_count);
}

/* Minimal _Unwind_* shims (full C++ unwind added if Unity throws in practice) */
static int32_t shim_unwind_stub(SeCpu *c)
{
    uint64_t caller = *(const uint64_t *)(uintptr_t)c->r[SH_RSP];
    sh_log("[EH] %s called (rdi=0x%llx caller=0x%llx)",
           sh_thunk_name(c->rip), (unsigned long long)ARG0(c), (unsigned long long)caller);
    return sh_ret(c, 5); /* _URC_END_OF_STACK */
}

static int32_t shim_dl_iterate_phdr(SeCpu *c)
{
    /* Stub: no extra DSOs need guest phdr iteration */
    (void)c;
    return sh_ret(c, 0);
}

static int32_t shim_dladdr(SeCpu *c)
{
    void *info = (void *)(uintptr_t)ARG1(c);
    if (info) memset(info, 0, 32);
    return sh_ret(c, 0);
}

uint64_t sh_eh_resolve(const char *name)
{
    if (strncmp(name, "_Unwind_", 8) == 0)
        return sh_register_thunk(name, shim_unwind_stub);
    if (strcmp(name, "dl_iterate_phdr") == 0)
        return sh_register_thunk(name, shim_dl_iterate_phdr);
    if (strcmp(name, "dladdr") == 0)
        return sh_register_thunk(name, shim_dladdr);
    return 0;
}
