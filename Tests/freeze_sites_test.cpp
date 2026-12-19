// Host test: the active build's FzBuildProfile sites match this machine's shared cache and every pattern is unique
// across all 7 cache files (dyld_shared_cache_x86_64h + .01..06).
//
// Run from the repository root:
//   clang++ -std=c++17 -O2 Tests/freeze_sites_test.cpp -o /tmp/fz_sites && /tmp/fz_sites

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

static const char *kCache = "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h";

static bool readPage(const FzBuildProfile &prof, uint64_t staticAddr, std::vector<uint8_t> &page) {
    FILE *f = fopen(kCache, "rb");
    if (!f) return false;
    page.assign(4096, 0);
    fseeko(f, (off_t)((staticAddr - prof.cacheBase) & ~0xfffULL), SEEK_SET);
    size_t got = fread(page.data(), 1, page.size(), f);
    fclose(f);
    return got == page.size();
}

// Counts occurrences of a pattern in one file, scanning 64 MiB chunks with overlap.
static size_t countInFile(const char *path, const uint8_t *pat, size_t len) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    const size_t chunk = 64u << 20;
    std::vector<uint8_t> buf(chunk + len);
    size_t keep = 0, count = 0;
    for (;;) {
        size_t got = fread(buf.data() + keep, 1, chunk, f);
        size_t n = keep + got;
        if (n < len) break;
        for (const uint8_t *p = buf.data(), *end = buf.data() + n - len + 1; p < end;) {
            const void *hit = memmem(p, (size_t)(end - p) + len - 1, pat, len);
            if (!hit) break;
            count++;
            p = (const uint8_t *)hit + 1;
        }
        if (got == 0) break;
        keep = len - 1;
        memmove(buf.data(), buf.data() + n - keep, keep);
    }
    fclose(f);
    return count;
}

int main() {
    char build[32] = {};
    size_t blen = sizeof build - 1;
    if (sysctlbyname("kern.osversion", build, &blen, nullptr, 0) != 0) {
        printf("FAIL sysctl kern.osversion\n");
        return 1;
    }
    const FzBuildProfile *hp = fzFindProfile(build);
    if (!hp) {
        printf("SKIP no FzBuildProfile for running build %s\n", build);
        return 0;
    }
    const FzBuildProfile &prof = *hp;
    printf("Testing FzBuildProfile for build %s (cave 0x%llx, %u B, rec=%s)\n",
           prof.build, (unsigned long long)prof.caveStart, prof.caveSize,
           prof.recReg == fzRegRbx ? "rbx" : "r14");

    struct NamedSite { const FzSite *site; const char *name; };
    std::vector<NamedSite> sites;
    const char *callNames[3] = {"call A", "call B", "call C"};
    for (uint8_t i = 0; i < prof.callCount && i < 3; i++) sites.push_back({&prof.calls[i], callNames[i]});
    sites.push_back({&prof.apply, "apply"});
    sites.push_back({&prof.cave, "cave"});
    sites.push_back({&prof.ahPresent, "present_update ahead"});
    sites.push_back({&prof.ahNow, "present_update now"});
    if (prof.flat.staticAddr != 0 && prof.flat.len != 0) sites.push_back({&prof.flat, "flat"});

    // sites_match_real_cache
    for (const auto &ns : sites) {
        std::vector<uint8_t> page;
        bool ok = readPage(prof, ns.site->staticAddr, page);
        bool stock = ok && memcmp(page.data() + ns.site->pageOff, ns.site->find, ns.site->len) == 0;
        char what[96];
        snprintf(what, sizeof what, "sites_match_real_cache: %s at page offset 0x%x", ns.name, ns.site->pageOff);
        if (!stock && ok) printf("     (bytes differ: may be already patched by an installed CASyncFix)\n");
        check(stock, what);
        if (ns.site == &prof.cave && ok) {
            bool zeros = true;
            for (size_t k = static_cast<size_t>(prof.caveStart & 0xfffULL); k < 4096; k++) zeros &= page[k] == 0;
            check(zeros, "sites_match_real_cache: cave tail is all zero up to the page end");
        }
    }

    check(fzProfileCaveValid(prof), "profile cave valid and >= fzBlobLen");
    check(prof.caveStart + prof.caveSize == ((prof.cave.staticAddr & ~0xfffULL) + 4096), "cave spans to the page end");
    check(prof.applyResume == prof.apply.staticAddr + (prof.recReg == fzRegRbx ? 7 : 8),
          "applyResume matches replaced cmpl instruction length");
    check(ahPresentLen == 12 && prof.ahPresent.len <= prof.ahNow.staticAddr - prof.ahPresent.staticAddr,
          "ahead site pattern ends before +388 callq");
    check(prof.ahNow.find[0] == 0xE8 &&
          (uint64_t)(prof.ahNow.staticAddr + 5 + (int32_t)(prof.ahNow.find[1] | prof.ahNow.find[2] << 8 |
                                                            prof.ahNow.find[3] << 16 | (uint32_t)prof.ahNow.find[4] << 24)) == prof.addrNow,
          "now site calls addrNow (_SLSCurrentRealTime)");
    if (prof.flat.staticAddr != 0 && prof.flat.len != 0) {
        check(prof.flat.find[0] == 0x48 && prof.flat.find[1] == 0x83 && prof.flat.find[2] == 0x3D &&
              prof.flat.find[7] == 0xFF && prof.flat.find[8] == 0x0F && prof.flat.find[9] == 0x85 &&
              (uint64_t)(prof.flat.staticAddr + 8 + (int32_t)(prof.flat.find[3] | prof.flat.find[4] << 8 |
                                                               prof.flat.find[5] << 16 | (uint32_t)prof.flat.find[6] << 24)) == prof.addrFlatOnce,
              "flat site is 8-byte cmpq reading addrFlatOnce");
        check(prof.flatResume == prof.flat.staticAddr + 8, "flatResume sits immediately after 8-byte cmpq");
    }

    // patterns_unique_in_all_cache_files
    for (const auto &ns : sites) {
        size_t total = 0;
        char path[256];
        total += countInFile(kCache, ns.site->find, ns.site->len);
        for (int k = 1; k <= 6; k++) {
            snprintf(path, sizeof path, "%s.%02d", kCache, k);
            total += countInFile(path, ns.site->find, ns.site->len);
        }
        char what[96];
        snprintf(what, sizeof what, "patterns_unique_in_all_cache_files: %s (%zu hit)", ns.name, total);
        check(total == 1, what);
    }

    printf(failures ? "\n%d FAILED\n" : "\nALL PASS\n", failures);
    return failures ? 1 : 0;
}
