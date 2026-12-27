#ifndef PMU_PROFILE_H
#define PMU_PROFILE_H

#include <stdio.h>

// What the processor's own counters say about a frame of the SNES core.
//
// The console log of 2026-12-26 (four CPU modes, same scene) shows that not
// having the L2 cache costs about 3.6 ms a frame in Old 3DS mode, and about
// the same time at 268 and at 804 MHz: time waiting for memory, not
// instructions. Which wait (instruction cache, data cache, TLB) decides
// what to change, and the timers cannot tell them apart. The ARM11 MPCore
// counts them: two event counters and a cycle counter, readable only in
// supervisor mode (3dspmu.cpp does that part).
//
// Two events fit a frame. The first counter is always the instructions
// executed and the second takes turns through pmuEvents, drawn frames and
// frames whose draw was skipped each on their own turn (a frame-skip
// pattern must not keep an event away from one kind). The counters are
// read around the whole core, twice a frame: reading them around each
// part, as the timers of core_profile.h do, would be two thousand trips
// into the kernel a frame, and each trip pushes lines out of the caches
// being measured.
//
// Why the instructions on every frame: the counters count whatever the
// processor runs between the two readings, the core and whoever took the
// processor from it (interrupts, the kernel, the threads above the main
// one). On a parked scene the core runs the same instructions frame after
// frame, so a frame with more of them is a frame with more of the others',
// and how an event grows with them says what the others cost: the straight
// line through the frames (PmuFit), read at the fewest instructions seen,
// is the core's own count.
//
// Event numbers are the ARM11 MPCore's (its Technical Reference Manual,
// "Performance Monitor Control Register"); the ARM1136's table differs.
// The log prints the number beside the name. The "stall" events count
// cycles, the others occurrences.

enum { PMU_KIND_DRAWN = 0, PMU_KIND_SKIPPED, PMU_KIND_SPIN, PMU_KINDS };
static const char *const pmuKindName[PMU_KINDS] = { "drawn", "skipped", "spin" };

struct PmuEvent { unsigned char number; const char *name; };

enum { PMU_EVENT_INSTR = 0x08 };       // instructions executed: the first counter, always

// the second counter's turns
static const PmuEvent pmuEvents[] = {
    { 0x00, "imiss" },            // instruction cache misses
    { 0x01, "ifetch_stall_cyc" }, // cycles the fetch had no instruction to deliver (cache or TLB)
    { 0x0B, "dread_miss" },       // data cache read misses
    { 0x0D, "dwrite_miss" },      // data cache write misses
    { 0x02, "dep_stall_cyc" },    // cycles stalled on a data dependency (load-use)
    { 0x11, "extmem" },           // requests that left the core for memory
    { 0x04, "dutlb_miss" },       // data MicroTLB misses
    { 0x03, "iutlb_miss" },       // instruction MicroTLB misses
    { 0x10, "tlb_miss" },         // main TLB misses (a page table walk)
    { 0x09, "folded" },           // predicted branches removed before execution: "instr" leaves them out
};
enum { PMU_EVENTS = sizeof(pmuEvents) / sizeof(pmuEvents[0]) };

// who else we can see taking the processor inside a window: the threads of
// ours that wake above the main one (3dspmu.h counts their wakes)
enum { PMU_WAKER_NDSP = 0, PMU_WAKER_P3D, PMU_WAKERS };
static const char *const pmuWakerName[PMU_WAKERS] = { "ndsp", "p3d" };

// the control register for a frame: both events chosen, the three counters
// zeroed and running, their overflow flags cleared and their interrupts off
static inline unsigned pmu_control_value(unsigned event0, unsigned event1)
{
    return ((event0 & 0xffu) << 20) | ((event1 & 0xffu) << 12)
         | 0x700u    // write 1 to clear: the three overflow flags
         | 0x006u    // reset the event counters and the cycle counter
         | 0x001u;   // enable; bits 4-6 (interrupt on overflow) stay 0
}

// ---------------------------------------------------------------------------
// The straight line y = a + b x through the points given, by least squares.
// The sums are of the distances to the first point, so that numbers near a
// million squared and added a thousand times keep their digits.
struct PmuFit {
    unsigned n;
    double   x0, y0, sx, sy, sxx, sxy, syy;
    unsigned xmin, xmax, ymin, ymax;
};

static inline void pmu_fit_add(PmuFit *f, unsigned x, unsigned y)
{
    if (!f->n) { f->x0 = x; f->y0 = y; f->xmin = f->xmax = x; f->ymin = f->ymax = y; }
    if (x < f->xmin) f->xmin = x;
    if (x > f->xmax) f->xmax = x;
    if (y < f->ymin) f->ymin = y;
    if (y > f->ymax) f->ymax = y;
    const double dx = (double)x - f->x0, dy = (double)y - f->y0;
    f->n++;
    f->sx += dx;  f->sy += dy;
    f->sxx += dx * dx;  f->sxy += dx * dy;  f->syy += dy * dy;
}

static inline double pmu_fit_mean_x(const PmuFit *f) { return f->n ? f->x0 + f->sx / f->n : 0.0; }
static inline double pmu_fit_mean_y(const PmuFit *f) { return f->n ? f->y0 + f->sy / f->n : 0.0; }

// b: how much y grows for one more of x (0 when x never changed)
static inline double pmu_fit_slope(const PmuFit *f)
{
    if (f->n < 2) return 0.0;
    const double vx = f->sxx - f->sx * f->sx / f->n;
    return vx > 0.0 ? (f->sxy - f->sx * f->sy / f->n) / vx : 0.0;
}

// the line read at x
static inline double pmu_fit_at(const PmuFit *f, double x)
{
    return pmu_fit_mean_y(f) + pmu_fit_slope(f) * (x - pmu_fit_mean_x(f));
}

// how much of a line the points are: -1 to 1, 0 when either never changed
static inline double pmu_fit_r(const PmuFit *f)
{
    if (f->n < 2) return 0.0;
    const double vx = f->sxx - f->sx * f->sx / f->n, vy = f->syy - f->sy * f->sy / f->n;
    if (!(vx > 0.0) || !(vy > 0.0)) return 0.0;
    double lo = 0.0, hi = vx * vy > 1.0 ? vx * vy : 1.0;      // square root by halving: no libm here
    for (int i = 0; i < 80; i++) { const double mid = (lo + hi) / 2; if (mid * mid < vx * vy) lo = mid; else hi = mid; }
    return lo > 0.0 ? (f->sxy - f->sx * f->sy / f->n) / lo : 0.0;
}

// ---------------------------------------------------------------------------
// spin: the counters around a loop of ours with nothing to miss (eight
// instructions on one line, the branch predicted and folded), every
// PMU_SPIN_PERIOD frames, just before the core. Whatever it counts beyond
// its own instructions is the others', all of it, so its lines say what
// one instruction of the others brings with it; and the "folded" count has
// to come out as its turns.
enum { PMU_SPIN_PERIOD = 8, PMU_SPIN_TURNS = 50000 };

// The report of every 300 frames keeps the averages of drawn and skipped
// frames (comparable with the logs before this). The lines are kept apart
// and longer, PMU_FIT_FRAMES counted frames each, and start again after
// each report so that a change of scene spoils one report and not the
// session; the spin does not depend on the scene and is never restarted.
enum { PMU_FIT_FRAMES = 1800 };

struct PmuKind {
    // the averages' window
    unsigned           frames;
    unsigned long long cycles, instr;
    unsigned           eventFrames[PMU_EVENTS];
    unsigned long long events[PMU_EVENTS];
    // the lines' window
    PmuFit             cyclesByInstr;              // every frame
    PmuFit             eventByInstr[PMU_EVENTS];   // the frames that counted the event
    PmuFit             instrByWake[PMU_WAKERS];    // every frame: instructions against a waker's wakes
};

struct PmuProfile {
    unsigned      turn[PMU_KINDS];     // never reset: whose event is next
    unsigned char event, kind;         // of the window under way
    unsigned      frame;               // frames seen (the spin's period)
    unsigned      sinceFit;            // core windows since the lines were reported
    PmuKind       k[PMU_KINDS];
};

// once a frame: true on the frame that spins first
static inline bool pmu_spin_due(PmuProfile *p)
{
    return (++p->frame % PMU_SPIN_PERIOD) == 0;
}

// a window starts: returns the event (index of pmuEvents) to count beside
// the instructions
static inline int pmu_profile_begin(PmuProfile *p, int kind)
{
    p->kind = (unsigned char)kind;
    p->event = (unsigned char)(p->turn[kind]++ % PMU_EVENTS);
    return p->event;
}

// the window ended: what the three counters read and how many times each
// waker woke inside it
static inline void pmu_profile_end(PmuProfile *p, unsigned cycles, unsigned instr, unsigned count, const unsigned *wakes)
{
    PmuKind *k = &p->k[p->kind];
    const int e = p->event;
    k->frames++;
    k->cycles += cycles;
    k->instr += instr;
    k->eventFrames[e]++;
    k->events[e] += count;
    pmu_fit_add(&k->cyclesByInstr, instr, cycles);
    pmu_fit_add(&k->eventByInstr[e], instr, count);
    for (int w = 0; w < PMU_WAKERS; w++) pmu_fit_add(&k->instrByWake[w], wakes[w], instr);
    if (p->kind != PMU_KIND_SPIN) p->sinceFit++;
}

// per frame, over the frames that counted it (0 when none did)
static inline unsigned pmu_profile_event_avg(const PmuProfile *p, int kind, int event)
{
    const unsigned n = p->k[kind].eventFrames[event];
    return n ? (unsigned)(p->k[kind].events[event] / n) : 0;
}

static inline unsigned pmu_profile_cycles_avg(const PmuProfile *p, int kind)
{
    return p->k[kind].frames ? (unsigned)(p->k[kind].cycles / p->k[kind].frames) : 0;
}

static inline unsigned pmu_profile_instr_avg(const PmuProfile *p, int kind)
{
    return p->k[kind].frames ? (unsigned)(p->k[kind].instr / p->k[kind].frames) : 0;
}

// the report of the averages was written: their window starts again (the
// turns and the lines go on)
static inline void pmu_profile_window_reset(PmuProfile *p)
{
    for (int i = 0; i < PMU_KINDS; i++) {
        PmuKind *k = &p->k[i];
        k->frames = 0;
        k->cycles = k->instr = 0;
        for (int e = 0; e < PMU_EVENTS; e++) { k->eventFrames[e] = 0; k->events[e] = 0; }
    }
}

// true when the lines have their frames
static inline bool pmu_profile_fit_due(const PmuProfile *p)
{
    return p->sinceFit >= PMU_FIT_FRAMES;
}

// the lines were reported: drawn and skipped start again, the spin goes on
static inline void pmu_profile_fit_reset(PmuProfile *p)
{
    const PmuFit zero = {};
    for (int i = 0; i < PMU_KINDS; i++) {
        if (i == PMU_KIND_SPIN) continue;
        PmuKind *k = &p->k[i];
        k->cyclesByInstr = zero;
        for (int e = 0; e < PMU_EVENTS; e++) k->eventByInstr[e] = zero;
        for (int w = 0; w < PMU_WAKERS; w++) k->instrByWake[w] = zero;
    }
    p->sinceFit = 0;
}

// the switch went on: everything from the start
static inline void pmu_profile_reset(PmuProfile *p)
{
    const PmuProfile zero = {};
    *p = zero;
}

// ---------------------------------------------------------------------------
// The report's text. Each writes one line into `out` and returns its length,
// 0 when there is nothing to say; a line that does not fit is cut, never
// overrun.
enum { PMU_LINE = 640, PMU_FIT_EVENTS_A_LINE = 3 };

static inline int pmu_text_put(int size, int at, int wrote)
{
    if (wrote < 0) return at;
    return at + wrote < size ? at + wrote : size - 1;
}

// the averages of a kind: per frame, each event over the frames that
// counted it, its MPCore number in brackets
static inline int pmu_text_averages(const PmuProfile *p, int kind, char *out, int size)
{
    const PmuKind *k = &p->k[kind];
    if (!k->frames || size < 2) return 0;
    int at = pmu_text_put(size, 0, snprintf(out, (size_t)size, "[perf][pmu] %s frames=%u per frame: cycles=%u instr[%02x]=%u |",
        pmuKindName[kind], k->frames, pmu_profile_cycles_avg(p, kind), (unsigned)PMU_EVENT_INSTR, pmu_profile_instr_avg(p, kind)));
    for (int e = 0; e < PMU_EVENTS; e++) {
        if (!k->eventFrames[e]) continue;
        at = pmu_text_put(size, at, snprintf(out + at, (size_t)(size - at), " %s[%02x]=%u",
            pmuEvents[e].name, (unsigned)pmuEvents[e].number, pmu_profile_event_avg(p, kind, e)));
    }
    return at;
}

// the first line of a kind's lines: instructions and cycles as
// average/least/most, the cycles of the frame with the fewest instructions
// ("own") and what one more instruction costs; then each waker's wakes a
// window and the instructions one wake brings
static inline int pmu_text_fit_head(const PmuProfile *p, int kind, const int *wakerCore, char *out, int size)
{
    const PmuKind *k = &p->k[kind];
    const PmuFit *cy = &k->cyclesByInstr;
    if (cy->n < 2 || size < 2) return 0;
    int at = pmu_text_put(size, 0, snprintf(out, (size_t)size, "[perf][pmu] fit %s n=%u instr=%.0f/%u/%u cycles=%.0f/%u/%u own=%.0f +%.2f per instr r=%.2f",
        pmuKindName[kind], cy->n, pmu_fit_mean_x(cy), cy->xmin, cy->xmax,
        pmu_fit_mean_y(cy), cy->ymin, cy->ymax, pmu_fit_at(cy, cy->xmin), pmu_fit_slope(cy), pmu_fit_r(cy)));
    for (int w = 0; w < PMU_WAKERS; w++) {
        const PmuFit *wf = &k->instrByWake[w];
        at = pmu_text_put(size, at, snprintf(out + at, (size_t)(size - at), " | %s (core %d) wakes=%.2f/%u/%u instr each=%.0f r=%.2f",
            pmuWakerName[w], wakerCore[w], pmu_fit_mean_x(wf), wf->xmin, wf->xmax, pmu_fit_slope(wf), pmu_fit_r(wf)));
    }
    return at;
}

// the next line of a kind's events, from *event on (start at 0): each as
// average/least/most over its frames, the line read at the kind's fewest
// instructions ("own") and what a thousand more instructions add. Moves
// *event past what it wrote; 0 when no event is left.
static inline int pmu_text_fit_events(const PmuProfile *p, int kind, int *event, char *out, int size)
{
    const PmuKind *k = &p->k[kind];
    int at = 0, wrote = 0;
    if (size < 2) return 0;
    for (; *event < PMU_EVENTS && wrote < PMU_FIT_EVENTS_A_LINE; (*event)++) {
        const PmuFit *f = &k->eventByInstr[*event];
        if (f->n < 2) continue;
        if (!wrote) at = pmu_text_put(size, 0, snprintf(out, (size_t)size, "[perf][pmu] fit %s", pmuKindName[kind]));
        at = pmu_text_put(size, at, snprintf(out + at, (size_t)(size - at), " | %s[%02x] n=%u %.0f/%u/%u own=%.0f +%.1f per 1000 instr r=%.2f",
            pmuEvents[*event].name, (unsigned)pmuEvents[*event].number, f->n, pmu_fit_mean_y(f), f->ymin, f->ymax,
            pmu_fit_at(f, k->cyclesByInstr.xmin), pmu_fit_slope(f) * 1000.0, pmu_fit_r(f)));
        wrote++;
    }
    return wrote ? at : 0;
}

#endif
