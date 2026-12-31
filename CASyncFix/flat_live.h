/*
 * flat_live.h - when a window that is drawn from one image during an animation may refresh its content.
 *
 * Up to 0.9.1 every content change was held back until the animation ends (animHz 0) or all windows were refreshed in
 * the same frame. Here every window keeps refreshing while it moves, but at most one window per frame, taking turns, and the
 * time between two refreshes (k frames) follows what the graphics chip keeps up with. k never goes above FL_KMAX, so
 * content never freezes.
 * Refreshes are only slowed down when frames keep coming late after them, not after one stray late frame; that is taken
 * back when frames stay long without them (a screen or a video with its own pace); every screen has its own clock, because two
 * screens' frames in turn looked like one very fast and uneven screen.
 * Refreshes in every frame or every second frame could only collect bad marks, never lose them (the good mark was given
 * in the third frame after a refresh); and live resize has its own rule, flResize below.
 * Times inside are whole microseconds: a third less code than floating point, and the older caves are only 3616 bytes long.
 * Pure C, no libc, no writable globals: the state lives in the blob's private page.
 */
#ifndef flat_live_h
#define flat_live_h

#include <stdint.h>

#define FL_MAX 100          /* with FmTable this fits two 4 KB pages; windows past it wait for the end of the animation */
#define FL_CLOCKS 3         /* screens */
#define FL_KSTART 3u        /* 20 refreshes per second to begin with */
#define FL_KMAX 10u         /* never fewer than 6 per second in total */
#define FL_AFTER 3u         /* a late frame counts against a refresh for this many frames */
#define FL_LATE 4u          /* what a late refresh adds to the score, a punctual one takes 1 away */
#define FL_TOOMUCH 10u      /* so three late ones close together: refresh less often */
#define FL_GOOD 60u         /* punctual frames before k goes down by one */
#define FL_SLOW 8u          /* long frames in a row: that is the pace now */
#define FL_FRAME 16667      /* us: one frame at 60 Hz */
#define FL_HOLD 10000000    /* us before a rate that was too fast is tried again */
#define FL_SHORT 4000       /* us between two frames of one screen: anything outside is no screen's pace */
#define FL_LONG 60000
#define FL_GAP 250000       /* us: a longer pause is a new animation, not a late frame */
#define FL_IDLE 1000000     /* us: a window not asked about for this long starts anew */
#define FL_RZ_N 24u         /* resize steps that are looked at together */
#define FL_RZ_LATE 8u       /* this many late ones: try the image */
#define FL_RZ_DT 25000      /* us: a step later than this is late */
#define FL_RZ_KEEP 10000000 /* us the image is kept, also for the next resize, when it helped */
#define FL_RZ_BLOCK 60000000 /* us it isn't tried again when it didn't */

typedef struct { uintptr_t rec; int64_t last, seen; } FlWin;

typedef struct {            /* live resize */
    int64_t now, until;     /* newest step; flat: the image is kept until then, not flat: it isn't tried before */
    uint32_t n, late, before, flat;
} FlSize;

typedef struct {            /* one screen */
    int64_t now;            /* frame time of its newest frame */
    int32_t base;           /* normal time between its frames, 0 = slot not used yet */
    uint32_t after, slow;   /* frames since a refresh; long frames in a row */
    uint32_t stale, nStale; /* windows waiting for a refresh: this frame so far, previous frame */
    uint32_t busy;          /* a window was already refreshed in this frame */
} FlClock;

typedef struct {
    int64_t hold;           /* until then k stays above failK */
    uint32_t k, failK, good, refs, score;
    uint32_t cur, n, pad;   /* cur: the screen whose frame is being prepared */
    FlClock c[FL_CLOCKS];
    FlWin w[FL_MAX];
} FlState;

/* Not a time (or before 1970, or not a number): below 1. */
static inline int64_t flTime(double now) { return (int64_t)(now * 1e6 + 0.5); }

/* Which screen a frame time belongs to: the one it is the most whole number of frames after. A time too close to a screen's
   newest frame is another screen's. */
static inline FlClock *flClock(FlState *s, int64_t now) {
    FlClock *best = 0, *old = &s->c[0], *newest = old;
    int32_t bestOff = FL_GAP;
    int crowded = 0;
    for (FlClock *c = &s->c[0]; c < &s->c[FL_CLOCKS]; c++) {
        if (c->now < old->now) old = c;
        if (c->now > newest->now) newest = c;
        int64_t gap = now - c->now;
        if (c->base == 0 || gap >= FL_GAP || gap <= -FL_GAP) continue;
        int32_t dt = (int32_t)gap;
        if (dt * 4 < c->base * 3) { crowded = 1; continue; }
        int32_t off = dt % c->base;
        if (off * 2 > c->base) off = c->base - off;
        if (off < bestOff) { bestOff = off; best = c; }
    }
    /* the only screen that fits is far off, and another one is in between: a new screen */
    if (best && !(crowded && bestOff * 5 > best->base && old->base == 0)) return best;
    return best || crowded ? old : newest;      /* newest: after a pause */
}

static inline void flFrame(FlState *s, int64_t now) {
    if (now == s->c[s->cur].now) return;
    if (!s->k) s->k = FL_KSTART;
    FlClock *c = flClock(s, now);
    s->cur = (uint32_t)(c - s->c);
    int64_t gap = now - c->now;
    if (c->base == 0) { c->base = FL_FRAME; gap = -1; }
    if (gap > 0 && gap < FL_GAP) {
        int32_t dt = (int32_t)gap, base = c->base;
        int late = dt * 2 > base * 3;
        if (dt * 4 <= base * 5) {
            if (dt > FL_SHORT && dt < FL_LONG) c->base = base + (dt - base) * 5 / 16;
            c->slow = 0;
        } else if (dt >= FL_LONG) {
            c->slow = 0;
        } else if (++c->slow >= FL_SLOW) {      /* long without a break: not the refreshes' doing */
            c->base = dt;
            c->slow = 0;
            if (now < s->hold) { s->k = s->failK; s->failK = 0; s->hold = 0; }
            s->score = 0;
        }
        if (c->after < FL_AFTER) {
            c->after++;
            if (late) {
                c->after = FL_AFTER + 1;
                s->score += FL_LATE;
                s->good = s->refs = 0;
                if (s->score >= FL_TOOMUCH) {
                    s->failK = s->k;
                    s->k = s->k * 2 > FL_KMAX ? FL_KMAX : s->k * 2;
                    s->hold = now + FL_HOLD;
                    s->score = 0;
                }
            } else if (c->after == FL_AFTER && s->score) {
                s->score--;
            }
        }
        if (!late && ++s->good >= FL_GOOD && s->refs >= 2) {
            s->good = s->refs = 0;
            if (s->k > 1 && (s->k - 1 > s->failK || now > s->hold)) s->k--;
        }
    } else {
        c->after = FL_AFTER + 1;
        c->slow = 0;
        s->good = s->refs = 0;
    }
    c->nStale = c->stale;
    c->stale = 0;
    c->busy = 0;
    c->now = now;
}

/* True when the window `rec`, whose image misses a change, may be rendered again in this frame. hz: the most refreshes
   per second allowed; 0 or above 60: never (frozen). resizing: always at that rate, because an image of
   the wrong size shows more than a late frame, and without a say in the pace of the animations. */
static inline int flAllow(FlState *s, uintptr_t rec, double time, uint32_t hz, int resizing) {
    int64_t now = flTime(time);
    if (hz - 1 >= 60 || now < 1) return 0;
    flFrame(s, now);
    FlWin *w = &s->w[0], *end = w + s->n, *oldest = w;
    for (; w < end && w->rec != rec; w++) if (w->seen < oldest->seen) oldest = w;
    if (w == end) {
        if (s->n < FL_MAX) s->n++;
        else if (now - oldest->seen > FL_IDLE) w = oldest;
        else return 0;
        w->rec = rec;
        w->last = 0;
        w->seen = 0;
    }
    if (now < w->last || now - w->seen >= FL_IDLE) w->last = now;    /* new here, or back after a pause: its turn comes */
    w->seen = now;
    FlClock *c = &s->c[s->cur];
    c->stale++;
    if (c->busy) return 0;
    uint32_t k = 60 / hz, turns = c->nStale > 1 ? c->nStale : 1;
    if (!resizing && s->k > k) k = s->k;
    if (now - w->last < (int64_t)(k * turns * FL_FRAME) - 4000) return 0;
    if (c->after && c->after < FL_AFTER && s->score) s->score--;    /* no late frame since the refresh before */
    c->busy = 1;
    c->after = resizing ? FL_AFTER + 1 : 0;
    s->refs++;
    w->last = now;
    return 1;
}

/*
 * Live resize. CoreAnimation keeps a window's image in a buffer of exactly the window's size, so while a window is being
 * resized every new image needs a new buffer (up to 20 or 40 MB on this screen), and the old ones push the buffers of other
 * windows out of CoreAnimation's pool of 20. Drawing the window directly, as macOS does, costs less as long as the graphics
 * chip draws it in one frame. So: directly first; when a third of the steps come late, from an image with fewer refreshes;
 * and when that doesn't halve the late steps, the app itself is slow and the window is drawn directly again.
 * One call per resize step with its frame time; 1 = draw it from the image.
 */
static inline int flResize(FlSize *r, double time) {
    int64_t now = flTime(time), dt = now - r->now;
    if (dt == 0) return (int)r->flat;
    r->now = now;
    if (dt < 0 || dt >= FL_GAP) {           /* a new resize */
        r->n = r->late = 0;
        if (now > r->until) r->flat = 0;
        return (int)r->flat;
    }
    if (dt > FL_RZ_DT) r->late++;
    if (++r->n < FL_RZ_N) return (int)r->flat;
    uint32_t late = r->late;
    r->n = r->late = 0;
    if (r->flat) {
        if (now > r->until) r->flat = 0;            /* look again whether it is still needed */
        if (2 * late > r->before) {
            r->flat = 0;
            r->until = now + FL_RZ_BLOCK;
        }
    } else if (late >= FL_RZ_LATE && now > r->until) {
        r->before = late;
        r->flat = 1;
        r->until = now + FL_RZ_KEEP;
    }
    return (int)r->flat;
}

#endif /* flat_live_h */
