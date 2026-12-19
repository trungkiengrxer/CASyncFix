//
//  ahead_patch.hpp
//  CASyncFix.kext
//
// Present every frame exactly two refreshes after its animation time (SkyLight, per-build FzBuildProfile).
//
// Every window's CoreAnimation time for an update is S = WSDisplayScheduleGetPrevNextVBL().next
// (on a non-VRR, non-APT display), the vblank the update was scheduled for.
// CDDisplay::present_update asks CoreDisplay for the first vblank at or after S - 0.5 ms; glass - S then varies between
// 0 and 1 refresh (timer vs app-commit updates), which moves things on screen by a refresh while frames are on time.
// Both present_update branches call into the freeze blob, which returns S + 2 refreshes - 0.5 ms
// (fz_present_target, freeze_blob/blob.c); the probe build also logs S, now and the target for every present.
//
//   present: CDDisplay::present_update+374 (vsync branch, xmm0 = S)
//            cvtss2sd cgdebug::updater_wakeup_delay(%rip), %xmm1 ; subsd %xmm1, %xmm0
//         -> callq fz_present374_thunk ; nopl 0(%rax)  (7 bytes)
//   now:     CDDisplay::present_update+388 (other branch): callq SLSCurrentRealTime -> callq fz_present388_thunk
//            (S of this display: r14 = this, callee-saved from +23 on).
//   Both branches merge at +393 after a call on one side, so no caller-saved register is live across the change, and
//   both are 16-byte aligned call sites.
//

#ifndef ahead_patch_hpp
#define ahead_patch_hpp

#include "freeze_patch.hpp"

static inline bool ahPatchPresent(const FzBuildProfile &p, uint8_t *page, size_t n, uint64_t fileOff) {
    if (!fzProfileCaveValid(p) || p.ahPresent.len < ahPresentLen) return false;
    if (fileOff != fzFileOff(p, p.ahPresent) || !fzAt(page, n, p.ahPresent)) return false;
    int64_t rel = (int64_t)(p.caveStart + fzOffPresent374) - (int64_t)(p.ahPresent.staticAddr + 5);
    if (!fzRel32Fits(rel)) return false;
    uint8_t *q = page + p.ahPresent.pageOff;
    q[0] = 0xE8;                                                           // callq fz_present374_thunk
    fzPut32(q + 1, rel);
    q[5] = 0x0F; q[6] = 0x1F; q[7] = 0x80; q[8] = q[9] = q[10] = q[11] = 0;  // nopl 0(%rax) (7 bytes)
    return true;
}

static inline bool ahPatchNow(const FzBuildProfile &p, uint8_t *page, size_t n, uint64_t fileOff) {
    if (!fzProfileCaveValid(p) || p.ahNow.len < 5) return false;
    if (fileOff != fzFileOff(p, p.ahNow) || !fzAt(page, n, p.ahNow)) return false;
    int64_t rel = (int64_t)(p.caveStart + fzOffPresent388) - (int64_t)(p.ahNow.staticAddr + 5);
    if (!fzRel32Fits(rel)) return false;
    fzPut32(page + p.ahNow.pageOff + 1, rel);
    return true;
}

#endif /* ahead_patch_hpp */
