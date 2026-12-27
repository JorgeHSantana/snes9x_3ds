#include "3dspmu.h"

#include <malloc.h>
#include <string.h>

PmuProfile g_pmuProf = {};
PmuProbes  g_pmuProbes = {};
bool       g_pmuTestOn = false;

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
    pmuCustomBackdoor(pmuKernelWriteControl);
}

void pmu3dsRead(u32 *cycles, u32 *count0, u32 *count1)
{
    pmuCustomBackdoor(pmuKernelRead);
    *cycles = s_cycles; *count0 = s_count0; *count1 = s_count1;
}

// The probes (pmu_profile.h). None of them calls anything or touches the
// stack inside its loops, so what a window counts beyond what the probe forces is the
// rest of the processor's.

// eight instructions on one line, nothing to miss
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

// The two sleds: PMU_SLED_LINES lines of 32 bytes each, six to a set of the
// instruction cache, so a pass never finds a line of the pass before.
//
// pmuSledSeq(passes, wait): every line in address order, each one waiting
// `wait` turns of a two-instruction loop inside itself (1 or more).
//
// pmuSledJump(passes, left): every other line, each leaving through a
// branch by register (which the processor cannot guess) to the line after
// the next, with `left` instructions (0, 2, 4 or 6) between that branch and
// the end of its line. The lines jumped over are never executed.
extern "C" void pmuSledSeq(u32 passes, u32 wait);
extern "C" void pmuSledJump(u32 passes, u32 left);
__asm__(
    ".pushsection .text.pmuSleds, \"ax\", %progbits\n"
    ".arm\n"
    ".balign 32\n"
    ".type pmuSledSeq, %function\n"
    "pmuSledSeq:\n"
    ".rept 768\n"
    "  mov r2, r1\n"
    "1:\n"
    "  subs r2, r2, #1\n"
    "  bne 1b\n"
    "  mov r0, r0\n"
    "  mov r0, r0\n"
    "  mov r0, r0\n"
    "  mov r0, r0\n"
    "  mov r0, r0\n"
    ".endr\n"
    "  subs r0, r0, #1\n"
    "  bne pmuSledSeq\n"
    "  bx lr\n"
    ".size pmuSledSeq, . - pmuSledSeq\n"
    ".balign 32\n"
    ".type pmuSledJump, %function\n"
    "pmuSledJump:\n"
    "  adr r3, 2f\n"
    "  rsb r1, r1, #6\n"               // the word of the line to enter at
    "  add r3, r3, r1, lsl #2\n"
    "  bx r3\n"
    ".balign 32\n"
    "2:\n"
    ".rept 384\n"
    "  .rept 4\n"                      // entered at word 0, 2, 4 or 6
    "    add r3, r3, #64\n"
    "    bx r3\n"
    "  .endr\n"
    "  .rept 8\n"                      // the line jumped over
    "    mov r0, r0\n"
    "  .endr\n"
    ".endr\n"
    "  .rept 8\n"                      // the last jump lands here, at its word
    "    mov r0, r0\n"
    "  .endr\n"
    "  subs r0, r0, #1\n"
    "  bxeq lr\n"
    "  sub r3, r3, #24576\n"           // PMU_SLED_BYTES back: the first line, same word
    "  bx r3\n"
    ".size pmuSledJump, . - pmuSledJump\n"
    ".popsection\n");

// one load every `step` bytes, `loads` of them, `passes` times. The address
// of each load waits for the one before (the loaded word, masked to zero,
// is added to it), as code that uses what it loads does: a miss is paid
// in full before the next one starts.
static void __attribute__((naked, noinline)) pmuWalk(const u8 *base, u32 loads, u32 step, u32 passes)
{
    __asm__("push {r4, r5}\n"
            "1: mov r12, r0\n"
            "mov r4, r1\n"
            "2: ldr r5, [r12]\n"
            "and r5, r5, #0\n"
            "add r12, r12, r5\n"
            "add r12, r12, r2\n"
            "subs r4, r4, #1\n"
            "bne 2b\n"
            "subs r3, r3, #1\n"
            "bne 1b\n"
            "pop {r4, r5}\n"
            "bx lr\n");
}

static u8 *s_walk = NULL;

void pmu3dsProbePrepare(void)
{
    if (s_walk != NULL) return;
    s_walk = (u8 *)memalign(4096, PMU_WALK_BYTES);
    if (s_walk != NULL) memset(s_walk, 0x5a, PMU_WALK_BYTES);
}

bool pmu3dsProbeRun(const PmuProbeDef *probe)
{
    switch (probe->run) {
        case PMU_RUN_SPIN: pmuSpin8(probe->a); return true;
        case PMU_RUN_SEQ:  pmuSledSeq(probe->a, probe->b); return true;
        case PMU_RUN_JUMP: pmuSledJump(probe->a, probe->b); return true;
        default:
            if (s_walk == NULL) return false;
            pmuWalk(s_walk, probe->a, probe->b, probe->c);
            return true;
    }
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
