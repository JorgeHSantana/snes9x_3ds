#ifndef CORE_PROFILE_H
#define CORE_PROFILE_H

// Where the SNES core spends a frame, measured on the console.
//
// The perf line gives the core's total and, inside it, the time building
// the frame's tiles (ppu=). In the MMX3 ZP dam in Old 3DS mode (console log
// of 2026-12-14) that is 10.1 ms a drawn frame and 6.9 ms a frame whose
// draw was skipped. This profile splits it: the sound processor, the line
// event, HDMA, DMA, the tile building in four parts, and what is left,
// which is the 65816's opcode loop.
//
// Each part is counted without what it calls of the others: HDMA writes a
// register, the register closes a screen section, the section builds tiles;
// that time is tile building, not HDMA. A scope notes the profile's running
// total when it opens and takes off whatever was added while it was open.
//
// It reads the tick counter about a thousand times a frame, so it runs on
// one frame in CORE_PROFILE_EVERY: the other frames pay one test a scope.
// Timers mean nothing in the emulators; the call counts do.

#define CORE_PROFILE_EVERY 31   // prime: no beat with a frame-skip pattern

enum {
    CORE_PH_APU = 0,     // S9xUpdateAPUTimer, every caller
    CORE_PH_LINE,        // the line event (S9xDoHBlankProcessing)
    CORE_PH_HDMA,        // S9xDoHDMA
    CORE_PH_DMA,         // S9xDoDMA
    CORE_PH_PPU_SETUP,   // S9xUpdateScreenHardware: up to the first render call
    CORE_PH_PPU_SUB,     // ...the sub screen's layers
    CORE_PH_PPU_MAIN,    // ...the main screen's layers
    CORE_PH_PPU_TAIL,    // ...the rest (and the whole call when nothing is rendered)
    CORE_PHASES
};

enum { CORE_KIND_DRAWN = 0, CORE_KIND_SKIPPED, CORE_KINDS };

struct CoreProfile {
    bool               on;        // the frame being emulated is a sampled one
    unsigned char      kind;      // CORE_KIND_* of that frame
    unsigned int       frames;    // every frame, never reset
    // the sampled frame under way
    unsigned long long curTotal;              // sum of cur[]
    unsigned long long cur[CORE_PHASES];
    unsigned int       curCalls[CORE_PHASES];
    unsigned int       curReads;              // tick reads the profile itself made
    // the window, by kind of frame
    unsigned int       samples[CORE_KINDS];
    unsigned long long coreTicks[CORE_KINDS];             // the whole core
    unsigned long long ticks[CORE_KINDS][CORE_PHASES];
    unsigned int       calls[CORE_KINDS][CORE_PHASES];
    unsigned int       reads[CORE_KINDS];
};

// a frame starts: decides whether it is sampled
static inline void core_profile_begin_frame(CoreProfile *p, bool drawn)
{
    p->on = (p->frames++ % CORE_PROFILE_EVERY) == 0;
    if (!p->on) return;
    p->kind = drawn ? CORE_KIND_DRAWN : CORE_KIND_SKIPPED;
    p->curTotal = 0;
    p->curReads = 0;
    for (int i = 0; i < CORE_PHASES; i++) { p->cur[i] = 0; p->curCalls[i] = 0; }
}

// a part that calls none of the others ended
static inline void core_profile_add(CoreProfile *p, int phase, unsigned long long ticks)
{
    if (!p->on) return;
    p->cur[phase] += ticks;
    p->curCalls[phase]++;
    p->curTotal += ticks;
}

// a part that may have called others ended: `all` is its whole time,
// `totalBefore` the profile's curTotal when it started
static inline void core_profile_add_exclusive(CoreProfile *p, int phase, unsigned long long all, unsigned long long totalBefore)
{
    if (!p->on) return;
    const unsigned long long inner = p->curTotal - totalBefore;
    core_profile_add(p, phase, all > inner ? all - inner : 0);
}

// the frame's core ended
static inline void core_profile_end_frame(CoreProfile *p, unsigned long long coreTicks)
{
    if (!p->on) return;
    const int k = p->kind;
    p->samples[k]++;
    p->coreTicks[k] += coreTicks;
    p->reads[k] += p->curReads;
    for (int i = 0; i < CORE_PHASES; i++) { p->ticks[k][i] += p->cur[i]; p->calls[k][i] += p->curCalls[i]; }
    p->on = false;
}

// what the window's core time has outside every part: the opcode loop
static inline unsigned long long core_profile_cpu_ticks(const CoreProfile *p, int kind)
{
    unsigned long long parts = 0;
    for (int i = 0; i < CORE_PHASES; i++) parts += p->ticks[kind][i];
    return p->coreTicks[kind] > parts ? p->coreTicks[kind] - parts : 0;
}

// the tile building, its four parts together
static inline unsigned long long core_profile_ppu_ticks(const CoreProfile *p, int kind)
{
    return p->ticks[kind][CORE_PH_PPU_SETUP] + p->ticks[kind][CORE_PH_PPU_SUB]
         + p->ticks[kind][CORE_PH_PPU_MAIN] + p->ticks[kind][CORE_PH_PPU_TAIL];
}

// a report was written: the window starts again (the sampling goes on)
static inline void core_profile_window_reset(CoreProfile *p)
{
    for (int k = 0; k < CORE_KINDS; k++) {
        p->samples[k] = 0;
        p->coreTicks[k] = 0;
        p->reads[k] = 0;
        for (int i = 0; i < CORE_PHASES; i++) { p->ticks[k][i] = 0; p->calls[k][i] = 0; }
    }
}

#endif
