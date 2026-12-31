// Host test for the multi-build window-freeze & forced-flatten page patches (CASyncFix/freeze_patch.hpp).
//
// Run from the repository root (after CASyncFix/freeze_blob/build_blob.sh):
//   clang++ -std=c++17 Tests/freeze_patch_test.cpp -o /tmp/fz_patch && /tmp/fz_patch

#include "../CASyncFix/freeze_patch.hpp"

#include <cstdio>
#include <cstring>
#include <vector>
#include <sys/sysctl.h>

static int failures = 0;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += ok ? 0 : 1;
}

static const size_t PAGE = 4096;
static const char *kCache = "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h";

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static int32_t  rd32(const uint8_t *p) { int32_t v;  memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static std::vector<uint8_t> pageWith(const FzSite &s) {
    std::vector<uint8_t> p(PAGE, 0xCC);
    memcpy(&p[s.pageOff], s.find, s.len);
    return p;
}
static size_t diffs(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) {
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i++) n += a[i] != b[i];
    return n;
}
static const FzBuildProfile *hostProfile() {
    char build[32] = {};
    size_t len = sizeof build - 1;
    if (sysctlbyname("kern.osversion", build, &len, nullptr, 0) != 0) return nullptr;
    return fzFindProfile(build);
}

int main() {
    // Profile lookup API & full-table validation across every shipped FzBuildProfile
    const FzBuildProfile *p25g72 = fzFindProfile("25G72");
    check(p25g72 != nullptr && strcmp(p25g72->build, "25G72") == 0, "fzFindProfile matches 25G72");
    check(fzProfileCount == 9, "fzProfiles contains all 9 verified 25G builds (25G72..25G450)");
    check(fzFindProfile("99Z999") == nullptr && fzFindProfile("") == nullptr && fzFindProfile(nullptr) == nullptr,
          "fzFindProfile rejects unknown / empty / null builds");
    if (!p25g72) return 1;

    for (size_t idx = 0; idx < fzProfileCount; idx++) {
        const FzBuildProfile &bp = fzProfiles[idx];
        char msg[128];
        bool ok = fzFindProfile(bp.build) == &bp && fzProfileCaveValid(bp);
        for (uint8_t ci = 0; ci < bp.callCount && ci < 3; ci++) {
            const FzSite &cs = bp.calls[ci];
            std::vector<uint8_t> cp = pageWith(cs);
            int32_t want = (int32_t)(bp.caveStart + fzOffWrapper - (cs.staticAddr + 5));
            ok &= fzPatchCalls(bp, cp.data(), cp.size(), fzFileOff(bp, cs)) &&
                  cp[cs.pageOff] == 0xE8 && rd32(&cp[cs.pageOff + 1]) == want &&
                  !fzPatchCalls(bp, cp.data(), cp.size(), fzFileOff(bp, cs));
        }
        {
            std::vector<uint8_t> ap = pageWith(bp.apply);
            int32_t want = (int32_t)(bp.caveStart + fzApplyThunkOff(bp) - (bp.apply.staticAddr + 5));
            ok &= fzPatchApply(bp, ap.data(), ap.size(), fzFileOff(bp, bp.apply)) &&
                  ap[bp.apply.pageOff] == 0xE9 && rd32(&ap[bp.apply.pageOff + 1]) == want &&
                  !fzPatchApply(bp, ap.data(), ap.size(), fzFileOff(bp, bp.apply));
        }
        if (bp.flat.staticAddr != 0 && bp.flat.len != 0) {
            std::vector<uint8_t> fp = pageWith(bp.flat);
            int32_t want = (int32_t)(bp.caveStart + fzFlatThunkOff(bp) - (bp.flat.staticAddr + 5));
            ok &= fzPatchFlat(bp, fp.data(), fp.size(), fzFileOff(bp, bp.flat)) &&
                  fp[bp.flat.pageOff] == 0xE9 && rd32(&fp[bp.flat.pageOff + 1]) == want &&
                  !fzPatchFlat(bp, fp.data(), fp.size(), fzFileOff(bp, bp.flat));
        }
        {
            std::vector<uint8_t> cv(PAGE, 0);
            memcpy(&cv[bp.cave.pageOff], bp.cave.find, bp.cave.len);
            size_t off = static_cast<size_t>(bp.caveStart & 0xfffULL);
            int32_t wantA = (int32_t)(bp.applyResume - (bp.caveStart + fzOffResumeJmp + 5));
            int32_t wantF = (int32_t)(bp.flatResume  - (bp.caveStart + fzOffFlatResumeJmp + 5));
            ok &= fzPatchCave(bp, cv.data(), cv.size(), fzFileOff(bp, bp.cave), 2, 6000000) &&
                  rd32(&cv[off + fzOffResumeJmp + 1]) == wantA &&
                  (bp.flatResume == 0 || rd32(&cv[off + fzOffFlatResumeJmp + 1]) == wantF) &&
                  rd64(&cv[off + fzOffConfig + 0x90]) == bp.addrFlatOnce - bp.caveStart &&
                  !fzPatchCave(bp, cv.data(), cv.size(), fzFileOff(bp, bp.cave), 2, 6000000);
        }
        if (bp.caveSize < fzBlobLen) {      // a build whose cave is too small for the blob keeps QuartzCore only
            std::vector<uint8_t> fp2(PAGE, 0), cv2(PAGE, 0);
            memcpy(&fp2[bp.flat.pageOff], bp.flat.find, bp.flat.len); memcpy(&cv2[bp.cave.pageOff], bp.cave.find, bp.cave.len);
            check(!fzProfileCaveValid(bp) && !fzPatchFlat(bp, fp2.data(), PAGE, fzFileOff(bp, bp.flat)) &&
                  !fzPatchCave(bp, cv2.data(), PAGE, fzFileOff(bp, bp.cave), 0, 6000000), "cave too small: neither half of the pair is written");
            continue;
        }
        snprintf(msg, sizeof msg, "fzProfiles[%zu] (%s): valid cave, calls/apply/flat/cave rel32 & idempotent", idx, bp.build);
        check(ok, msg);
    }

    const FzBuildProfile &prof = *p25g72;
    const size_t caveOff = static_cast<size_t>(prof.caveStart & 0xfffULL);

    // calls: rel32 retargeted to the wrapper, nothing else changes
    for (uint8_t i = 0; i < prof.callCount; i++) {
        const FzSite &s = prof.calls[i];
        std::vector<uint8_t> p = pageWith(s), orig = p;
        bool ok = fzPatchCalls(prof, p.data(), p.size(), fzFileOff(prof, s));
        int32_t want = (int32_t)(prof.caveStart + fzOffWrapper - (s.staticAddr + 5));
        check(ok && p[s.pageOff] == 0xE8 && rd32(&p[s.pageOff + 1]) == want && diffs(p, orig) <= 4,
              i == 0 ? "call A retargeted to wrapper" : "call B retargeted to wrapper");
        std::vector<uint8_t> again = p;
        check(!fzPatchCalls(prof, again.data(), again.size(), fzFileOff(prof, s)) && again == p, "calls: idempotent");
    }
    {   // apply (%r14, 8 bytes): E9 rel32 to fz_apply_thunk_r14 + 3 nops
        std::vector<uint8_t> p = pageWith(prof.apply), orig = p;
        bool ok = fzPatchApply(prof, p.data(), p.size(), fzFileOff(prof, prof.apply));
        int32_t want = (int32_t)(prof.caveStart + fzOffApplyThunkR14 - (prof.apply.staticAddr + 5));
        const uint8_t *q = &p[prof.apply.pageOff];
        check(ok && q[0] == 0xE9 && rd32(q + 1) == want && q[5] == 0x90 && q[6] == 0x90 && q[7] == 0x90 &&
              diffs(p, orig) <= 8, "apply (%r14): jmp to thunk_r14 + 3 nops");
        std::vector<uint8_t> again = p;
        check(!fzPatchApply(prof, again.data(), again.size(), fzFileOff(prof, prof.apply)) && again == p, "apply: idempotent");
    }
    {   // wrong_file_offset_rejected: same bytes at another file offset are never patched
        std::vector<uint8_t> a = pageWith(prof.calls[0]), ao = a, b = pageWith(prof.apply), bo = b;
        std::vector<uint8_t> c(PAGE, 0);
        memcpy(&c[prof.cave.pageOff], prof.cave.find, prof.cave.len);
        std::vector<uint8_t> co = c;
        bool any = fzPatchCalls(prof, a.data(), PAGE, fzFileOff(prof, prof.calls[0]) + 0x1000) ||
                   fzPatchApply(prof, b.data(), PAGE, fzFileOff(prof, prof.apply) + 0x1000) ||
                   fzPatchCave(prof, c.data(), PAGE, fzFileOff(prof, prof.cave) + 0x1000, 2, 6000000);
        check(!any && a == ao && b == bo && c == co, "wrong_file_offset_rejected");
    }
    {   // cave: blob copied, full FzConfig (15 deltas + 12 offsets + winSpillOff), orig cmpl, both resume jmps
        std::vector<uint8_t> p(PAGE, 0);
        memcpy(&p[prof.cave.pageOff], prof.cave.find, prof.cave.len);
        bool ok = fzPatchCave(prof, p.data(), p.size(), fzFileOff(prof, prof.cave), 1, 4000000);
        bool blobOk = true;
        for (size_t i = 0; i < fzBlobLen; i++) {
            if (i >= fzOffConfig && i < fzOffConfig + fzConfigSize) continue;
            if (i >= fzOffApplyOrigInsn && i < fzOffApplyOrigInsn + 8) continue;
            if (i >= fzOffResumeJmp + 1 && i < fzOffResumeJmp + 5) continue;
            if (i >= fzOffFlatResumeJmp + 1 && i < fzOffFlatResumeJmp + 5) continue;
            blobOk &= p[caveOff + i] == fzBlob[i];
        }
        const uint8_t *c = &p[caveOff];
        const uint8_t *cfg = c + fzOffConfig;
        int32_t wantApply = (int32_t)(prof.applyResume - (prof.caveStart + fzOffResumeJmp + 5));
        int32_t wantFlat  = (int32_t)(prof.flatResume  - (prof.caveStart + fzOffFlatResumeJmp + 5));
        check(ok && blobOk, "cave: blob copied intact");
        check(rd32(cfg + 0x00) == 0x46434647 && rd32(cfg + 0x04) == 1 && rd64(cfg + 0x08) == 4000000 &&
              rd32(cfg + 0x18) == prof.winSpillOff, "cave: config header & winSpillOff written");
        bool deltasOk =
            rd64(cfg + 0x20) == prof.addrVmRegion       - prof.caveStart &&
            rd64(cfg + 0x28) == prof.addrVmAllocate     - prof.caveStart &&
            rd64(cfg + 0x30) == prof.addrTime           - prof.caveStart &&
            rd64(cfg + 0x38) == prof.addrTaskSelf       - prof.caveStart &&
            rd64(cfg + 0x40) == prof.addrAlwaysMode     - prof.caveStart &&
            rd64(cfg + 0x48) == prof.addrOrigPrepare    - prof.caveStart &&
            rd64(cfg + 0x50) == prof.addrNow            - prof.caveStart &&
            rd64(cfg + 0x58) == prof.addrNextVbl        - prof.caveStart &&
            rd64(cfg + 0x60) == prof.addrOsLogImpl      - prof.caveStart &&
            rd64(cfg + 0x68) == prof.addrDso            - prof.caveStart &&
            rd64(cfg + 0x70) == prof.addrDefaultLog     - prof.caveStart &&
            rd64(cfg + 0x78) == prof.addrProbeFmt       - prof.caveStart &&
            rd64(cfg + 0x80) == prof.addrSessionRef     - prof.caveStart &&
            rd64(cfg + 0x88) == prof.addrChangeDetected - prof.caveStart &&
            rd64(cfg + 0x90) == prof.addrFlatOnce       - prof.caveStart;
        check(deltasOk, "cave: all 15 runtime symbol deltas written relative to caveStart");
        bool offsOk =
            rd16(cfg + 0x98) == prof.recDirtyOff    && rd16(cfg + 0x9a) == prof.recModeOff &&
            rd16(cfg + 0x9c) == prof.recFlags0Off   && rd16(cfg + 0x9e) == prof.recFlags1Off &&
            rd16(cfg + 0xa0) == prof.recPolicyOff   && rd16(cfg + 0xa2) == prof.recPrevDOff &&
            rd16(cfg + 0xa4) == prof.recPrevROff    && rd16(cfg + 0xa6) == prof.recDecisionOff &&
            rd16(cfg + 0xa8) == prof.recReasonOff   && rd16(cfg + 0xaa) == prof.recNowOff &&
            rd16(cfg + 0xac) == prof.pkgDraggedOff  && rd16(cfg + 0xae) == prof.pkgSwipeOff;
        check(offsOk, "cave: all 12 struct offsets written");
        const uint8_t wantOrigR14[8] = {0x41, 0x83, 0xBE, 0xC8, 0x00, 0x00, 0x00, 0x00};
        check(memcmp(c + fzOffApplyOrigInsn, wantOrigR14, 8) == 0, "cave: apply_orig_insn is cmpl $0, 0xc8(%r14)");
        check(c[fzOffResumeJmp] == 0xE9 && rd32(c + fzOffResumeJmp + 1) == wantApply, "cave: apply resume jmp filled");
        check(c[fzOffFlatResumeJmp] == 0xE9 && rd32(c + fzOffFlatResumeJmp + 1) == wantFlat, "cave: flat resume jmp filled");
        std::vector<uint8_t> again = p;
        check(!fzPatchCave(prof, again.data(), again.size(), fzFileOff(prof, prof.cave), 1, 4000000) && again == p,
              "cave: idempotent");
    }
    {   // flat: 8-byte cmpq becomes jmp fz_flat_thunk_r14 + 3 nops
        std::vector<uint8_t> p = pageWith(prof.flat), orig = p;
        bool ok = fzPatchFlat(prof, p.data(), p.size(), fzFileOff(prof, prof.flat));
        int32_t want = (int32_t)(prof.caveStart + fzOffFlatThunkR14 - (prof.flat.staticAddr + 5));
        const uint8_t *q = &p[prof.flat.pageOff];
        check(ok && q[0] == 0xE9 && rd32(q + 1) == want && q[5] == 0x90 && q[6] == 0x90 && q[7] == 0x90 &&
              diffs(p, orig) <= 8 && memcmp(q + 8, prof.flat.find + 8, prof.flat.len - 8) == 0,
              "flat (%r14): jmp to flat_thunk_r14 + 3 nops, jne untouched");
        std::vector<uint8_t> again = p;
        check(!fzPatchFlat(prof, again.data(), again.size(), fzFileOff(prof, prof.flat)) && again == p, "flat: idempotent");
        std::vector<uint8_t> w = pageWith(prof.flat), wo = w;
        check(!fzPatchFlat(prof, w.data(), PAGE, fzFileOff(prof, prof.flat) + 0x1000) && w == wo, "flat: wrong file offset rejected");
        check(!fzPatchFlat(prof, nullptr, PAGE, fzFileOff(prof, prof.flat)), "flat: null page rejected");
    }
    {   // boot-arg refresh rates written
        std::vector<uint8_t> q(PAGE, 0);
        memcpy(&q[prof.cave.pageOff], prof.cave.find, prof.cave.len);
        check(fzPatchCave(prof, q.data(), q.size(), fzFileOff(prof, prof.cave), 0, 6000000, 4, 30) &&
              rd32(&q[caveOff + fzOffConfig + 0x10]) == 4 && rd32(&q[caveOff + fzOffConfig + 0x14]) == 30,
              "cave: boot-arg refresh rates written");
        check(rd32(&fzBlob[fzOffConfig + 0x10]) == FP_REFRESH_HZ_DEFAULT && rd32(&fzBlob[fzOffConfig + 0x14]) == FP_RESIZE_HZ_DEFAULT,
              "blob carries the same default rates");
    }
    {   // Multi-build synthetic test 1: 26.3-style %rbx profile (7-byte apply cmpl, -0x2f8 spill, different pkg offsets)
        FzBuildProfile rbxProf = prof;
        rbxProf.build = "25D125-sim";
        rbxProf.recReg = fzRegRbx;
        rbxProf.winSpillOff = -0x2f8;
        rbxProf.recDirtyOff = 0xc8;
        rbxProf.pkgDraggedOff = 0x110;
        rbxProf.pkgSwipeOff = 0x3d0;
        const uint8_t rbxApplyBytes[16] = {0x83, 0xBB, 0xC8, 0x00, 0x00, 0x00, 0x00, 0x4C,
                                           0x8B, 0xAD, 0xE8, 0xFC, 0xFF, 0xFF, 0x0F, 0x84};
        memcpy(rbxProf.apply.find, rbxApplyBytes, 16);
        rbxProf.applyResume = rbxProf.apply.staticAddr + 7;   // 7-byte cmpl $0, 0xc8(%rbx)

        std::vector<uint8_t> ap = pageWith(rbxProf.apply);
        bool apOk = fzPatchApply(rbxProf, ap.data(), ap.size(), fzFileOff(rbxProf, rbxProf.apply));
        int32_t wantAp = (int32_t)(rbxProf.caveStart + fzOffApplyThunkRbx - (rbxProf.apply.staticAddr + 5));
        const uint8_t *q = &ap[rbxProf.apply.pageOff];
        check(apOk && q[0] == 0xE9 && rd32(q + 1) == wantAp && q[5] == 0x90 && q[6] == 0x90 && q[7] == 0x4C,
              "multi-build %rbx apply: 7-byte jmp to thunk_rbx + 2 nops, byte 7 untouched");

        std::vector<uint8_t> fl = pageWith(rbxProf.flat);
        bool flOk = fzPatchFlat(rbxProf, fl.data(), fl.size(), fzFileOff(rbxProf, rbxProf.flat));
        int32_t wantFl = (int32_t)(rbxProf.caveStart + fzOffFlatThunkRbx - (rbxProf.flat.staticAddr + 5));
        check(flOk && fl[rbxProf.flat.pageOff] == 0xE9 && rd32(&fl[rbxProf.flat.pageOff + 1]) == wantFl,
              "multi-build %rbx flat: jmp to flat_thunk_rbx");

        std::vector<uint8_t> cv(PAGE, 0);
        memcpy(&cv[rbxProf.cave.pageOff], rbxProf.cave.find, rbxProf.cave.len);
        bool cvOk = fzPatchCave(rbxProf, cv.data(), cv.size(), fzFileOff(rbxProf, rbxProf.cave), 2, 6000000);
        const uint8_t wantOrigRbx[8] = {0x83, 0xBB, 0xC8, 0x00, 0x00, 0x00, 0x00, 0x90};
        check(cvOk && memcmp(&cv[caveOff + fzOffApplyOrigInsn], wantOrigRbx, 8) == 0 &&
              rd32(&cv[caveOff + fzOffConfig + 0x18]) == -0x2f8 &&
              rd16(&cv[caveOff + fzOffConfig + 0xac]) == 0x110 && rd16(&cv[caveOff + fzOffConfig + 0xae]) == 0x3d0,
              "multi-build %rbx cave: 7B cmpl(%rbx)+nop, -0x2f8 spill, 0x110/0x3d0 pkg offsets");
    }
    {   // Multi-build synthetic test 2: 26.0-style 3-call-site profile, 0xc0 dirty, 0x6e0 decision, flat disabled
        FzBuildProfile p260 = prof;
        p260.build = "25A354-sim";
        p260.callCount = 3;
        p260.calls[2] = p260.calls[0];
        p260.calls[2].staticAddr = (p260.calls[0].staticAddr & ~0xfffULL) + 0xc10;
        p260.calls[2].pageOff = 0xc10;
        p260.recDirtyOff = 0xc0;
        p260.recDecisionOff = 0x6e0;
        p260.flat = {0, 0, 0, {0}};
        p260.flatResume = 0;

        std::vector<uint8_t> cp(PAGE, 0xCC);
        for (int i = 0; i < 3; i++) memcpy(&cp[p260.calls[i].pageOff], p260.calls[i].find, p260.calls[i].len);
        bool cOk = fzPatchCalls(p260, cp.data(), cp.size(), fzFileOff(p260, p260.calls[0]));
        bool all3 = cOk;
        for (int i = 0; i < 3; i++) {
            int32_t want = (int32_t)(p260.caveStart + fzOffWrapper - (p260.calls[i].staticAddr + 5));
            all3 &= rd32(&cp[p260.calls[i].pageOff + 1]) == want;
        }
        check(all3, "multi-build 26.0: all 3 prepare_coreanimation call sites patched on one page");

        std::vector<uint8_t> fp = pageWith(prof.flat), fpo = fp;
        check(!fzPatchFlat(p260, fp.data(), fp.size(), fzFileOff(prof, prof.flat)) && fp == fpo,
              "multi-build 26.0: disabled flat site (len=0) leaves page untouched");

        std::vector<uint8_t> cv(PAGE, 0);
        memcpy(&cv[p260.cave.pageOff], p260.cave.find, p260.cave.len);
        bool cvOk = fzPatchCave(p260, cv.data(), cv.size(), fzFileOff(p260, p260.cave), 2, 6000000);
        const uint8_t wantOrigC0[8] = {0x41, 0x83, 0xBE, 0xC0, 0x00, 0x00, 0x00, 0x00};
        check(cvOk && memcmp(&cv[caveOff + fzOffApplyOrigInsn], wantOrigC0, 8) == 0 &&
              rd16(&cv[caveOff + fzOffConfig + 0x98]) == 0xc0 && rd16(&cv[caveOff + fzOffConfig + 0xa6]) == 0x6e0,
              "multi-build 26.0 cave: 0xc0 cmpl(%r14) and 0x6e0 decision offset");
    }
    {   // Invalid cave / out-of-range rel32 rejected cleanly without mutating page
        FzBuildProfile smallCave = prof;
        smallCave.caveStart = (prof.caveStart & ~0xfffULL) + 0xf00;
        smallCave.caveSize = 256;
        std::vector<uint8_t> cv(PAGE, 0);
        memcpy(&cv[smallCave.cave.pageOff], smallCave.cave.find, smallCave.cave.len);
        std::vector<uint8_t> cvo = cv;
        check(!fzProfileCaveValid(smallCave) &&
              !fzPatchCave(smallCave, cv.data(), PAGE, fzFileOff(smallCave, smallCave.cave), 2, 6000000) && cv == cvo,
              "cave smaller than fzBlobLen rejected");

        FzBuildProfile farCave = prof;
        farCave.cave.staticAddr += 0x100000000ULL;
        farCave.caveStart += 0x100000000ULL;
        std::vector<uint8_t> ap = pageWith(farCave.apply), apo = ap;
        check(!fzPatchApply(farCave, ap.data(), PAGE, fzFileOff(farCave, farCave.apply)) && ap == apo,
              "rel32 out of +-2GB range rejected without modifying page");

        FzBuildProfile noGapCave = prof;
        noGapCave.cave.staticAddr = noGapCave.caveStart - noGapCave.cave.len;
        noGapCave.cave.pageOff = static_cast<uint16_t>(noGapCave.cave.staticAddr & 0xfffULL);
        check(!fzProfileCaveValid(noGapCave), "cave signature with 0-byte gap before caveStart rejected");

        FzBuildProfile underBaseCave = prof;
        underBaseCave.caveStart = underBaseCave.cacheBase - 0x1000ULL;
        underBaseCave.cave.staticAddr = underBaseCave.caveStart - 0x20ULL;
        underBaseCave.cave.pageOff = static_cast<uint16_t>(underBaseCave.cave.staticAddr & 0xfffULL);
        check(!fzProfileCaveValid(underBaseCave), "caveStart below cacheBase rejected");
    }
    {   // cave_rejects_nonzero_tail
        std::vector<uint8_t> p(PAGE, 0);
        memcpy(&p[prof.cave.pageOff], prof.cave.find, prof.cave.len);
        p[0xfff] = 1;
        std::vector<uint8_t> orig = p;
        check(!fzPatchCave(prof, p.data(), p.size(), fzFileOff(prof, prof.cave), 2, 6000000) && p == orig,
              "cave_rejects_nonzero_tail");
    }
    {   // absent patterns and short/null pages untouched
        std::vector<uint8_t> p(PAGE, 0x90), orig = p;
        int any = (int)fzPatchCalls(prof, p.data(), p.size(), fzFileOff(prof, prof.calls[0])) |
                  (int)fzPatchApply(prof, p.data(), p.size(), fzFileOff(prof, prof.apply)) |
                  (int)fzPatchCave(prof, p.data(), p.size(), fzFileOff(prof, prof.cave), 2, 6000000);
        check(!any && p == orig, "unrelated page untouched");
        std::vector<uint8_t> s = pageWith(prof.apply), so = s;
        check(!fzPatchApply(prof, s.data(), prof.apply.pageOff + 8, fzFileOff(prof, prof.apply)) && s == so,
              "pattern cut at the buffer end ignored");
        check(!fzPatchCalls(prof, nullptr, PAGE, fzFileOff(prof, prof.calls[0])) &&
              !fzPatchApply(prof, nullptr, PAGE, fzFileOff(prof, prof.apply)) &&
              !fzPatchCave(prof, nullptr, PAGE, fzFileOff(prof, prof.cave), 2, 1),
              "null page rejected");
    }

    // Real pages of this machine's shared cache for the running build profile.
    const FzBuildProfile *hp = hostProfile();
    if (FILE *f = hp ? fopen(kCache, "rb") : nullptr) {
        const size_t hCaveOff = static_cast<size_t>(hp->caveStart & 0xfffULL);
        struct { const FzSite *s; int kind; const char *name; } sites[] = {
            {&hp->calls[0], 0, "real page: call 0"}, {&hp->calls[1], 0, "real page: call 1"},
            {&hp->calls[2], 0, "real page: call 2"}, {&hp->apply, 1, "real page: apply"},
            {&hp->cave, 2, "real page: cave"}, {&hp->flat, 3, "real page: flat"}};
        uint64_t seenCallPages[3] {};
        int seenCallCount = 0;
        for (auto &x : sites) {
            if (x.s->staticAddr == 0 || x.s->len == 0) continue;
            if (x.kind == 0) {
                uint64_t pg = fzFileOff(*hp, *x.s);
                bool dup = false;
                for (int k = 0; k < seenCallCount; k++) dup |= seenCallPages[k] == pg;
                if (dup) continue;
                seenCallPages[seenCallCount++] = pg;
            }
            std::vector<uint8_t> p(PAGE);
            fseeko(f, (off_t)fzFileOff(*hp, *x.s), SEEK_SET);
            bool got = fread(p.data(), 1, PAGE, f) == PAGE;
            bool stock = got && memcmp(&p[x.s->pageOff], x.s->find, x.s->len) == 0;
            if (stock && x.kind == 2) for (size_t i = hCaveOff; i < PAGE; i++) stock &= p[i] == 0;
            if (got && !stock) { printf("SKIP %s (page already patched by the loaded kext)\n", x.name); continue; }
            std::vector<uint8_t> orig = p;
            bool ok = got && (x.kind == 0 ? fzPatchCalls(*hp, p.data(), PAGE, fzFileOff(*hp, *x.s))
                            : x.kind == 1 ? fzPatchApply(*hp, p.data(), PAGE, fzFileOff(*hp, *x.s))
                            : x.kind == 3 ? fzPatchFlat(*hp, p.data(), PAGE, fzFileOff(*hp, *x.s))
                                          : fzPatchCave(*hp, p.data(), PAGE, fzFileOff(*hp, *x.s), 2, 6000000));
            size_t d = diffs(p, orig);
            size_t limit = x.kind == 0 ? 12 : x.kind == 1 ? 8 : x.kind == 3 ? 8 : fzBlobLen;
            bool outside = false;
            if (x.kind == 2) for (size_t i = 0; i < hCaveOff; i++) outside |= p[i] != orig[i];
            check(ok && d > 0 && d <= limit && !outside, x.name);
        }
        fclose(f);
    } else {
        printf("SKIP real shared cache pages (no profile for running build, or cache not found)\n");
    }

    printf(failures ? "\n%d FAILED\n" : "\nALL PASS\n", failures);
    return failures ? 1 : 0;
}
