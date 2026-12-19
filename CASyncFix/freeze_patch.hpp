//
//  freeze_patch.hpp
//  CASyncFix.kext
//
// Page patches of the window-freeze & forced-flatten features, shared by the kernel plugin and host tests.
// Each function takes an active FzBuildProfile and patches a page only when it is the expected page of the main
// cache file (fileOff) and its exact stock pattern sits at the expected page offset; anything else is untouched.
// All rel32 values and FzConfig symbol deltas are slide-invariant.
//

#ifndef freeze_patch_hpp
#define freeze_patch_hpp

#include <stddef.h>
#include <stdint.h>

#include "freeze_sites.hpp"
#include "freeze_blob.inc"
#include "flat_policy.h"

static_assert(fzOffAnchor == 0, "fz_anchor must be byte 0 of the blob");
static_assert(fzOffResumeJmp == fzOffApplyOrigInsn + 8, "apply orig insn placeholder must sit immediately before resume jmp");

static constexpr size_t fzConfigSize = 0xb0;

static inline uint64_t fzFileOff(const FzBuildProfile &p, const FzSite &s) {
    if (s.staticAddr < p.cacheBase) return UINT64_MAX;
    return (s.staticAddr - p.cacheBase) & ~0xfffULL;
}

static inline bool fzRel32Fits(int64_t rel) {
    return rel >= (-2147483647LL - 1LL) && rel <= 2147483647LL;
}

static inline bool fzAt(const uint8_t *page, size_t n, const FzSite &s) {
    if (page == nullptr || s.staticAddr == 0 || s.len == 0 || s.len > sizeof(s.find)) return false;
    if (n < (size_t)s.pageOff + s.len) return false;
    for (size_t i = 0; i < s.len; i++)
        if (page[s.pageOff + i] != s.find[i]) return false;
    return true;
}

static inline void fzPut16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

static inline void fzPut32(uint8_t *p, int64_t v) {
    for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(static_cast<uint64_t>(v) >> (8 * i));
}

static inline void fzPut64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (8 * i));
}

static inline size_t fzApplyThunkOff(const FzBuildProfile &p) {
    return p.recReg == fzRegRbx ? fzOffApplyThunkRbx : fzOffApplyThunkR14;
}

static inline size_t fzFlatThunkOff(const FzBuildProfile &p) {
    return p.recReg == fzRegRbx ? fzOffFlatThunkRbx : fzOffFlatThunkR14;
}

static inline bool fzProfileCaveValid(const FzBuildProfile &p) {
    if (p.caveStart < p.cacheBase || p.cave.staticAddr < p.cacheBase) return false;
    size_t caveOff = static_cast<size_t>(p.caveStart & 0xfffULL);
    if (p.caveSize < fzBlobLen || (p.caveStart & 0xfULL) != 0) return false;
    if (caveOff + p.caveSize != 0x1000) return false;
    if (p.cave.staticAddr == 0 || p.cave.len == 0) return false;
    if (p.cave.pageOff != (p.cave.staticAddr & 0xfffULL)) return false;
    if ((p.cave.staticAddr & ~0xfffULL) != (p.caveStart & ~0xfffULL)) return false;
    if ((size_t)p.cave.pageOff + p.cave.len >= caveOff) return false;   // keep >= 1 guard/NUL byte before caveStart
    return p.recReg <= fzRegRbx;
}

// Redirects `callq ca_prepare_begin_window_update` at all call sites (2 or 3) to the blob's timing wrapper.
static inline bool fzPatchCalls(const FzBuildProfile &p, uint8_t *page, size_t n, uint64_t fileOff) {
    if (!fzProfileCaveValid(p)) return false;
    bool patched = false;
    for (uint8_t i = 0; i < p.callCount && i < 3; i++) {
        const FzSite &s = p.calls[i];
        if (s.len < 5 || fileOff != fzFileOff(p, s) || !fzAt(page, n, s)) continue;
        int64_t rel = (int64_t)(p.caveStart + fzOffWrapper) - (int64_t)(s.staticAddr + 5);
        if (!fzRel32Fits(rel)) continue;
        fzPut32(page + s.pageOff + 1, rel);
        patched = true;
    }
    return patched;
}

// Replaces `cmpl $0x0, <recDirtyOff>(%reg)` (8 bytes for %r14, 7 bytes for %rbx) with `jmp fz_apply_thunk_*` + nops.
static inline bool fzPatchApply(const FzBuildProfile &p, uint8_t *page, size_t n, uint64_t fileOff) {
    if (!fzProfileCaveValid(p)) return false;
    if (p.applyResume <= p.apply.staticAddr) return false;
    size_t applyLen = static_cast<size_t>(p.applyResume - p.apply.staticAddr);
    if (applyLen < 5 || applyLen > p.apply.len) return false;
    if (fileOff != fzFileOff(p, p.apply) || !fzAt(page, n, p.apply)) return false;
    int64_t rel = (int64_t)(p.caveStart + fzApplyThunkOff(p)) - (int64_t)(p.apply.staticAddr + 5);
    if (!fzRel32Fits(rel)) return false;
    uint8_t *q = page + p.apply.pageOff;
    q[0] = 0xE9;
    fzPut32(q + 1, rel);
    for (size_t i = 5; i < applyLen; i++) q[i] = 0x90;
    return true;
}

// Replaces the 8-byte `cmpq $-1, once(%rip)` at the flatten-decision convergence point with `jmp fz_flat_thunk_*` + nops.
static inline bool fzPatchFlat(const FzBuildProfile &p, uint8_t *page, size_t n, uint64_t fileOff) {
    if (!fzProfileCaveValid(p)) return false;
    if (p.flat.staticAddr == 0 || p.flat.len == 0 || p.flatResume <= p.flat.staticAddr) return false;
    size_t flatLen = static_cast<size_t>(p.flatResume - p.flat.staticAddr);
    if (flatLen < 5 || flatLen > p.flat.len) return false;
    if (fileOff != fzFileOff(p, p.flat) || !fzAt(page, n, p.flat)) return false;
    int64_t rel = (int64_t)(p.caveStart + fzFlatThunkOff(p)) - (int64_t)(p.flat.staticAddr + 5);
    if (!fzRel32Fits(rel)) return false;
    uint8_t *q = page + p.flat.pageOff;
    q[0] = 0xE9;
    fzPut32(q + 1, rel);
    for (size_t i = 5; i < flatLen; i++) q[i] = 0x90;
    return true;
}

// Copies the build-independent blob into the verified zero tail cave, then writes FzConfig (runtime mode/budget/rates,
// winSpillOff, all 15 symbol deltas relative to caveStart, all 12 struct offsets), the exact replaced apply cmpl
// instruction, and the thunks' exit jmps.
static inline bool fzPatchCave(const FzBuildProfile &p, uint8_t *page, size_t n, uint64_t fileOff,
                               uint32_t mode, uint64_t budgetNs,
                               uint32_t animHz = FP_REFRESH_HZ_DEFAULT, uint32_t resizeHz = FP_RESIZE_HZ_DEFAULT) {
    if (!fzProfileCaveValid(p)) return false;
    if (fileOff != fzFileOff(p, p.cave) || !fzAt(page, n, p.cave) || n < 0x1000) return false;
    int64_t applyRel = (int64_t)p.applyResume - (int64_t)(p.caveStart + fzOffResumeJmp + 5);
    if (!fzRel32Fits(applyRel)) return false;
    bool hasFlat = (p.flat.staticAddr != 0 && p.flat.len != 0 && p.flatResume != 0);
    int64_t flatRel = hasFlat ? (int64_t)p.flatResume - (int64_t)(p.caveStart + fzOffFlatResumeJmp + 5) : 0;
    if (hasFlat && !fzRel32Fits(flatRel)) return false;

    size_t caveOff = static_cast<size_t>(p.caveStart & 0xfffULL);
    for (size_t i = caveOff; i < 0x1000; i++)
        if (page[i] != 0) return false;   // not the pristine cave (already patched, or a different page)

    uint8_t *c = page + caveOff;
    for (size_t i = 0; i < fzBlobLen; i++) c[i] = fzBlob[i];

    /* FzConfig (0xb0 bytes at fzOffConfig) */
    uint8_t *cfg = c + fzOffConfig;
    fzPut32(cfg + 0x04, mode);
    fzPut64(cfg + 0x08, budgetNs);
    fzPut32(cfg + 0x10, animHz);
    fzPut32(cfg + 0x14, resizeHz);
    fzPut32(cfg + 0x18, p.winSpillOff);
    fzPut32(cfg + 0x1c, 0);

    /* 15 runtime symbol deltas relative to fz_anchor (caveStart) */
    fzPut64(cfg + 0x20, p.addrVmRegion       - p.caveStart);
    fzPut64(cfg + 0x28, p.addrVmAllocate     - p.caveStart);
    fzPut64(cfg + 0x30, p.addrTime           - p.caveStart);
    fzPut64(cfg + 0x38, p.addrTaskSelf       - p.caveStart);
    fzPut64(cfg + 0x40, p.addrAlwaysMode     - p.caveStart);
    fzPut64(cfg + 0x48, p.addrOrigPrepare    - p.caveStart);
    fzPut64(cfg + 0x50, p.addrNow            - p.caveStart);
    fzPut64(cfg + 0x58, p.addrNextVbl        - p.caveStart);
    fzPut64(cfg + 0x60, p.addrOsLogImpl      - p.caveStart);
    fzPut64(cfg + 0x68, p.addrDso            - p.caveStart);
    fzPut64(cfg + 0x70, p.addrDefaultLog     - p.caveStart);
    fzPut64(cfg + 0x78, p.addrProbeFmt       - p.caveStart);
    fzPut64(cfg + 0x80, p.addrSessionRef     - p.caveStart);
    fzPut64(cfg + 0x88, p.addrChangeDetected - p.caveStart);
    fzPut64(cfg + 0x90, p.addrFlatOnce       - p.caveStart);

    /* 12 build-specific struct offsets */
    fzPut16(cfg + 0x98, p.recDirtyOff);
    fzPut16(cfg + 0x9a, p.recModeOff);
    fzPut16(cfg + 0x9c, p.recFlags0Off);
    fzPut16(cfg + 0x9e, p.recFlags1Off);
    fzPut16(cfg + 0xa0, p.recPolicyOff);
    fzPut16(cfg + 0xa2, p.recPrevDOff);
    fzPut16(cfg + 0xa4, p.recPrevROff);
    fzPut16(cfg + 0xa6, p.recDecisionOff);
    fzPut16(cfg + 0xa8, p.recReasonOff);
    fzPut16(cfg + 0xaa, p.recNowOff);
    fzPut16(cfg + 0xac, p.pkgDraggedOff);
    fzPut16(cfg + 0xae, p.pkgSwipeOff);

    /* Re-executed original cmpl instruction right before _fz_resume_jmp (8 bytes, zero register clobber) */
    uint8_t *orig = c + fzOffApplyOrigInsn;
    if (p.recReg == fzRegRbx) {
        /* cmpl $0x0, disp32(%rbx) (7 bytes: 83 BB <disp32> 00) + nop (90) */
        orig[0] = 0x83;
        orig[1] = 0xBB;
        fzPut32(orig + 2, p.recDirtyOff);
        orig[6] = 0x00;
        orig[7] = 0x90;
    } else {
        /* cmpl $0x0, disp32(%r14) (8 bytes: 41 83 BE <disp32> 00) */
        orig[0] = 0x41;
        orig[1] = 0x83;
        orig[2] = 0xBE;
        fzPut32(orig + 3, p.recDirtyOff);
        orig[7] = 0x00;
    }

    fzPut32(c + fzOffResumeJmp + 1, applyRel);
    if (hasFlat) fzPut32(c + fzOffFlatResumeJmp + 1, flatRel);
    return true;
}

#endif /* freeze_patch_hpp */
