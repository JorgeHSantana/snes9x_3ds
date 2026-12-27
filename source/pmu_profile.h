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
// Probes: the counters around code whose misses are known beforehand.
//
// A trace of the core alone, run through a model of the caches
// (tools/icache-sim), explains about 40% of the misses the console counts on
// the same parked scene (2026-12-27: 12.0 thousand instruction misses a
// drawn frame against 4 to 5; 7.1 thousand load misses against 3.8; 5.7
// thousand data MicroTLB misses against 2.0), while the instruction
// MicroTLB agrees. Before the model can choose what to change in the core,
// the difference has to be given a cause, and each candidate has a probe:
//
//  - what a count means and what a miss costs: a run of code longer than the
//    cache, executed line after line (seq), and a buffer longer than the
//    cache, read once a line (dwalk). Every line is a miss, so count /
//    forced is the counter's scale and cycles / forced the cost;
//  - what the other code on this processor adds when its lines are cold: the
//    same run with a wait in each line (seq_slow). The same misses of its
//    own in four times the time: the extra ones came with the time;
//  - lines fetched down a path not taken: lines that jump over the next one
//    with a branch the processor cannot guess, 0, 2, 4 or 6 instructions
//    before the line's end (jump_*). A fetch that ran past the branch into
//    the skipped line shows as two misses a line instead of one;
//  - the size of the data MicroTLB: one load in each of N pages, round and
//    round (dtlb*). No misses while the pages fit, one a load when not;
//  - spin8, the loop with nothing to miss of the earlier rounds: the others'
//    instructions in a window, and their misses when their lines stay warm.
//    (Its two-instruction ancestor took 5 cycles a turn and this one 7 for
//    eight instructions: a predicted branch is free, and the Auxiliary
//    Control Register read 2f, every prediction on.)
//
// One window every PMU_PROBE_PERIOD frames, probes and event pairs taking
// turns; the sums are never reset, so every report line is over the whole
// session and the last ones are the best.

enum { PMU_PROBE_PERIOD = 8, PMU_PROBE_PAIRS = 5, PMU_PROBE_EVENTS = PMU_PROBE_PAIRS * 2 };

// the two sleds of 3dspmu.cpp: 32-byte lines, six to a set of a 16 KB 4-way
// cache, so going round them never finds a line still there
enum { PMU_SLED_LINES = 768, PMU_SLED_BYTES = PMU_SLED_LINES * 32 };
// the buffer of the data probes: one page and one line a step, so the loads
// of the MicroTLB probes fall in different pages and in different sets
enum { PMU_WALK_PAGE_STEP = 4096 + 32, PMU_WALK_MAX_PAGES = 40,
       PMU_WALK_BYTES = PMU_WALK_MAX_PAGES * PMU_WALK_PAGE_STEP };

enum { PMU_RUN_SPIN = 0, PMU_RUN_SEQ, PMU_RUN_JUMP, PMU_RUN_WALK };

struct PmuProbeDef {
    const char   *name;
    unsigned char run;
    // spin: turns, -, -            seq:  passes, turns of the wait in a line, -
    // jump: passes, instructions left in the line after the branch, -
    // walk: loads a pass, bytes from one to the next, passes
    unsigned      a, b, c;
};

static const PmuProbeDef pmuProbes[] = {
    { "spin8",      PMU_RUN_SPIN, 50000, 0, 0 },
    { "seq",        PMU_RUN_SEQ,  3, 1, 0 },
    { "seq_slow",   PMU_RUN_SEQ,  3, 40, 0 },
    { "jump_0left", PMU_RUN_JUMP, 6, 0, 0 },
    { "jump_2left", PMU_RUN_JUMP, 6, 2, 0 },
    { "jump_4left", PMU_RUN_JUMP, 6, 4, 0 },
    { "jump_6left", PMU_RUN_JUMP, 6, 6, 0 },
    { "dwalk",      PMU_RUN_WALK, PMU_SLED_LINES, 32, 3 },
    { "dtlb9",      PMU_RUN_WALK,  9, PMU_WALK_PAGE_STEP, 256 },
    { "dtlb15",     PMU_RUN_WALK, 15, PMU_WALK_PAGE_STEP, 154 },
    { "dtlb24",     PMU_RUN_WALK, 24, PMU_WALK_PAGE_STEP, 96 },
    { "dtlb31",     PMU_RUN_WALK, 31, PMU_WALK_PAGE_STEP, 74 },
    { "dtlb40",     PMU_RUN_WALK, 40, PMU_WALK_PAGE_STEP, 58 },
};
enum { PMU_PROBES = sizeof(pmuProbes) / sizeof(pmuProbes[0]) };

// what a window of the probe forces: instructions of the spin, lines
// executed of a sled (the jump sled executes every other line), loads
static inline unsigned pmu_probe_forced(const PmuProbeDef *d)
{
    switch (d->run) {
        case PMU_RUN_SPIN: return d->a * 8u + 1u;
        case PMU_RUN_SEQ:  return d->a * (unsigned)PMU_SLED_LINES;
        case PMU_RUN_JUMP: return d->a * (unsigned)(PMU_SLED_LINES / 2);
        default:           return d->a * d->c;
    }
}

static const PmuEvent pmuProbeEvents[PMU_PROBE_EVENTS] = {
    { 0x00, "imiss" },
    { 0x01, "ifetch_stall_cyc" },
    { 0x08, "instr" },
    { 0x11, "extmem" },
    { 0x0B, "dread_miss" },
    { 0x04, "dutlb_miss" },
    { 0x03, "iutlb_miss" },
    { 0x02, "dep_stall_cyc" },
    { 0x10, "tlb_miss" },
    { 0x0D, "dwrite_miss" },
};

struct PmuProbeStat {
    unsigned           count;
    unsigned long long sum;
    unsigned           min, max;
};

struct PmuProbes {
    unsigned      frame;                  // frames seen
    unsigned      turn;                   // windows begun
    unsigned char probe, pair;            // of the window under way
    unsigned      reported;               // report lines written
    PmuProbeStat  cycles[PMU_PROBES];
    PmuProbeStat  events[PMU_PROBES][PMU_PROBE_EVENTS];
};

// once a frame: true on the frame that runs a probe
static inline bool pmu_probe_due(PmuProbes *s)
{
    return (++s->frame % PMU_PROBE_PERIOD) == 0;
}

// a window starts: every probe in turn with one pair, then with the next
static inline void pmu_probe_begin(PmuProbes *s, int *probe, int *pair)
{
    const unsigned t = s->turn++;
    s->probe = (unsigned char)(t % PMU_PROBES);
    s->pair  = (unsigned char)((t / PMU_PROBES) % PMU_PROBE_PAIRS);
    *probe = s->probe;
    *pair = s->pair;
}

static inline void pmu_probe_stat_add(PmuProbeStat *st, unsigned v)
{
    if (!st->count || v < st->min) st->min = v;
    if (!st->count || v > st->max) st->max = v;
    st->count++;
    st->sum += v;
}

static inline void pmu_probe_end(PmuProbes *s, unsigned cycles, unsigned count0, unsigned count1)
{
    pmu_probe_stat_add(&s->cycles[s->probe], cycles);
    pmu_probe_stat_add(&s->events[s->probe][s->pair * 2], count0);
    pmu_probe_stat_add(&s->events[s->probe][s->pair * 2 + 1], count1);
}

static inline unsigned pmu_probe_stat_avg(const PmuProbeStat *st)
{
    return st->count ? (unsigned)(st->sum / st->count) : 0;
}

// a report writes this many probes' lines, the probes taking turns
enum { PMU_PROBE_LINES_PER_REPORT = 3 };
static inline int pmu_probe_report_next(PmuProbes *s)
{
    return (int)(s->reported++ % PMU_PROBES);
}

// the switch went on: everything from the start
static inline void pmu_probe_reset(PmuProbes *s)
{
    const PmuProbes zero = {};
    *s = zero;
}

#endif
