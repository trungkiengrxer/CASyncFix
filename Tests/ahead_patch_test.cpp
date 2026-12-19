// Host test for the present-ahead call-site patches (CASyncFix/ahead_patch.hpp). The present time itself is computed
// by fz_present_target in the freeze blob (Tests/probe_test.c, Tests/blob_check.sh).
//
// Run from the repository root (after CASyncFix/freeze_blob/build_blob.sh):
//   clang++ -std=c++17 Tests/ahead_patch_test.cpp -o /tmp/ah_patch && /tmp/ah_patch

#include "../CASyncFix/ahead_patch.hpp"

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

static int32_t rd32(const uint8_t *p) { int32_t v; memcpy(&v, p, 4); return v; }
static size_t diffs(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) {
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i++) n += a[i] != b[i];
    return n;
}
static std::vector<uint8_t> sitePage(const FzBuildProfile &prof) {
    std::vector<uint8_t> p(PAGE, 0xCC);
    memcpy(&p[prof.ahPresent.pageOff], prof.ahPresent.find, prof.ahPresent.len);
    memcpy(&p[prof.ahNow.pageOff], prof.ahNow.find, prof.ahNow.len);
    return p;
}
static bool callsIntoCave(const FzBuildProfile &prof, uint64_t site, const uint8_t *q) {
    uint64_t target = site + 5 + (int64_t)rd32(q + 1);
    return q[0] == 0xE8 && target >= prof.caveStart && target < prof.caveStart + prof.caveSize;
}
static const FzBuildProfile *hostProfile() {
    char build[32] = {};
    size_t len = sizeof build - 1;
    if (sysctlbyname("kern.osversion", build, &len, nullptr, 0) != 0) return nullptr;
    return fzFindProfile(build);
}

int main() {
    const FzBuildProfile *hp = hostProfile();
    const FzBuildProfile &prof = hp ? *hp : fzProfiles[0];
    const uint64_t off = fzFileOff(prof, prof.ahPresent);

    {   // +374 (xmm0 = S): cvtss2sd + subsd (12 bytes) -> callq fz_present374_thunk + 7-byte nop
        std::vector<uint8_t> p = sitePage(prof), orig = p;
        bool ok = ahPatchPresent(prof, p.data(), p.size(), off);
        const uint8_t *q = &p[prof.ahPresent.pageOff];
        check(ok && q[0] == 0xE8 && (uint64_t)(prof.ahPresent.staticAddr + 5 + (int64_t)rd32(q + 1)) == prof.caveStart + fzOffPresent374,
              "present: calls fz_present374_thunk in the blob");
        check(q[5] == 0x0F && q[6] == 0x1F && q[7] == 0x80 && q[8] == 0 && q[9] == 0 && q[10] == 0 && q[11] == 0,
              "present: 7-byte nop fills the rest");
        check(q[12] == 0xEB && q[13] == 0x05 && diffs(p, orig) <= 12, "present: jmp after the site, rest untouched");
        std::vector<uint8_t> again = p;
        check(!ahPatchPresent(prof, again.data(), again.size(), off) && again == p, "present: idempotent");
        std::vector<uint8_t> w = sitePage(prof), wo = w;
        check(!ahPatchPresent(prof, w.data(), w.size(), off + PAGE) && w == wo, "present: wrong file offset rejected");
    }
    {   // +388: callq SLSCurrentRealTime -> callq fz_present388_thunk
        std::vector<uint8_t> p = sitePage(prof), orig = p;
        bool ok = ahPatchNow(prof, p.data(), p.size(), off);
        const uint8_t *q = &p[prof.ahNow.pageOff];
        check(ok && q[0] == 0xE8 && (uint64_t)(prof.ahNow.staticAddr + 5 + (int64_t)rd32(q + 1)) == prof.caveStart + fzOffPresent388 &&
              diffs(p, orig) <= 4, "now: calls fz_present388_thunk in the blob");
        std::vector<uint8_t> again = p;
        check(!ahPatchNow(prof, again.data(), again.size(), off) && again == p, "now: idempotent");
        std::vector<uint8_t> w = sitePage(prof), wo = w;
        check(!ahPatchNow(prof, w.data(), w.size(), off + PAGE) && w == wo, "now: wrong file offset rejected");
    }
    {   // both sites on one page, either order
        std::vector<uint8_t> a = sitePage(prof), b = sitePage(prof);
        check(ahPatchPresent(prof, a.data(), a.size(), off) && ahPatchNow(prof, a.data(), a.size(), off),
              "same page: present then now");
        check(ahPatchNow(prof, b.data(), b.size(), off) && ahPatchPresent(prof, b.data(), b.size(), off),
              "same page: now then present");
    }
    {   // thunks are inside the copied blob; invalid cave rejected
        check(fzOffPresent374 + 19 <= fzBlobLen && fzOffPresent388 + 17 <= fzBlobLen, "thunks lie inside the blob");
        FzBuildProfile bad = prof;
        bad.caveSize = 128;
        std::vector<uint8_t> p = sitePage(bad), orig = p;
        check(!ahPatchPresent(bad, p.data(), p.size(), off) && !ahPatchNow(bad, p.data(), p.size(), off) && p == orig,
              "invalid cave profile rejected");
    }
    // Validate present-ahead patching across every shipped FzBuildProfile
    for (size_t idx = 0; idx < fzProfileCount; idx++) {
        const FzBuildProfile &bp = fzProfiles[idx];
        const uint64_t boff = fzFileOff(bp, bp.ahPresent);
        std::vector<uint8_t> a = sitePage(bp), b = sitePage(bp);
        bool ok = fzProfileCaveValid(bp) &&
                  ahPatchPresent(bp, a.data(), a.size(), boff) && ahPatchNow(bp, a.data(), a.size(), boff) &&
                  !ahPatchPresent(bp, a.data(), a.size(), boff) && !ahPatchNow(bp, a.data(), a.size(), boff) &&
                  ahPatchNow(bp, b.data(), b.size(), boff) && ahPatchPresent(bp, b.data(), b.size(), boff) &&
                  a == b &&
                  (uint64_t)(bp.ahPresent.staticAddr + 5 + (int64_t)rd32(&a[bp.ahPresent.pageOff + 1])) == bp.caveStart + fzOffPresent374 &&
                  (uint64_t)(bp.ahNow.staticAddr + 5 + (int64_t)rd32(&a[bp.ahNow.pageOff + 1])) == bp.caveStart + fzOffPresent388;
        char msg[128];
        snprintf(msg, sizeof msg, "fzProfiles[%zu] (%s): ahead +374/+388 rel32, both orders & idempotent", idx, bp.build);
        check(ok, msg);
    }

    if (FILE *f = hp ? fopen(kCache, "rb") : nullptr) {
        std::vector<uint8_t> p(PAGE);
        fseeko(f, (off_t)off, SEEK_SET);
        bool rd = fread(p.data(), 1, PAGE, f) == PAGE;
        fclose(f);
        const uint8_t *q = &p[prof.ahPresent.pageOff];
        bool presentDone = (q[0] == 0xF2 && q[2] == 0x58) || callsIntoCave(prof, prof.ahPresent.staticAddr, q);
        bool nowDone = callsIntoCave(prof, prof.ahNow.staticAddr, &p[prof.ahNow.pageOff]);
        if (presentDone || nowDone) printf("     (sites already patched by the installed CASyncFix)\n");
        check(rd && (presentDone || ahPatchPresent(prof, p.data(), p.size(), off)), "real cache: +374 patches (or is patched)");
        check(rd && (nowDone || ahPatchNow(prof, p.data(), p.size(), off)), "real cache: +388 patches (or is patched)");
    } else {
        printf("SKIP real cache check (no matching profile for running build, or cache unreadable)\n");
    }

    printf(failures ? "\n%d FAILED\n" : "\nALL PASS\n", failures);
    return failures ? 1 : 0;
}
