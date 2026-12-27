#ifndef PMU_PROFILE_H
#define PMU_PROFILE_H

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
// Two events fit a frame, so the frames take turns through PMU_PAIRS pairs,
// drawn frames and frames whose draw was skipped each on their own turn (a
// frame-skip pattern must not keep an event away from one kind). The
// counters are read around the whole core, twice a frame: reading them
// around each part, as the timers of core_profile.h do, would be two
// thousand trips into the kernel a frame, and each trip pushes lines out
// of the caches being measured.
//
// Event numbers are the ARM11 MPCore's (its Technical Reference Manual,
// "Performance Monitor Control Register"); the ARM1136's table differs.
// The log prints the number beside the name. The "stall" events count
// cycles, the others occurrences.

enum { PMU_PAIRS = 7, PMU_EVENTS = PMU_PAIRS * 2 };
enum { PMU_KIND_DRAWN = 0, PMU_KIND_SKIPPED, PMU_KINDS };

struct PmuEvent { unsigned char number; const char *name; };

// pair p is events 2p and 2p+1
static const PmuEvent pmuEvents[PMU_EVENTS] = {
    { 0x08, "instr" },            // instructions executed
    { 0x07, "brmiss" },           // branches mispredicted
    { 0x00, "imiss" },            // instruction cache misses
    { 0x01, "ifetch_stall_cyc" }, // cycles the fetch had no instruction to deliver (cache or TLB)
    { 0x0B, "dread_miss" },       // data cache read misses
    { 0x0D, "dwrite_miss" },      // data cache write misses
    { 0x12, "lsu_stall_cyc" },    // cycles stalled on a full load/store queue
    { 0x02, "dep_stall_cyc" },    // cycles stalled on a data dependency (load-use)
    { 0x03, "iutlb_miss" },       // instruction MicroTLB misses
    { 0x04, "dutlb_miss" },       // data MicroTLB misses
    { 0x10, "tlb_miss" },         // main TLB misses (a page table walk)
    { 0x11, "extmem" },           // requests that left the core for memory
    { 0x05, "branch" },           // branches executed
    { 0x06, "br_notpred" },       // branches the predictor had no guess for
};

// the control register for a frame: both events chosen, the three counters
// zeroed and running, their overflow flags cleared and their interrupts off
static inline unsigned pmu_control_value(unsigned event0, unsigned event1)
{
    return ((event0 & 0xffu) << 20) | ((event1 & 0xffu) << 12)
         | 0x700u    // write 1 to clear: the three overflow flags
         | 0x006u    // reset the event counters and the cycle counter
         | 0x001u;   // enable; bits 4-6 (interrupt on overflow) stay 0
}

struct PmuProfile {
    unsigned           turn[PMU_KINDS];                  // never reset: whose pair is next
    unsigned char      pair;                             // of the frame under way
    unsigned char      kind;
    // the window
    unsigned           frames[PMU_KINDS];
    unsigned long long cycles[PMU_KINDS];
    unsigned           eventFrames[PMU_KINDS][PMU_EVENTS];
    unsigned long long events[PMU_KINDS][PMU_EVENTS];
};

// a frame starts: returns the pair to count on it
static inline int pmu_profile_begin(PmuProfile *p, bool drawn)
{
    p->kind = drawn ? PMU_KIND_DRAWN : PMU_KIND_SKIPPED;
    p->pair = (unsigned char)(p->turn[p->kind]++ % PMU_PAIRS);
    return p->pair;
}

// the frame ended: what the three counters read
static inline void pmu_profile_end(PmuProfile *p, unsigned cycles, unsigned count0, unsigned count1)
{
    const int k = p->kind, e = p->pair * 2;
    p->frames[k]++;
    p->cycles[k] += cycles;
    p->eventFrames[k][e]++;      p->events[k][e]     += count0;
    p->eventFrames[k][e + 1]++;  p->events[k][e + 1] += count1;
}

// per frame, over the frames that counted it (0 when none did)
static inline unsigned pmu_profile_event_avg(const PmuProfile *p, int kind, int event)
{
    const unsigned n = p->eventFrames[kind][event];
    return n ? (unsigned)(p->events[kind][event] / n) : 0;
}

static inline unsigned pmu_profile_cycles_avg(const PmuProfile *p, int kind)
{
    return p->frames[kind] ? (unsigned)(p->cycles[kind] / p->frames[kind]) : 0;
}

// a report was written: the window starts again (the turns go on)
static inline void pmu_profile_window_reset(PmuProfile *p)
{
    for (int k = 0; k < PMU_KINDS; k++) {
        p->frames[k] = 0;
        p->cycles[k] = 0;
        for (int e = 0; e < PMU_EVENTS; e++) { p->eventFrames[k][e] = 0; p->events[k][e] = 0; }
    }
}

// ---------------------------------------------------------------------------
// What else runs on the core's processor while a frame is counted.
//
// The counters do not know threads: they count whatever the processor runs
// between the two reads, the kernel's interrupt handlers and the other
// threads of that processor included. A trace of the core alone, run
// through a model of the instruction cache (tools/icache-sim), explains a
// third of the misses the console counts a frame. To tell how much of the
// rest is not the core's, every PMU_SPIN_PERIOD frames the counters are
// read around a loop that has nothing to miss: two instructions on one
// cache line, PMU_SPIN_ITERATIONS times. Every miss counted there, and
// every instruction above PMU_SPIN_OWN_INSTR, belongs to somebody else.
// The least disturbed window of a report (the minimum) is the cost of the
// reads themselves.
//
// The console's answer (2026-12-27, 800,000 iterations): some 60 thousand
// instructions and a thousand misses of others in 16 ms, a twentieth of
// what a frame of the core misses. And the loop took 5.1 cycles a turn,
// the manual's figure for a taken branch predicted statically (4 cycles)
// rather than by the branch target cache (0 or 1). So a second loop with
// the same number of instructions and a quarter of the branches runs right
// after it (PMU_SPIN_LONG_ITERATIONS turns of eight instructions): the two
// cycle counts give what a taken branch costs, apart from the instructions.

enum { PMU_SPIN_PERIOD = 64, PMU_SPIN_PAIRS = 2, PMU_SPIN_EVENTS = PMU_SPIN_PAIRS * 2 };
#define PMU_SPIN_ITERATIONS      200000u
#define PMU_SPIN_OWN_INSTR       (PMU_SPIN_ITERATIONS * 2u + 1u)   // subs, bne; and the return
#define PMU_SPIN_LONG_ITERATIONS (PMU_SPIN_ITERATIONS / 4u)        // six moves, subs, bne

static const PmuEvent pmuSpinEvents[PMU_SPIN_EVENTS] = {
    { 0x08, "instr" },
    { 0x00, "imiss" },
    { 0x01, "ifetch_stall_cyc" },
    { 0x0B, "dread_miss" },
};

struct PmuSpin {
    unsigned           frame;                    // never reset: frames seen
    unsigned           turn;                     // never reset: whose pair is next
    unsigned char      pair;                     // of the window under way
    // the report
    unsigned           windows;
    unsigned long long cycles;
    unsigned           minCycles;
    unsigned long long longCycles;               // the eight-instruction loop
    unsigned           minLongCycles;
    unsigned           count[PMU_SPIN_EVENTS];
    unsigned long long sum[PMU_SPIN_EVENTS];
    unsigned           min[PMU_SPIN_EVENTS];
    unsigned           max[PMU_SPIN_EVENTS];
};

// once a frame: true on the frame that spins
static inline bool pmu_spin_due(PmuSpin *s)
{
    return (++s->frame % PMU_SPIN_PERIOD) == 0;
}

// a window starts: returns the pair to count on it
static inline int pmu_spin_begin(PmuSpin *s)
{
    s->pair = (unsigned char)(s->turn++ % PMU_SPIN_PAIRS);
    return s->pair;
}

static inline void pmu_spin_add_event(PmuSpin *s, int e, unsigned v)
{
    if (!s->count[e] || v < s->min[e]) s->min[e] = v;
    if (!s->count[e] || v > s->max[e]) s->max[e] = v;
    s->count[e]++;
    s->sum[e] += v;
}

// longCycles: what the eight-instruction loop took, counted on its own
static inline void pmu_spin_end(PmuSpin *s, unsigned cycles, unsigned count0, unsigned count1, unsigned longCycles)
{
    if (!s->windows || cycles < s->minCycles) s->minCycles = cycles;
    if (!s->windows || longCycles < s->minLongCycles) s->minLongCycles = longCycles;
    s->windows++;
    s->cycles += cycles;
    s->longCycles += longCycles;
    pmu_spin_add_event(s, s->pair * 2, count0);
    pmu_spin_add_event(s, s->pair * 2 + 1, count1);
}

static inline unsigned pmu_spin_cycles_avg(const PmuSpin *s)
{
    return s->windows ? (unsigned)(s->cycles / s->windows) : 0;
}

static inline unsigned pmu_spin_long_cycles_avg(const PmuSpin *s)
{
    return s->windows ? (unsigned)(s->longCycles / s->windows) : 0;
}

static inline unsigned pmu_spin_event_avg(const PmuSpin *s, int e)
{
    return s->count[e] ? (unsigned)(s->sum[e] / s->count[e]) : 0;
}

// a report was written: the window starts again (frame and turn go on)
static inline void pmu_spin_window_reset(PmuSpin *s)
{
    s->windows = 0;
    s->cycles = 0;
    s->minCycles = 0;
    s->longCycles = 0;
    s->minLongCycles = 0;
    for (int e = 0; e < PMU_SPIN_EVENTS; e++) { s->count[e] = 0; s->sum[e] = 0; s->min[e] = 0; s->max[e] = 0; }
}

#endif
