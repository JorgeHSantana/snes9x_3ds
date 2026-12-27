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
extern PmuSpin    g_pmuSpin;
extern bool       g_pmuTestOn;     // the menu's switch, this session only

// Luma3DS's kernel extension answers (false on a console without it and in
// the emulators): the only case in which the switch may go on
bool pmu3dsAvailable(u32 *lumaVersion);

// zero the counters and start them on two events (pmuEvents numbers)
void pmu3dsStart(unsigned event0, unsigned event1);
// what they read now
void pmu3dsRead(u32 *cycles, u32 *count0, u32 *count1);
// counters off
void pmu3dsStop(void);
// the loop with nothing to miss (pmu_profile.h): two instructions, this many times
void pmu3dsSpin(u32 iterations);
// the same with six moves before them: eight instructions a turn
void pmu3dsSpinLong(u32 iterations);
// how the processor is set up (read only): the Cache Type Register, the
// Control Register and the Auxiliary Control Register, whose low bits
// switch the return stack (0), the dynamic (1) and the static (2) branch
// prediction and branch folding (3)
void pmu3dsConfig(u32 *cacheType, u32 *control, u32 *auxControl);

#endif
