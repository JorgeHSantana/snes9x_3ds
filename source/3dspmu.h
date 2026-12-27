#ifndef _3DSPMU_H_
#define _3DSPMU_H_

#include <3ds.h>
#include "pmu_profile.h"

// The console side of pmu_profile.h: the ARM11's performance counters are
// only readable in supervisor mode, and the only way there from an
// application is Luma3DS's svcCustomBackdoor (svc 0x80: runs a function in
// supervisor mode on the supervisor stack). Nothing here runs unless the
// test switch in the menu is on, and the switch is not saved: it is off at
// every start.

extern PmuProfile g_pmuProf;
extern bool       g_pmuTestOn;     // the menu's switch, this session only

// Luma3DS's kernel extension answers (false on a console without it and in
// the emulators): the only case in which the switch may go on
bool pmu3dsAvailable(u32 *lumaVersion);

// zero the counters and start them on two events (their numbers), and
// open the window in which the wakers are counted
void pmu3dsStart(unsigned event0, unsigned event1);
// what they read now; closes the window
void pmu3dsRead(u32 *cycles, u32 *count0, u32 *count1);
// counters off
void pmu3dsStop(void);
// the loop of pmu_profile.h's spin: eight instructions on one line, `turns`
// times, nothing to miss
void pmu3dsSpin8(u32 turns);

// The wakers of pmu_profile.h: threads of ours that take the processor
// from the main one. Each calls pmu3dsNoteWake when it wakes; the wakes
// that fall inside a window are counted, and the core each ran on is kept
// (-1 until its first wake in a window).
extern volatile bool g_pmuWindowOpen;
extern volatile u32  g_pmuWakes[PMU_WAKERS];
extern volatile s32  g_pmuWakerCore[PMU_WAKERS];
static inline void pmu3dsNoteWake(int who)
{
    if (!g_pmuWindowOpen) return;
    __atomic_fetch_add(&g_pmuWakes[who], 1, __ATOMIC_RELAXED);
    if (g_pmuWakerCore[who] < 0) g_pmuWakerCore[who] = svcGetProcessorID();
}
// the wakes of the window that pmu3dsRead closed
void pmu3dsWakes(unsigned *wakes);
// the wakers are asked for their core again (one of them changes thread
// when the P3D stamp changes hands)
void pmu3dsCensusRestart(void);

// how the processor is set up (read only): the Cache Type Register, the
// Control Register and the Auxiliary Control Register, whose low bits
// switch the return stack (0), the dynamic (1) and the static (2) branch
// prediction and branch folding (3)
void pmu3dsConfig(u32 *cacheType, u32 *control, u32 *auxControl);

#endif
