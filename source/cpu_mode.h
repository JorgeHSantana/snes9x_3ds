#ifndef CPU_MODE_H
#define CPU_MODE_H

// 3DS Mode (settings3DS.Overclock): what each value asks of a New 3DS.
// Old and New are the two a player picks. The two test modes flip one
// switch at a time, so a console log can tell how much of the Old-mode
// cost is the clock and how much is the missing L2 cache: the console log
// of 2026-12-26 has the two interpreters (65816 loop, SPC700) at about 4.3
// times their instruction count and the tile building at 2.7, and an
// emulator that counts instructions cannot say why.
enum
{
    CPU_MODE_OLD        = 0,   // 268 MHz, no L2
    CPU_MODE_NEW        = 1,   // 804 MHz + L2
    CPU_MODE_L2_ONLY    = 2,   // 268 MHz + L2
    CPU_MODE_CLOCK_ONLY = 3,   // 804 MHz, no L2
    CPU_MODES           = 4
};

// PTMSYSM_ConfigureNew3DSCPU bits
#define CPU_PTM_CLOCK 1
#define CPU_PTM_L2    2

// a value from an old or damaged config file: the default (New)
static inline int cpu_mode_clamp(int mode)
{
    return (mode < 0 || mode >= CPU_MODES) ? CPU_MODE_NEW : mode;
}

static inline unsigned char cpu_mode_ptm_bits(int mode)
{
    switch (cpu_mode_clamp(mode))
    {
        case CPU_MODE_OLD:        return 0;
        case CPU_MODE_L2_ONLY:    return CPU_PTM_L2;
        case CPU_MODE_CLOCK_ONLY: return CPU_PTM_CLOCK;
        default:                  return CPU_PTM_CLOCK | CPU_PTM_L2;
    }
}

// Without ptm:sysm only osSetSpeedupEnable is left, and it moves both
// switches together: the mode that is really in force then, so the menu
// and the log never name a test mode that did not happen.
static inline int cpu_mode_fallback(int mode)
{
    return (cpu_mode_ptm_bits(mode) & CPU_PTM_CLOCK) ? CPU_MODE_NEW : CPU_MODE_OLD;
}

// for the log header
static inline const char* cpu_mode_label(int mode)
{
    switch (cpu_mode_clamp(mode))
    {
        case CPU_MODE_OLD:        return "Old mode (268 MHz, no L2)";
        case CPU_MODE_L2_ONLY:    return "Test mode (268 MHz + L2)";
        case CPU_MODE_CLOCK_ONLY: return "Test mode (804 MHz, no L2)";
        default:                  return "New mode (804 MHz + L2)";
    }
}

#endif
