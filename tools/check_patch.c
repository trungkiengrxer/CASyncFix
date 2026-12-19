// Reads the QuartzCore and SkyLight instructions CASyncFix patches in this process's mapping of the shared cache.
// Shared cache text pages are shared, so if the kext patched the page, every process sees it.
// Build: clang -O2 -Wall -Werror -framework QuartzCore -o tools/check_patch tools/check_patch.c
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <sys/sysctl.h>

#include "../CASyncFix/freeze_sites.hpp"

static uint32_t rd32u(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static int32_t  rd32s(const uint8_t *p) { int32_t v;  memcpy(&v, p, 4); return v; }

// Scans QuartzCore __TEXT,__text for `testb $4, off1(%r15); jne +0xb; movl $imm, off2(%r15)` (off2 == off1 + 3).
// Returns pointer to the `movl` instruction (+10 from pattern start), or NULL.
static const uint8_t *findFinishEvery(const uint8_t *text, uint64_t len) {
    if (len < 21) return NULL;
    for (uint64_t i = 0; i <= len - 21; i++) {
        if (text[i] != 0x41 || text[i + 1] != 0xF6 || text[i + 2] != 0x87) continue;
        if (text[i + 7] != 0x04 || text[i + 8] != 0x75 || text[i + 9] != 0x0B) continue;
        if (text[i + 10] != 0x41 || text[i + 11] != 0xC7 || text[i + 12] != 0x87) continue;
        uint32_t off1 = rd32u(text + i + 3), off2 = rd32u(text + i + 13);
        if (off1 < 0x10000 && off2 == off1 + 3) return text + i + 10;
    }
    return NULL;
}

// Scans QuartzCore __TEXT,__text for `movl $0x3f800000, %eax; movl %eax, offA(%rdi); movl $imm, offB(%rdi); movl ..., offC(%rdi)`.
// Returns pointer to the `movl $imm, offB(%rdi)` instruction (+11 from pattern start), or NULL.
static const uint8_t *findFlushEvery(const uint8_t *text, uint64_t len) {
    if (len < 27) return NULL;
    for (uint64_t i = 0; i <= len - 27; i++) {
        if (text[i] != 0xB8 || text[i + 1] != 0x00 || text[i + 2] != 0x00 || text[i + 3] != 0x80 || text[i + 4] != 0x3F) continue;
        if (text[i + 5] != 0x89 || text[i + 6] != 0x87) continue;
        if (text[i + 11] != 0xC7 || text[i + 12] != 0x87) continue;
        if (text[i + 21] != 0xC7 || text[i + 22] != 0x87) continue;
        uint32_t offA = rd32u(text + i + 7), offB = rd32u(text + i + 13), offC = rd32u(text + i + 23);
        if (offA < 0x10000 && offB < 0x10000 && offC < 0x10000) return text + i + 11;
    }
    return NULL;
}

int main(void) {
    char build[32] = {0};
    size_t blen = sizeof(build) - 1;
    if (sysctlbyname("kern.osversion", build, &blen, NULL, 0) != 0) strcpy(build, "unknown");
    const FzBuildProfile *prof = fzFindProfile(build);
    printf("macOS build: %s (%s)\n", build, prof ? "SkyLight profile matched" : "no SkyLight profile");

    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *n = _dyld_get_image_name(i);
        if (!strstr(n, "/QuartzCore.framework/")) continue;
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        unsigned long textSize = 0;
        const uint8_t *text = getsectiondata(mh, "__TEXT", "__text", &textSize);
        if (!text || textSize == 0) { printf("UNEXPECTED: QuartzCore __TEXT,__text missing\n"); return 2; }

        const uint8_t *p = findFinishEvery(text, textSize);
        if (!p) { printf("UNEXPECTED: finish_every instruction not found in QuartzCore\n"); return 2; }
        printf("QuartzCore slide 0x%lx, finish_every bytes:", (long)slide);
        for (int k = 0; k < 11; k++) printf(" %02X", p[k]);
        printf("\n");
        unsigned imm = rd32u(p + 7);
        printf("finish_every immediate = %u -> %s\n", imm, imm == 0 ? "PATCHED (periodic finish disabled)" : "NOT patched");

        // test dl,1 ; je +0x28 in new_metal_context (raster order group gate). Must stay unpatched.
        bool rog = false;
        const uint8_t *scanLo = (p - text > 0x400) ? p - 0x400 : text;
        for (const uint8_t *r = p - 5; r >= scanLo; r--) {
            if (r[0] == 0xF6 && r[1] == 0xC2 && r[2] == 0x01 && ((r[3] == 0x74 && r[4] == 0x28) || (r[3] == 0x90 && r[4] == 0x90))) {
                printf("ROG gate bytes: %02X %02X %02X %02X %02X\n", r[0], r[1], r[2], r[3], r[4]);
                rog = (r[3] == 0x90 && r[4] == 0x90);
                break;
            }
        }
        printf("raster order group gate -> %s\n", rog ? "PATCHED: 0.2.0 still running, install newer kext" : "untouched (correct)");

        const uint8_t *fl = findFlushEvery(text, textSize);
        if (!fl) { printf("UNEXPECTED: flush_every store not found in QuartzCore\n"); return 2; }
        unsigned fe = rd32u(fl + 6);
        printf("flush_every immediate = %u -> %s\n", fe, fe == 64 ? "stock" : "PATCHED");

        if (!prof) {
            printf("SkyLight: no FzBuildProfile for build %s (skipping SkyLight checks)\n", build);
            return imm == 0 && !rog ? 0 : 1;
        }

        // SkyLight sites from active FzBuildProfile. The whole shared cache shares one slide.
        const uint64_t cave = prof->caveStart, caveEnd = prof->caveStart + prof->caveSize;
        for (uint8_t k = 0; k < prof->callCount && k < 3; k++) {
            uint64_t addr = prof->calls[k].staticAddr;
            const uint8_t *c = (const uint8_t *)(addr + slide);
            uint64_t target = addr + 5 + (int64_t)rd32s(c + 1);
            printf("freeze call %c: %02X -> 0x%llx %s\n", 'A' + k, c[0], (unsigned long long)target,
                   c[0] != 0xE8 ? "UNEXPECTED" : target == prof->addrOrigPrepare ? "(stock)" :
                   (target >= cave && target < caveEnd) ? "(wrapper in cave: PATCHED)" : "UNEXPECTED");
        }
        const uint8_t *a = (const uint8_t *)(prof->apply.staticAddr + slide);
        uint64_t atarget = prof->apply.staticAddr + 5 + (int64_t)rd32s(a + 1);
        bool applyStock = prof->recReg == fzRegRbx
            ? (a[0] == 0x83 && a[1] == 0xBB)
            : (a[0] == 0x41 && a[1] == 0x83 && a[2] == 0xBE);
        printf("freeze apply: %02X %02X %02X %02X %02X %02X %02X %02X %s\n",
               a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
               applyStock ? "(stock)" :
               (a[0] == 0xE9 && atarget >= cave && atarget < caveEnd) ? "(jmp to thunk in cave: PATCHED)" : "UNEXPECTED");

        const uint8_t *cv = (const uint8_t *)(cave + slide);
        int blob = 0;
        for (int k = 0; k < 64; k++) blob |= cv[k];
        printf("freeze cave (0x%llx, %u B): %s\n", (unsigned long long)cave, prof->caveSize,
               blob ? "blob present" : "empty (stock)");

        const uint8_t *pr = (const uint8_t *)(prof->ahPresent.staticAddr + slide);
        const uint8_t *nw = (const uint8_t *)(prof->ahNow.staticAddr + slide);
        uint64_t ptarget = prof->ahPresent.staticAddr + 5 + (int64_t)rd32s(pr + 1);
        uint64_t ntarget = prof->ahNow.staticAddr + 5 + (int64_t)rd32s(nw + 1);
        bool pIn = pr[0] == 0xE8 && ptarget >= cave && ptarget + 5 <= caveEnd;
        bool nIn = nw[0] == 0xE8 && ntarget >= cave && ntarget + 5 <= caveEnd;
        const uint8_t *pt = pIn ? (const uint8_t *)(ptarget + slide) : NULL;
        const uint8_t *nt = nIn ? (const uint8_t *)(ntarget + slide) : NULL;
        printf("present ahead +374: %02X -> 0x%llx %s\n", pr[0], (unsigned long long)(pr[0] == 0xE8 ? ptarget : 0),
               pr[0] == 0xF3 && pr[1] == 0x0F && pr[2] == 0x5A ? "(stock)" :
               pIn && pt[0] == 0x48 && pt[4] == 0xBF ? "(blob thunk: PATCHED)" : "UNEXPECTED");
        printf("present ahead +388: %02X -> 0x%llx %s\n", nw[0], (unsigned long long)ntarget,
               nw[0] != 0xE8 ? "UNEXPECTED" : ntarget == prof->addrNow ? "(stock)" :
               nIn && nt[0] == 0x48 && nt[4] == 0x4C ? "(blob thunk: PATCHED)" : "UNEXPECTED");

        if (prof->flat.staticAddr != 0 && prof->flat.len != 0) {
            const uint8_t *g = (const uint8_t *)(prof->flat.staticAddr + slide);
            uint64_t gtarget = prof->flat.staticAddr + 5 + (int64_t)rd32s(g + 1);
            bool gIn = g[0] == 0xE9 && gtarget >= cave && gtarget + 3 <= caveEnd;
            const uint8_t *gt = gIn ? (const uint8_t *)(gtarget + slide) : NULL;
            bool gThunkOk = gIn && (prof->recReg == fzRegRbx
                ? (gt[0] == 0x48 && gt[1] == 0x89 && gt[2] == 0xDF)   /* movq %rbx, %rdi */
                : (gt[0] == 0x4C && gt[1] == 0x89 && gt[2] == 0xF7)); /* movq %r14, %rdi */
            printf("forced flatten: %02X %02X %02X %02X %02X %s\n", g[0], g[1], g[2], g[3], g[4],
                   g[0] == 0x48 && g[1] == 0x83 && g[2] == 0x3D ? "(stock)" :
                   gThunkOk ? "(jmp to thunk in cave: PATCHED)" :
                   g[0] == 0xE9 ? "(jmp to another cave, e.g. older kext)" : "UNEXPECTED");
        } else {
            printf("forced flatten: disabled on build %s\n", prof->build);
        }

        // Blob config {magic "FCFG", mode, budgetNs, animHz, resizeHz, winSpillOff, ...}, 8-byte aligned in the cave.
        for (uint64_t off = 0; blob && off + 28 <= prof->caveSize; off += 8) {
            uint32_t f[7];
            memcpy(f, cv + off, sizeof f);
            if (f[0] != 0x46434647u || f[1] > 2 || f[4] > 60 || f[5] > 61) continue;
            printf("blob config: freeze mode %u, content refresh %u Hz (0 = frozen), resize refresh %u Hz, winSpillOff %d\n",
                   f[1], f[4], f[5], (int32_t)f[6]);
            break;
        }
        return imm == 0 && !rog ? 0 : 1;
    }
    printf("QuartzCore not loaded\n");
    return 3;
}
