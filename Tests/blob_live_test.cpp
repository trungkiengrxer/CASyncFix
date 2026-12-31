// Live test of the build-independent forced-flatten & window-freeze blob: copies the exact bytes the kext would write
// (fzPatchCave) into this process's private copy of the profile's fallback cave page (e.g. libwebrtc.dylib on 25G72), at the
// blob's real address, and executes fz_force, fz_flat_thunk_{r14,rbx}, and fz_apply_thunk_{r14,rbx} against the real
// externals (__sessionControlRef, FlatteningPolicyData::change_detected, mach_vm_region / allocate).
// Only this process is touched: pages are made copy-on-write first.
//
// Run from the repository root (after ./build.sh or CASyncFix/freeze_blob/build_blob.sh):
//   clang++ -std=c++17 Tests/blob_live_test.cpp -F/System/Library/PrivateFrameworks -framework SkyLight \
//           -framework CoreGraphics -o /tmp/blob_live && /tmp/blob_live

#include "../CASyncFix/freeze_patch.hpp"

#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/sysctl.h>

// Flat-thunk harnesses: set r14 or rbx = rec, rbp = host frame, reach thunk with rsp 16-aligned (call from 8 mod 16
// stands in for the host's jmp), and return 1 when flags at the resume point say "not equal".
extern "C" int fz_test_enter_flat_r14(void *thunk, uintptr_t rec, void *rbp);
extern "C" int fz_test_enter_flat_rbx(void *thunk, uintptr_t rec, void *rbp);

// Apply-thunk harnesses: load known sentinels into caller-saved GPRs, XMM0, and the red zone (-16(%rsp)), enter
// fz_apply_thunk_{r14,rbx} (which resumes via `ret` placed at applyResume), and return:
//   bit 0: 1 if ZF == 0 from re-executed `cmpl $0, <recDirtyOff>(%reg)`
//   bit 1: 1 if all caller-saved GPRs + XMM0 + red-zone qword survived 100% intact.
extern "C" int fz_test_enter_apply_r14(void *thunk, uintptr_t rec);
extern "C" int fz_test_enter_apply_rbx(void *thunk, uintptr_t rec);

__asm__(
    ".text\n"
    ".globl _fz_test_enter_flat_r14\n"
    "_fz_test_enter_flat_r14:\n"
    "    pushq %rbp\n"
    "    pushq %r14\n"
    "    pushq %rbx\n"
    "    movq  %rsp, %rbx\n"
    "    movq  %rsi, %r14\n"
    "    movq  %rdx, %rbp\n"
    "    andq  $-16, %rsp\n"
    "    subq  $8, %rsp\n"
    "    callq *%rdi\n"
    "    setne %al\n"
    "    movzbl %al, %eax\n"
    "    movq  %rbx, %rsp\n"
    "    popq  %rbx\n"
    "    popq  %r14\n"
    "    popq  %rbp\n"
    "    retq\n"

    ".globl _fz_test_enter_flat_rbx\n"
    "_fz_test_enter_flat_rbx:\n"
    "    pushq %rbp\n"
    "    pushq %r15\n"
    "    pushq %rbx\n"
    "    movq  %rsp, %r15\n"
    "    movq  %rsi, %rbx\n"
    "    movq  %rdx, %rbp\n"
    "    andq  $-16, %rsp\n"
    "    subq  $8, %rsp\n"
    "    callq *%rdi\n"
    "    setne %al\n"
    "    movzbl %al, %eax\n"
    "    movq  %r15, %rsp\n"
    "    popq  %rbx\n"
    "    popq  %r15\n"
    "    popq  %rbp\n"
    "    retq\n"

    ".globl _fz_test_enter_apply_r14\n"
    "_fz_test_enter_apply_r14:\n"
    "    pushq %rbp\n"
    "    pushq %r14\n"
    "    pushq %r15\n"
    "    pushq %rbx\n"
    "    movq  %rsp, %r15\n"
    "    movq  %rsi, %r14\n"
    "    andq  $-16, %rsp\n"
    "    subq  $8, %rsp\n"
    "    movq  $0x55aa55aa12345678, %rax\n"
    "    movq  %rax, -24(%rsp)\n"           /* red-zone sentinel below callq return slot (-16(%rsp) inside thunk) */
    "    movq  $0x1111222233334444, %rax\n"
    "    movq  %rax, %xmm0\n"
    "    movq  $0x2222, %rcx\n"
    "    movq  $0x3333, %rdx\n"
    "    movq  $0x4444, %rsi\n"
    "    movq  $0x8888, %r8\n"
    "    movq  $0x9999, %r9\n"
    "    movq  $0xaaaa, %r10\n"
    "    movq  $0xbbbb, %r11\n"
    "    movq  %rdi, %rbx\n"
    "    movq  $0x7777, %rdi\n"
    "    callq *%rbx\n"
    "    setne %bl\n"                       /* capture ZF immediately without disturbing GPRs */
    "    movzbl %bl, %ebx\n"
    "    movq  %xmm0, %r14\n"
    "    movq  $0x1111222233334444, %rbp\n"
    "    cmpq  %rbp, %rax\n"
    "    jne   1f\n"
    "    cmpq  %rbp, %r14\n"
    "    jne   1f\n"
    "    cmpq  $0x2222, %rcx\n"
    "    jne   1f\n"
    "    cmpq  $0x3333, %rdx\n"
    "    jne   1f\n"
    "    cmpq  $0x4444, %rsi\n"
    "    jne   1f\n"
    "    cmpq  $0x7777, %rdi\n"
    "    jne   1f\n"
    "    cmpq  $0x8888, %r8\n"
    "    jne   1f\n"
    "    cmpq  $0x9999, %r9\n"
    "    jne   1f\n"
    "    cmpq  $0xaaaa, %r10\n"
    "    jne   1f\n"
    "    cmpq  $0xbbbb, %r11\n"
    "    jne   1f\n"
    "    movq  $0x55aa55aa12345678, %rax\n"
    "    cmpq  %rax, -24(%rsp)\n"
    "    jne   1f\n"
    "    orl   $2, %ebx\n"
    "1:\n"
    "    movl  %ebx, %eax\n"
    "    movq  %r15, %rsp\n"
    "    popq  %rbx\n"
    "    popq  %r15\n"
    "    popq  %r14\n"
    "    popq  %rbp\n"
    "    retq\n"

    ".globl _fz_test_enter_apply_rbx\n"
    "_fz_test_enter_apply_rbx:\n"
    "    pushq %rbp\n"
    "    pushq %r14\n"
    "    pushq %r15\n"
    "    pushq %rbx\n"
    "    movq  %rsp, %r15\n"
    "    movq  %rsi, %rbx\n"
    "    movq  %rdi, %r14\n"
    "    andq  $-16, %rsp\n"
    "    subq  $8, %rsp\n"
    "    movq  $0x55aa55aa12345678, %rax\n"
    "    movq  %rax, -24(%rsp)\n"
    "    movq  $0x1111222233334444, %rax\n"
    "    movq  %rax, %xmm0\n"
    "    movq  $0x2222, %rcx\n"
    "    movq  $0x3333, %rdx\n"
    "    movq  $0x4444, %rsi\n"
    "    movq  $0x8888, %r8\n"
    "    movq  $0x9999, %r9\n"
    "    movq  $0xaaaa, %r10\n"
    "    movq  $0xbbbb, %r11\n"
    "    movq  $0x7777, %rdi\n"
    "    callq *%r14\n"
    "    setne %r14b\n"
    "    movzbl %r14b, %r14d\n"
    "    movq  %xmm0, %rbp\n"
    "    movq  $0x1111222233334444, %rbx\n"
    "    cmpq  %rbx, %rax\n"
    "    jne   2f\n"
    "    cmpq  %rbx, %rbp\n"
    "    jne   2f\n"
    "    cmpq  $0x2222, %rcx\n"
    "    jne   2f\n"
    "    cmpq  $0x3333, %rdx\n"
    "    jne   2f\n"
    "    cmpq  $0x4444, %rsi\n"
    "    jne   2f\n"
    "    cmpq  $0x7777, %rdi\n"
    "    jne   2f\n"
    "    cmpq  $0x8888, %r8\n"
    "    jne   2f\n"
    "    cmpq  $0x9999, %r9\n"
    "    jne   2f\n"
    "    cmpq  $0xaaaa, %r10\n"
    "    jne   2f\n"
    "    cmpq  $0xbbbb, %r11\n"
    "    jne   2f\n"
    "    movq  $0x55aa55aa12345678, %rax\n"
    "    cmpq  %rax, -24(%rsp)\n"
    "    jne   2f\n"
    "    orl   $2, %r14d\n"
    "2:\n"
    "    movl  %r14d, %eax\n"
    "    movq  %r15, %rsp\n"
    "    popq  %rbx\n"
    "    popq  %r15\n"
    "    popq  %r14\n"
    "    popq  %rbp\n"
    "    retq\n");

static int failures = 0;
static void check(bool ok, const char *what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += ok ? 0 : 1;
}

static uint64_t recBuf[0x100], winBuf[0x120], scBuf[8], aBuf[0x20], exposeBuf[0x20], pkgBuf[0x80];
#define REC ((uintptr_t)recBuf)
#define WIN ((uintptr_t)winBuf)
template <typename T> static T &at(void *p, size_t off) { return *(T *)((uintptr_t)p + off); }

static const FzBuildProfile *prof = nullptr;
static void (*force)(uintptr_t, uintptr_t);
static double now = 7000.0;
static void moveTo(double x, double y) { at<double>(winBuf, fzWindowMoveOff) = x; at<double>(winBuf, fzWindowMoveOff + 8) = y; }
static void reset() {
    memset(recBuf, 0, sizeof recBuf); memset(winBuf, 0, sizeof winBuf);
    memset(exposeBuf, 0, sizeof exposeBuf); memset(pkgBuf, 0, sizeof pkgBuf);
    at<uint32_t>(recBuf, 0) = 0x23;
    moveTo(361, 312);
    now += 100;
}
// change_detected compares the current snapshot with the previous one; +0xbc / +0x2c of policy data (rec+recPolicyOff).
static void setChanged(bool changed) {
    at<uint32_t>(recBuf, prof->recPolicyOff + 0xbc) = changed ? 7 : 0;
    at<uint32_t>(recBuf, prof->recPolicyOff + 0x2c) = 0;
}
static uint8_t update(uint8_t d, uint32_t reason) {
    at<uint8_t>(recBuf, prof->recDecisionOff) = d;
    at<uint32_t>(recBuf, prof->recReasonOff) = reason;
    at<double>(recBuf, prof->recNowOff) = now;
    force(REC, WIN);
    now += 1.0 / 60;
    uint8_t out = at<uint8_t>(recBuf, prof->recDecisionOff);
    uint32_t seedCur = at<uint32_t>(recBuf, prof->recPolicyOff + 0xbc);
    uint32_t seedPrev = at<uint32_t>(recBuf, prof->recPolicyOff + 0x2c);
    memcpy((void *)(REC + prof->recPrevDOff), (void *)(REC + prof->recDecisionOff), 0x90);
    at<uint32_t>(recBuf, prof->recPolicyOff + 0xbc) = seedCur;
    at<uint32_t>(recBuf, prof->recPolicyOff + 0x2c) = seedPrev;
    return out;
}

int main() {
    char build[32] = {};
    size_t blen = sizeof build - 1;
    if (sysctlbyname("kern.osversion", build, &blen, nullptr, 0) != 0) {
        printf("FAIL sysctl kern.osversion\n");
        return 1;
    }
    prof = fzFindProfile(build);
    if (!prof) {
        printf("SKIP no FzBuildProfile for running build %s\n", build);
        return 0;
    }

    dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
    intptr_t slide = 0;
    bool found = false;
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "/SkyLight.framework/")) { slide = _dyld_get_image_vmaddr_slide(i); found = true; }
    if (!found) { printf("SKIP SkyLight not loaded\n"); return 0; }

    // The cave page exactly as the kext would leave it: pristine cave (zeros), then fzPatchCave.
    const size_t caveOff = static_cast<size_t>(prof->caveStart & 0xfffULL);
    uint8_t *page = (uint8_t *)((prof->caveStart & ~0xfffULL) + slide);
    uint8_t buf[4096];
    memcpy(buf, page, sizeof buf);
    memset(buf + caveOff, 0, sizeof buf - caveOff);
    bool patched = fzPatchCave(*prof, buf, sizeof buf, fzFileOff(*prof, prof->cave), 0, 6000000, 0, 15);    // no refresh during animations: exact decisions to compare
    check(patched, "the fallback cave page of this machine accepts the build-independent blob");
    if (!patched) return 1;
    kern_return_t kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)page, 4096, false,
                                       VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    check(kr == KERN_SUCCESS, "private writable copy of the cave page");
    if (kr != KERN_SUCCESS) return 1;
    memcpy(page + caveOff, buf + caveOff, sizeof buf - caveOff);
    kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)page, 4096, false, VM_PROT_READ | VM_PROT_EXECUTE);
    check(kr == KERN_SUCCESS && memcmp(page + caveOff, fzBlob, 16) == 0, "blob bytes at their real cave address, executable again");
    if (kr != KERN_SUCCESS) return 1;
    force = (void (*)(uintptr_t, uintptr_t))(page + caveOff + fzOffForce);

    // Point SkyLight's __sessionControlRef (null outside WindowServer) at a fake session for the duration of the test.
    uintptr_t *sessionRef = (uintptr_t *)(prof->addrSessionRef + slide);
    uintptr_t savedSession = *sessionRef;
    at<void *>(scBuf, 0x20) = aBuf;
    at<void *>(aBuf, 0x90) = exposeBuf;
    at<void *>(aBuf, 0xd8) = pkgBuf;
    *sessionRef = (uintptr_t)scBuf;

    const uint32_t WSA = FP_REASON_WSA_BACKDROP, EXPOSE = FP_REASON_EXPOSE, CHANGE = FP_REASON_CHANGE;

    reset();
    check(update(1, WSA) == 1 && update(2, CHANGE) == 2, "idle desktop: decisions untouched (real change_detected, real origin lookup)");

    reset();
    at<uintptr_t>(exposeBuf, 0xe0) = 1;
    check(update(1, WSA) == 3 && update(1, WSA) == 3, "Mission Control flag: quiet glass window flattened and reused");
    setChanged(true);
    check(update(1, WSA) == 3 && update(1, WSA) == 3, "real change_detected reports a change: held back");
    setChanged(false);
    check(update(1, WSA) == 3 && update(1, WSA) == 3, "content quiet again: still drawn from the old image");
    check(update(4, EXPOSE) == 3, "reflatten decision held back");
    at<uintptr_t>(exposeBuf, 0xe0) = 0;
    check(update(3, EXPOSE) == 4 && update(3, EXPOSE) == 3, "after the animation: stale image refreshed once");
    at<int32_t>(winBuf, fzWindowLevelOff) = 24;
    at<uintptr_t>(exposeBuf, 0xe0) = 1;
    check(update(1, WSA) == 1, "non-zero window level untouched");

    reset();
    at<uintptr_t>(winBuf, fzWindowMeshOff) = 0x1234;
    check(update(1, WSA) == 3, "mesh warp (Genie): forced");

    reset();
    at<uintptr_t>(pkgBuf, prof->pkgSwipeOff) = 1;
    check(update(1, WSA) == 3, "space swipe: forced");

    reset();
    at<uint32_t>(pkgBuf, prof->pkgDraggedOff) = 0x23;
    check(update(1, WSA) == 3 && update(1, WSA) == 3, "dragged window: forced");
    at<uint32_t>(pkgBuf, prof->pkgDraggedOff) = 0x42;
    check(update(1, WSA) == 1, "another window dragged: untouched");

    reset();    // Show Desktop: transform translation changes, real table allocation
    at<uint32_t>(pkgBuf, prof->pkgDraggedOff) = 0;
    check(update(1, WSA) == 1, "moving window, first update: baseline");
    int forced = 0;
    for (int i = 1; i <= 20; i++) { moveTo(361 - 40 * i, 312 + 30 * i); forced += update(1, WSA) == 3; }
    check(forced == 20, "moving window: forced in every update in which its transform moved it");
    now += 0.3;
    check(update(1, WSA) == 1, "moving window at rest: decision back");
    mach_vm_address_t addr = 0x500100000000ULL;
    mach_vm_size_t size = 0;
    vm_region_extended_info_data_t info;
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    kr = mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &count, &object);
    check(kr == KERN_SUCCESS && addr == 0x500100000000ULL && info.user_tag == 242 && *(uint32_t *)addr == FM_MAGIC,
          "the blob allocated its motion table at 0x500100000000 with its own tag");

    reset();    // live resize
    int r3 = 0, r4 = 0;
    for (int i = 0; i < 120; i++) {
        at<uint32_t>(recBuf, prof->recDirtyOff) = 0x8;
        uint8_t d = update(2, CHANGE);
        r3 += d == 3; r4 += d == 4;
    }
    check(r3 + r4 == 0, "live resize the GPU keeps up with: every update as SkyLight wants it");
    r3 = r4 = 0;
    for (int i = 0; i < 120; i++) {
        at<uint32_t>(recBuf, prof->recDirtyOff) = 0x8;
        uint8_t d = update(2, CHANGE);
        r3 += d == 3; r4 += d == 4;
        if (d != 3) now += 1.0 / 60;    // rendering the window takes two frames
    }
    check(r3 > 50 && r4 >= 10, "live resize the GPU is too slow for: from the image, refreshed now and then");

    force(0, WIN); force(REC, 0);
    check(true, "null record or window: no crash");

    // Test BOTH flat thunks (r14 and rbx) entered the way SkyLight enters them (rbp + winSpillOff, rsp 16-aligned).
    if (prof->flatResume != 0) {
        uint8_t *resume = (uint8_t *)(prof->flatResume + slide);
        kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)resume & ~0xfffULL, 4096, false,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr == KERN_SUCCESS) {
            resume[0] = 0xC3;
            kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)resume & ~0xfffULL, 4096, false, VM_PROT_READ | VM_PROT_EXECUTE);
        }
        check(kr == KERN_SUCCESS, "private copy of the page holding flatResume");
        if (kr == KERN_SUCCESS) {
            static uint64_t frame[0x200];
            void *rbp = &frame[0x100];
            at<uintptr_t>(rbp, (size_t)(intptr_t)prof->winSpillOff) = WIN;
            bool onceIsMinus1 = *(int64_t *)(prof->addrFlatOnce + slide) == -1;

            reset();
            at<uintptr_t>(winBuf, fzWindowMeshOff) = 0x1234;
            at<uint8_t>(recBuf, prof->recDecisionOff) = 1;
            at<uint32_t>(recBuf, prof->recReasonOff) = WSA;
            at<double>(recBuf, prof->recNowOff) = now;
            int ne14 = fz_test_enter_flat_r14(page + caveOff + fzOffFlatThunkR14, REC, rbp);
            check(at<uint8_t>(recBuf, prof->recDecisionOff) == 3, "flat_thunk_r14: fz_force ran with r14 and [rbp+winSpillOff]");
            check((ne14 != 0) == !onceIsMinus1, "flat_thunk_r14: re-executed cmpq flags reach resume point");

            reset();
            at<uintptr_t>(winBuf, fzWindowMeshOff) = 0x1234;
            at<uint8_t>(recBuf, prof->recDecisionOff) = 1;
            at<uint32_t>(recBuf, prof->recReasonOff) = WSA;
            at<double>(recBuf, prof->recNowOff) = now;
            int neBx = fz_test_enter_flat_rbx(page + caveOff + fzOffFlatThunkRbx, REC, rbp);
            check(at<uint8_t>(recBuf, prof->recDecisionOff) == 3, "flat_thunk_rbx: fz_force ran with rbx and [rbp+winSpillOff]");
            check((neBx != 0) == !onceIsMinus1, "flat_thunk_rbx: re-executed cmpq flags reach resume point");
        }
    }

    // Test BOTH apply thunks (r14 and rbx) live: verify zero GPR/XMM/red-zone clobber and exact cmpl flags!
    {
        uint8_t *applyRes = (uint8_t *)(prof->applyResume + slide);
        kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)applyRes & ~0xfffULL, 4096, false,
                             VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
        if (kr == KERN_SUCCESS) {
            applyRes[0] = 0xC3;
            kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)applyRes & ~0xfffULL, 4096, false, VM_PROT_READ | VM_PROT_EXECUTE);
        }
        check(kr == KERN_SUCCESS, "private copy of the page holding applyResume");
        if (kr == KERN_SUCCESS) {
            reset();
            at<uint32_t>(recBuf, prof->recDirtyOff) = 0;
            int r0 = fz_test_enter_apply_r14(page + caveOff + fzOffApplyThunkR14, REC);
            at<uint32_t>(recBuf, prof->recDirtyOff) = 0x10000;
            int r1 = fz_test_enter_apply_r14(page + caveOff + fzOffApplyThunkR14, REC);
            check(r0 == 2 && r1 == 3, "apply_thunk_r14: GPRs/XMM0/red-zone preserved & cmpl flags exact (0 -> ZF=1, nz -> ZF=0)");

            // Rewrite cave's apply_orig_insn to %rbx form (83 BB <disp32> 00 90) and test apply_thunk_rbx live too!
            kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)page, 4096, false, VM_PROT_READ | VM_PROT_WRITE);
            if (kr == KERN_SUCCESS) {
                uint8_t *orig = page + caveOff + fzOffApplyOrigInsn;
                orig[0] = 0x83; orig[1] = 0xBB;
                fzPut32(orig + 2, prof->recDirtyOff);
                orig[6] = 0x00; orig[7] = 0x90;
                kr = mach_vm_protect(mach_task_self(), (mach_vm_address_t)page, 4096, false, VM_PROT_READ | VM_PROT_EXECUTE);
            }
            if (kr == KERN_SUCCESS) {
                at<uint32_t>(recBuf, prof->recDirtyOff) = 0;
                int b0 = fz_test_enter_apply_rbx(page + caveOff + fzOffApplyThunkRbx, REC);
                at<uint32_t>(recBuf, prof->recDirtyOff) = 0x10000;
                int b1 = fz_test_enter_apply_rbx(page + caveOff + fzOffApplyThunkRbx, REC);
                check(b0 == 2 && b1 == 3, "apply_thunk_rbx: GPRs/XMM0/red-zone preserved & cmpl(%rbx)+nop flags exact");
            }
        }
    }

    *sessionRef = savedSession;
    printf(failures ? "\n%d FAILED\n" : "\nALL PASS\n", failures);
    return failures ? 1 : 0;
}
