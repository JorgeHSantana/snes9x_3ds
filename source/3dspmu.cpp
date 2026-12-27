#include "3dspmu.h"

PmuProfile g_pmuProf = {};
bool       g_pmuTestOn = false;

volatile bool g_pmuWindowOpen = false;
volatile u32  g_pmuWakes[PMU_WAKERS] = {};
volatile s32  g_pmuWakerCore[PMU_WAKERS] = { -1, -1, -1 };

// what the two supervisor-mode routines exchange with the rest: they take
// no arguments and call nothing
static volatile u32 s_control, s_cycles, s_count0, s_count1;

// Supervisor mode. CP15 c15, c12: 0 = control, 1 = cycle counter,
// 2 and 3 = the event counters (ARM11 MPCore).
static s32 pmuKernelWriteControl(void)
{
    const u32 v = s_control;
    __asm__ volatile("mcr p15, 0, %0, c15, c12, 0" : : "r"(v));
    return 0;
}

static s32 pmuKernelRead(void)
{
    u32 a, b, c;
    __asm__ volatile("mrc p15, 0, %0, c15, c12, 2" : "=r"(a));
    __asm__ volatile("mrc p15, 0, %0, c15, c12, 3" : "=r"(b));
    __asm__ volatile("mrc p15, 0, %0, c15, c12, 1" : "=r"(c));
    s_count0 = a; s_count1 = b; s_cycles = c;
    return 0;
}

// CP15 c0, c0, 1: the Cache Type Register; c1, c0, 0 and 1: the Control
// and the Auxiliary Control Register. Read, never written.
static s32 pmuKernelReadConfig(void)
{
    u32 a, b, c;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 1" : "=r"(a));
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(b));
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 1" : "=r"(c));
    s_count0 = a; s_count1 = b; s_cycles = c;
    return 0;
}

// Luma3DS: svcCustomBackdoor(func, ...) calls func in supervisor mode, on
// the supervisor stack (the official svcBackdoor borrows the user stack
// and crashes if the thread is switched meanwhile)
static Result __attribute__((naked, noinline)) pmuCustomBackdoor(s32 (*func)(void))
{
    __asm__("svc 0x80\n"
            "bx lr\n");
}

bool pmu3dsAvailable(u32 *lumaVersion)
{
    // system info type 0x10000 is Luma3DS's own: its version. The official
    // kernel refuses the type; Citra and Azahar answer 0.
    s64 v = 0;
    if (R_FAILED(svcGetSystemInfo(&v, 0x10000, 0)) || v == 0) return false;
    if (lumaVersion) *lumaVersion = (u32)v;
    return true;
}

void pmu3dsStart(unsigned event0, unsigned event1)
{
    s_control = pmu_control_value(event0, event1);
    for (int w = 0; w < PMU_WAKERS; w++) g_pmuWakes[w] = 0;
    pmuCustomBackdoor(pmuKernelWriteControl);
    g_pmuWindowOpen = true;
}

void pmu3dsRead(u32 *cycles, u32 *count0, u32 *count1)
{
    g_pmuWindowOpen = false;
    pmuCustomBackdoor(pmuKernelRead);
    *cycles = s_cycles; *count0 = s_count0; *count1 = s_count1;
}

void pmu3dsWakes(unsigned *wakes)
{
    for (int w = 0; w < PMU_WAKERS; w++) wakes[w] = g_pmuWakes[w];
}

void pmu3dsCensusRestart(void)
{
    for (int w = 0; w < PMU_WAKERS; w++) g_pmuWakerCore[w] = -1;
}

// The spin (pmu_profile.h): it calls nothing and touches no memory, so what
// its window counts beyond its own instructions is the rest of the
// processor's. Aligned so that the eight instructions are one cache line.
static void __attribute__((naked, noinline, aligned(32))) pmuSpin8(u32 turns)
{
    __asm__("1: mov r1, r1\n"
            "mov r1, r1\n"
            "mov r1, r1\n"
            "mov r1, r1\n"
            "mov r1, r1\n"
            "mov r1, r1\n"
            "subs r0, r0, #1\n"
            "bne 1b\n"
            "bx lr\n");
}

void pmu3dsSpin8(u32 turns)
{
    pmuSpin8(turns);
}

void pmu3dsConfig(u32 *cacheType, u32 *control, u32 *auxControl)
{
    pmuCustomBackdoor(pmuKernelReadConfig);
    *cacheType = s_count0; *control = s_count1; *auxControl = s_cycles;
}

void pmu3dsStop(void)
{
    s_control = 0x700u;   // disabled, flags cleared
    pmuCustomBackdoor(pmuKernelWriteControl);
}
