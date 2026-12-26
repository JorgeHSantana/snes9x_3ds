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

enum { PMU_PAIRS = 6, PMU_EVENTS = PMU_PAIRS * 2 };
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

#endif
