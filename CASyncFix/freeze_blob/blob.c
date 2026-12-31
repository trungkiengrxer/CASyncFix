/*
 * blob.c: build-independent window-freeze, forced-flatten, and present-ahead code injected into WindowServer
 * (copied by the kext into a verified zero-tail cave inside main dyld_shared_cache_x86_64h __TEXT; see ../freeze_sites.hpp).
 *
 * Built position independent with fz_anchor (thunk.s) at byte 0. The whole shared cache slides as one, so any runtime
 * target address X is reached as fz_anchor + (X - caveStart), where all 15 build-specific deltas and 12 struct offsets
 * live inside FzConfig (rewritten by the kext in fzPatchCave and read via volatile so the compiler never folds them).
 * Nothing here may need a relocation or a writable global: state lives in private regions allocated at fixed addresses
 * with a private VM tag.
 *
 * Host test mode (-DFZ_HOST_TEST) uses the real libsystem symbols instead, to unit-test fz_table(), fz_force(), and
 * fz_present_target().
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stddef.h>
#include <stdint.h>

#include "../freeze_policy.h"
#include "../flat_policy.h"
#include "../flat_live.h"

/* The window freeze (casyncfreeze, off since 0.7.0) is left out, its hooks only pass the call on. The room in the
   cave (3616 bytes in the smallest) goes to flat_live.h. -DFZ_FREEZE=1 builds it in. */
#ifndef FZ_FREEZE
#ifdef FZ_HOST_TEST
#define FZ_FREEZE 1
#else
#define FZ_FREEZE 0
#endif
#endif

#define FZ_CONFIG_MAGIC 0x46434647u      /* "FCFG" */
#define FZ_TAG 242
#ifndef FZ_TABLE_ADDR
#define FZ_TABLE_ADDR 0x500000000000ULL
#endif

typedef struct {
    /* 0x00 */ uint32_t magic;
    /* 0x04 */ uint32_t mode;            /* 1 measure only, 2 freeze (0: freeze sites not patched) */
    /* 0x08 */ uint64_t budgetNs;
    /* 0x10 */ uint32_t animHz;          /* forced flatten: content refresh rate while animated, 0 = frozen */
    /* 0x14 */ uint32_t resizeHz;        /* forced flatten: content refresh rate during live resize, 0 = stock */
    /* 0x18 */ int32_t  winSpillOff;     /* CGXWindow* stack spill relative to %rbp (read by thunk.s at +0x18) */
    /* 0x1c */ uint32_t _pad0;

    /* 15 runtime symbol deltas relative to fz_anchor (addr - caveStart), filled by the kext */
    /* 0x20 */ int64_t  offVmRegion;
    /* 0x28 */ int64_t  offVmAllocate;
    /* 0x30 */ int64_t  offTime;
    /* 0x38 */ int64_t  offTaskSelf;
    /* 0x40 */ int64_t  offAlwaysMode;
    /* 0x48 */ int64_t  offOrigPrepare;
    /* 0x50 */ int64_t  offNow;
    /* 0x58 */ int64_t  offNextVbl;
    /* 0x60 */ int64_t  offOsLogImpl;    /* _os_log_impl in libsystem_trace.dylib */
    /* 0x68 */ int64_t  offDso;          /* SkyLight __TEXT base (__dso_handle) */
    /* 0x70 */ int64_t  offDefaultLog;   /* SkyLight default_log */
    /* 0x78 */ int64_t  offProbeFmt;     /* SkyLight probe format string */
    /* 0x80 */ int64_t  offSessionRef;   /* __sessionControlRef */
    /* 0x88 */ int64_t  offChangeDetected; /* FlatteningPolicyData::change_detected */
    /* 0x90 */ int64_t  offFlatOnce;     /* UseCAWindowLayerFlattening()::once (read by thunk.s at +0x90) */

    /* 12 build-specific struct offsets (uint16_t), filled by the kext */
    /* 0x98 */ uint16_t recDirtyOff;
    /* 0x9a */ uint16_t recModeOff;
    /* 0x9c */ uint16_t recFlags0Off;
    /* 0x9e */ uint16_t recFlags1Off;
    /* 0xa0 */ uint16_t recPolicyOff;
    /* 0xa2 */ uint16_t recPrevDOff;
    /* 0xa4 */ uint16_t recPrevROff;
    /* 0xa6 */ uint16_t recDecisionOff;
    /* 0xa8 */ uint16_t recReasonOff;
    /* 0xaa */ uint16_t recNowOff;
    /* 0xac */ uint16_t pkgDraggedOff;
    /* 0xae */ uint16_t pkgSwipeOff;
} FzConfig;

_Static_assert(sizeof(FzConfig) == 0xb0, "FzConfig size mismatch");
_Static_assert(offsetof(FzConfig, winSpillOff) == 0x18, "thunk.s expects winSpillOff at +0x18");
_Static_assert(offsetof(FzConfig, offVmRegion) == 0x20, "offVmRegion offset mismatch");
_Static_assert(offsetof(FzConfig, offFlatOnce) == 0x90, "thunk.s expects offFlatOnce at +0x90");
_Static_assert(offsetof(FzConfig, recDirtyOff) == 0x98, "recDirtyOff offset mismatch");
_Static_assert(offsetof(FzConfig, pkgSwipeOff) == 0xae, "pkgSwipeOff offset mismatch");

#ifndef FZ_RESIZE_HZ
#define FZ_RESIZE_HZ FP_RESIZE_HZ_DEFAULT
#endif

/* Overwritten by the kext when it copies the blob. Lives in __TEXT,__text so it is part of the copied bytes. */
#ifdef FZ_HOST_TEST
FzConfig fz_config = {
#else
__attribute__((section("__TEXT,__text"), visibility("hidden"), used, aligned(8)))
const FzConfig fz_config = {
#endif
    FZ_CONFIG_MAGIC, 2, 6000000, FP_REFRESH_HZ_DEFAULT, FZ_RESIZE_HZ,
    -0x318, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0xc8, 0x160, 0x250, 0x251, 0x660, 0x670, 0x674, 0x700, 0x704, 0x710, 0x10c, 0x3e0
};

/* Read through volatile: the kext rewrites fz_config, so the compiler must not fold any field into immediates. */
#define FZ_CFG ((const volatile FzConfig *)&fz_config)

typedef kern_return_t (*fz_region_fn)(vm_map_read_t, mach_vm_address_t *, mach_vm_size_t *, vm_region_flavor_t,
                                      vm_region_info_t, mach_msg_type_number_t *, mach_port_t *);
typedef kern_return_t (*fz_alloc_fn)(vm_map_t, mach_vm_address_t *, mach_vm_size_t, int);
typedef uint64_t (*fz_time_fn)(void);
typedef _Bool (*fz_prepare_fn)(void *, void *, _Bool);

typedef double (*fz_now_fn)(void);
typedef double (*fz_nextvbl_fn)(int);
typedef void (*fz_log_fn)(const void *, const void *, int, const char *, const uint8_t *, unsigned);

#ifndef FZ_PROBE
#define FZ_PROBE 0
#endif

#ifdef FZ_HOST_TEST
#include <mach/mach_time.h>
#define FZ_VM_REGION mach_vm_region
#define FZ_VM_ALLOCATE mach_vm_allocate
#define FZ_TIME mach_absolute_time
#define FZ_TASK mach_task_self()
double fz_test_now(void);
double fz_test_nextvbl(int display);
void fz_test_log(const void *dso, const void *log, int type, const char *fmt, const uint8_t *buf, unsigned size);
#define FZ_NOW fz_test_now
#define FZ_NEXTVBL fz_test_nextvbl
#define FZ_LOG fz_test_log
#define FZ_DSO ((const void *)0)
extern const void *fz_test_default_log;
#define FZ_DEFAULT_LOG fz_test_default_log
static const char fz_probe_format_host[] = "probe";
#define FZ_PROBE_FORMAT fz_probe_format_host
#else
/* thunk.s, offset 0 of the blob. Hidden: reached by a direct rip-relative lea, never through a GOT in __DATA. */
extern char fz_anchor[] __attribute__((visibility("hidden")));
static inline void *fz_rt(int64_t delta) {
    return (void *)((uintptr_t)fz_anchor + (uint64_t)delta);
}
#define FZ_VM_REGION       ((fz_region_fn)fz_rt(FZ_CFG->offVmRegion))
#define FZ_VM_ALLOCATE     ((fz_alloc_fn)fz_rt(FZ_CFG->offVmAllocate))
#define FZ_TIME            ((fz_time_fn)fz_rt(FZ_CFG->offTime))
#define FZ_TASK            (*(mach_port_t *)fz_rt(FZ_CFG->offTaskSelf))
#define FZ_ALWAYS          (*(uintptr_t *)fz_rt(FZ_CFG->offAlwaysMode))
#define FZ_ORIG_PREPARE    ((fz_prepare_fn)fz_rt(FZ_CFG->offOrigPrepare))
#define FZ_NOW             ((fz_now_fn)fz_rt(FZ_CFG->offNow))
#define FZ_NEXTVBL         ((fz_nextvbl_fn)fz_rt(FZ_CFG->offNextVbl))
#define FZ_LOG             ((fz_log_fn)fz_rt(FZ_CFG->offOsLogImpl))
#define FZ_DSO             ((const void *)fz_rt(FZ_CFG->offDso))
#define FZ_DEFAULT_LOG     (*(const void **)fz_rt(FZ_CFG->offDefaultLog))
#define FZ_PROBE_FORMAT    ((const char *)fz_rt(FZ_CFG->offProbeFmt))

#if FZ_FREEZE   /* without the freeze the compiler asks for neither; if it ever does, build_blob.sh stops at "undefined symbols" */
/* The compiler may emit calls to these for struct/array operations; keep them inside the blob. */
#undef memset
#undef memcpy
__attribute__((used)) void *memset(void *d, int c, unsigned long n) {
    void *r = d;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
__attribute__((used)) void *memcpy(void *d, const void *s, unsigned long n) {
    void *r = d;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
#endif
#endif

/* Our private zero-filled region at `want` (it starts exactly there and carries FZ_TAG), else 0. Allocates it once
   and then sets *fresh. */
static void *fz_region_at(mach_vm_address_t want, mach_vm_size_t bytes, int *fresh) {
    mach_vm_address_t addr = want;
    mach_vm_size_t size = 0;
    vm_region_extended_info_data_t info;
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t kr = FZ_VM_REGION(FZ_TASK, &addr, &size, VM_REGION_EXTENDED_INFO, (vm_region_info_t)&info, &count,
                                    &object);
    *fresh = 0;
    if (kr == KERN_SUCCESS && addr <= want) {
        if (addr == want && info.user_tag == FZ_TAG) return (void *)want;
        return 0;   /* something else maps this address: never touch it */
    }
    mach_vm_address_t a = want;
    mach_vm_size_t need = (bytes + 0xfff) & ~(mach_vm_size_t)0xfff;
    if (FZ_VM_ALLOCATE(FZ_TASK, &a, need, VM_FLAGS_FIXED | VM_MAKE_TAG(FZ_TAG)) != KERN_SUCCESS || a != want) return 0;
    *fresh = 1;
    return (void *)want;
}

#if FZ_FREEZE
/* The freeze table at addr, initialised on first use. */
static FzTable *fz_table_at(mach_vm_address_t want) {
    int fresh;
    FzTable *t = (FzTable *)fz_region_at(want, sizeof(FzTable), &fresh);
    if (t && fresh) fzInit(t, FZ_CFG->mode, FZ_CFG->budgetNs);
    return t;
}

/* ponytail: one mach_vm_region trap per call (~1 us, about 2 per window per frame) because the blob has no writable
   global to cache the pointer in; cache it in the table page header if it ever shows up in a profile. */
__attribute__((used)) FzTable *fz_table(void) {
    if (FZ_CFG->magic != FZ_CONFIG_MAGIC) return 0;
    return fz_table_at(FZ_TABLE_ADDR);
}
#endif

#ifndef FZ_HOST_TEST
/* Replaces `callq ca_prepare_begin_window_update` at call sites in prepare_coreanimation (same signature). */
__attribute__((used)) _Bool fz_prepare_wrapper(void *window, void *state, _Bool flag) {
#if !FZ_FREEZE
    return FZ_ORIG_PREPARE(window, state, flag);
#else
    FzTable *t = fz_table();
    if (!t) return FZ_ORIG_PREPARE(window, state, flag);
    uint64_t t0 = FZ_TIME();
    _Bool r = FZ_ORIG_PREPARE(window, state, flag);
    uintptr_t rec = *(uintptr_t *)((char *)window + 0x18);
    if (rec) fzRecord(t, rec, FZ_TIME() - t0);
    return r;
#endif
}
#endif

#if !defined(FZ_HOST_TEST) || defined(FZ_TEST_PRESENT)
/* Present time for CDDisplay::present_update (see ../ahead_patch.hpp). S is the vblank the update was scheduled for and
   every window's CoreAnimation time; presenting at S + 2 refreshes - 0.5 ms gives a fixed glass - S of 2 refreshes.
   The probe build logs one record per present: spid = mach_absolute_time, origin = (site, now), size = (S, target). */
static void fz_put8(uint8_t *p, const void *v) {
    for (int i = 0; i < 8; i++) p[i] = ((const uint8_t *)v)[i];
}

__attribute__((used)) double fz_present_target(int site, double S) {
    double target = S + (2.0 / 60.0 - 0.0005);
    const void *log = FZ_PROBE ? FZ_DEFAULT_LOG : 0;
    if (log) {   /* default_log is set up by SkyLight; never hand os_log a null log */
        uint64_t mt = FZ_TIME();
        double vals[4] = {(double)site, FZ_NOW(), S, target};
        uint8_t buf[2 + 5 * 10];
        buf[0] = 0x00;          /* flags */
        buf[1] = 5;             /* argument count */
        buf[2] = 0x00; buf[3] = 8;
        fz_put8(buf + 4, &mt);
        for (int i = 0; i < 4; i++) {   /* argument i + 1 at 2 + 10 * (i + 1) */
            buf[12 + 10 * i] = 0x00;
            buf[13 + 10 * i] = 8;
            fz_put8(buf + 14 + 10 * i, &vals[i]);
        }
        FZ_LOG(FZ_DSO, log, 0, FZ_PROBE_FORMAT, buf, sizeof buf);
    }
    return target;
}

/* +388 branch: S of this display (r14 = CDDisplay, vtable slot 0x30 = display_number). */
__attribute__((used)) double fz_present388(void *display) {
    int (*displayNumber)(void *) = (int (*)(void *))(*(void ***)display)[0x30 / 8];
    return fz_present_target(388, FZ_NEXTVBL(displayNumber(display)));
}
#endif

#ifndef FZ_HOST_TEST
/* Called by fz_apply_thunk_{r14,rbx} with rec at the apply site in ca_window_prep_ingestion_phase, before SkyLight
   reads the dirty word [rec+recDirtyOff] and applies the flatten properties. */
__attribute__((used)) void fz_apply_rec(uintptr_t rec) {
#if !FZ_FREEZE
    (void)rec;
#else
    FzTable *t = fz_table();
    if (!t || !rec) return;
    uintptr_t *mode = (uintptr_t *)(rec + FZ_CFG->recModeOff);
    uint8_t *flags0 = (uint8_t *)(rec + FZ_CFG->recFlags0Off);   /* bit 7: shouldFlatten */
    uint8_t *flags1 = (uint8_t *)(rec + FZ_CFG->recFlags1Off);   /* bit 0: shouldReflatten */
    FzAction a;
    if (!fzApply(t, rec, *mode, (*flags0 >> 7) & 1, *flags1 & 1, FZ_ALWAYS, &a)) return;
    *mode = a.mode;
    *flags0 = (uint8_t)((*flags0 & 0x7f) | (a.flatten << 7));
    *flags1 = (uint8_t)((*flags1 & 0xfe) | a.reflatten);
    *(uint32_t *)(rec + FZ_CFG->recDirtyOff) |= a.dirty;
#endif
}
#endif

#if !defined(FZ_HOST_TEST) || defined(FZ_TEST_FORCE)
#ifndef FM_TABLE_ADDR
#define FM_TABLE_ADDR 0x500100000000ULL     /* far from FZ_TABLE_ADDR: same-tag neighbours could be coalesced */
#endif

/* The two SkyLight externals of the forced-flatten code; Tests/force_test.c replaces them with test doubles. */
#ifdef FZ_TEST_FORCE
extern uintptr_t fz_test_session;
_Bool fz_test_change_detected(void *policy, uint32_t *why);
#define FZ_SESSION_REF fz_test_session
#define FZ_CHANGE_DETECTED fz_test_change_detected
#else
#define FZ_SESSION_REF     (*(uintptr_t *)fz_rt(FZ_CFG->offSessionRef))
#define FZ_CHANGE_DETECTED ((_Bool (*)(void *, uint32_t *))fz_rt(FZ_CFG->offChangeDetected))
#endif

/* Mission Control / Expose is up, a space swipe is running (the same tests SkyLight's own flatten policy makes), or
   the window with id `wid` is being dragged. */
static int fz_session_animating(uint32_t wid) {
    uintptr_t sc = FZ_SESSION_REF;
    uintptr_t a = sc ? *(uintptr_t *)(sc + 0x20) : 0;
    if (!a) return 0;
    uintptr_t expose = *(uintptr_t *)(a + 0x90), pkg = *(uintptr_t *)(a + 0xd8);   /* CGXSessionPackageData */
    if (expose && (*(uintptr_t *)(expose + 0xe8) || *(uintptr_t *)(expose + 0xe0))) return 1;
    return pkg && (*(uintptr_t *)(pkg + FZ_CFG->pkgSwipeOff) || fpDragged(wid, *(uint32_t *)(pkg + FZ_CFG->pkgDraggedOff)));
}

/* Two private pages: motion tracking and the refresh turns (flat_live.h). A fresh region is zero-filled. */
typedef struct {
    FmTable fm;
    FlState fl;
    FlSize rz;
} FzFlat;
_Static_assert(sizeof(FzFlat) <= 8192, "two pages");

/* Finding the pages took one message to the kernel per window and update, all day long. The blob has no writable
   memory of its own to note that they are there, so the note is in the calling thread: slot 250 of its data (the numbers up
   to 255 are handed out by Apple by hand; nothing in the shared cache of 26.7.4 touches 125 to 255 apart from 231). Only
   an empty slot is written, and only our own address in it is believed. */
#ifdef FZ_HOST_TEST
extern uintptr_t fz_test_slot;
#define FZ_SLOT fz_test_slot
#else
#define FZ_SLOT (*(uintptr_t __attribute__((address_space(256))) *)(250 * 8))
#endif

static FzFlat *fz_flat(void) {
    int fresh;
    uintptr_t slot = FZ_SLOT;
    if (slot == FM_TABLE_ADDR) return (FzFlat *)slot;
    FzFlat *t = (FzFlat *)fz_region_at(FM_TABLE_ADDR, sizeof(FzFlat), &fresh);
    if (!t) return 0;
    if (fresh) t->fm.magic = FM_MAGIC;
    if (t->fm.magic != FM_MAGIC) return 0;
    if (!slot) FZ_SLOT = (uintptr_t)t;
    return t;
}

/* The window moved on screen since the last update we were asked about it (Show Desktop...), or it is being resized and drawn
   from its image. */
static int fz_window_moving(uintptr_t rec, uintptr_t win, double now, int resizing) {
    FzFlat *t = fz_flat();
    if (!t) return 0;
    if (resizing) resizing = FZ_CFG->resizeHz >= FP_RESIZE_FREEZE || flResize(&t->rz, now) ? 2 : 1;
    /* [win+0x498]: the window's aggregate CATransform3D (_XGetWindowTransform key 0x7fffff00), +0x60/+0x68 = m41/m42. */
    return fmUpdate(&t->fm, rec, *(double *)(win + 0x4f8), *(double *)(win + 0x500), now, resizing);
}

/* Called by fz_flat_thunk_{r14,rbx} at the flatten-decision convergence point in ca_window_prep_ingestion_phase,
   right after SkyLight wrote its flatten decision. Forces normal-level windows to be drawn from their flattened image
   while they are animated, moved or resized as a whole, see ../flat_policy.h. */
__attribute__((used)) void fz_force(uintptr_t rec, uintptr_t win) {
    if (!rec || !win || *(int32_t *)(win + 0x20) != 0) return;         /* window level 0 only: not Dock, menu bar... */
    uint8_t *decision = (uint8_t *)(rec + FZ_CFG->recDecisionOff);
    uint32_t *reason = (uint32_t *)(rec + FZ_CFG->recReasonOff);
    uint8_t d = *decision, prevD = *(uint8_t *)(rec + FZ_CFG->recPrevDOff);
    int prevPending = (*(uint32_t *)(rec + FZ_CFG->recPrevROff) & FP_REASON_PENDING) != 0;
    *reason &= ~FP_REASON_PENDING;      /* SkyLight may have copied the previous reason, marker included */
    if (!fpEligible(d, *reason)) return;
    double now = *(double *)(rec + FZ_CFG->recNowOff);
    int resizing = fpResizing(*(uint32_t *)(rec + FZ_CFG->recDirtyOff), FZ_CFG->resizeHz);
    if (!*(uintptr_t *)(win + 0x878) && !fz_session_animating(*(uint32_t *)rec) &&   /* 0x878: mesh warp */
        ((d == 3 && !resizing) || !fz_window_moving(rec, win, now, resizing))) {
        *decision = fpAfter(d, prevPending);
        return;
    }
    /* Content changed in this update: SkyLight said so (2 / 4), the window is being resized, or, for a glass
       window that SkyLight excluded before looking at changes (1), its own change test says so. */
    int changedNow = resizing || d == 2 || d == 4;
    if (d == 1 && !resizing) {
        uint32_t why = 0;
        changedNow = FZ_CHANGE_DETECTED((void *)(rec + FZ_CFG->recPolicyOff), &why);
    }
    int tick = 0;
    if ((changedNow || prevPending) && (prevD == 3 || prevD == 4)) {
        FzFlat *t = fz_flat();
        tick = t && flAllow(&t->fl, rec, now, resizing ? FZ_CFG->resizeHz : FZ_CFG->animHz, resizing);
    }
    FpResult r = fpResolve(d, *reason, prevD, prevPending, changedNow, tick);
    *decision = r.decision;
    if (r.pending) *reason |= FP_REASON_PENDING;
}
#endif
