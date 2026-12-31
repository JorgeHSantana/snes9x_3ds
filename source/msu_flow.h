#ifndef MSU_FLOW_H
#define MSU_FLOW_H

// What the MSU-1 channel was fed, fill after fill. Jorge, 2026-12-31: back
// from a save with the track in the middle, the music took 10 to 15 s to
// start, and no line of the log said when the first PCM reached the
// channel or what the fills before it were doing.
//
// A change is told once the new state has held for MSU_FLOW_HOLD_MS, so
// the few ms the mixer is drained around a rewind capture, or an underrun
// flapping between empty and flowing, write nothing. Pure logic,
// host-tested.

enum {
    MSU_FLOW_NONE = 0,   // no fill yet
    MSU_FLOW_DRAIN,      // the mixer is drained: nothing is queued
    MSU_FLOW_STOPPED,    // the game's play bit is off: silence
    MSU_FLOW_FROZEN,     // menu or sleep: silence, the position held
    MSU_FLOW_EMPTY,      // playing, and the read gave no PCM: silence
    MSU_FLOW_FLOWING,    // PCM reached the channel
    MSU_FLOW_STATES
};

#define MSU_FLOW_HOLD_MS 500

struct MsuFlow {
    int state;                            // the last fill's
    unsigned long long sinceMs;           // when it began
    int reported;                         // the one the last line told
    unsigned long long reportedSinceMs;   // when that one began
};

static inline const char *msu_flow_name(int state)
{
    switch (state) {
    case MSU_FLOW_DRAIN:   return "mixer drained";
    case MSU_FLOW_STOPPED: return "track stopped";
    case MSU_FLOW_FROZEN:  return "frozen (menu or sleep)";
    case MSU_FLOW_EMPTY:   return "playing with no PCM";
    case MSU_FLOW_FLOWING: return "PCM flowing";
    default:               return "nothing yet";
    }
}

// One fill. True when a line is due: *was is the state the last line told
// and *heldMs how long it lasted, up to the start of the one that holds now.
static inline bool msu_flow_note(MsuFlow *f, int state, unsigned long long nowMs, int *was, unsigned long long *heldMs)
{
    if (state != f->state) {
        f->state = state;
        f->sinceMs = nowMs;
    }
    if (f->state == f->reported || nowMs - f->sinceMs < MSU_FLOW_HOLD_MS)
        return false;
    *was = f->reported;
    *heldMs = f->sinceMs - f->reportedSinceMs;
    f->reported = f->state;
    f->reportedSinceMs = f->sinceMs;
    return true;
}

// The read-ahead thread asks to sleep 8 or 50 ms a tick. True when a tick
// started late enough, or the one before it ran long enough, to leave the
// ring dry (it holds about 2 s).
#define MSU_TICK_LATE_MS 500

static inline bool msu_tick_late(unsigned long long asleepMs, unsigned long long insideMs)
{
    return asleepMs >= MSU_TICK_LATE_MS || insideMs >= MSU_TICK_LATE_MS;
}

#endif
