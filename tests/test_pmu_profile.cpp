#include "doctest.h"
#include <string.h>
#include "pmu_profile.h"

namespace {
PmuProfile fresh() { PmuProfile p; memset(&p, 0, sizeof(p)); return p; }
}

TEST_CASE("pmu profile: the control value chooses both events, resets and enables, interrupts off") {
    const unsigned v = pmu_control_value(0x0B, 0x10);
    CHECK(((v >> 20) & 0xff) == 0x0B);
    CHECK(((v >> 12) & 0xff) == 0x10);
    CHECK((v & 0x1) == 0x1);          // enabled
    CHECK((v & 0x6) == 0x6);          // event counters and cycle counter zeroed
    CHECK((v & 0x8) == 0);            // the cycle counter counts every cycle
    CHECK((v & 0x70) == 0);           // no interrupt on overflow
    CHECK((v & 0x700) == 0x700);      // overflow flags cleared
    CHECK((v >> 28) == 0);
}

TEST_CASE("pmu profile: every event has a turn, and no number repeats") {
    for (int a = 0; a < PMU_EVENTS; a++)
        for (int b = a + 1; b < PMU_EVENTS; b++)
            CHECK(pmuEvents[a].number != pmuEvents[b].number);
}

TEST_CASE("pmu profile: each kind of frame goes through the pairs on its own turn") {
    PmuProfile p = fresh();
    // two drawn frames, then one skipped: a pattern of period 3 would keep
    // half the pairs away from the skipped frames on a shared turn
    int seen[PMU_KINDS][PMU_PAIRS] = {};
    for (int f = 0; f < PMU_PAIRS * 3; f++) {
        const bool drawn = (f % 3) != 2;
        const int pair = pmu_profile_begin(&p, drawn);
        seen[drawn ? PMU_KIND_DRAWN : PMU_KIND_SKIPPED][pair]++;
        pmu_profile_end(&p, 1000, 10, 20);
    }
    for (int i = 0; i < PMU_PAIRS; i++) {
        CHECK(seen[PMU_KIND_DRAWN][i] == 2);
        CHECK(seen[PMU_KIND_SKIPPED][i] == 1);
    }
}

TEST_CASE("pmu profile: an event's average is over the frames that counted it") {
    PmuProfile p = fresh();
    for (int f = 0; f < PMU_PAIRS * 2; f++) {
        const int pair = pmu_profile_begin(&p, true);
        pmu_profile_end(&p, 5000, 100 * (unsigned)(pair + 1), 7);
    }
    CHECK(p.frames[PMU_KIND_DRAWN] == (unsigned)PMU_PAIRS * 2);
    CHECK(pmu_profile_cycles_avg(&p, PMU_KIND_DRAWN) == 5000);
    for (int pair = 0; pair < PMU_PAIRS; pair++) {
        CHECK(p.eventFrames[PMU_KIND_DRAWN][pair * 2] == 2);
        CHECK(pmu_profile_event_avg(&p, PMU_KIND_DRAWN, pair * 2) == 100u * (unsigned)(pair + 1));
        CHECK(pmu_profile_event_avg(&p, PMU_KIND_DRAWN, pair * 2 + 1) == 7);
    }
    // nothing was counted on a skipped frame
    CHECK(pmu_profile_cycles_avg(&p, PMU_KIND_SKIPPED) == 0);
    CHECK(pmu_profile_event_avg(&p, PMU_KIND_SKIPPED, 0) == 0);
}

TEST_CASE("pmu profile: the window reset keeps the turns") {
    PmuProfile p = fresh();
    CHECK(pmu_profile_begin(&p, true) == 0);
    pmu_profile_end(&p, 1, 2, 3);
    pmu_profile_window_reset(&p);
    CHECK(p.frames[PMU_KIND_DRAWN] == 0);
    CHECK(pmu_profile_event_avg(&p, PMU_KIND_DRAWN, 0) == 0);
    CHECK(pmu_profile_begin(&p, true) == 1);   // the next pair, not the first again
}

TEST_CASE("pmu spin: one frame in PMU_SPIN_PERIOD spins, and the pairs take turns") {
    PmuSpin s; memset(&s, 0, sizeof(s));
    int spins = 0, seen[PMU_SPIN_PAIRS] = {};
    for (int f = 0; f < PMU_SPIN_PERIOD * PMU_SPIN_PAIRS * 3; f++) {
        if (!pmu_spin_due(&s)) continue;
        spins++;
        seen[pmu_spin_begin(&s)]++;
        pmu_spin_end(&s, 100, 1, 2, 50);
    }
    CHECK(spins == PMU_SPIN_PAIRS * 3);
    for (int i = 0; i < PMU_SPIN_PAIRS; i++) CHECK(seen[i] == 3);
}

TEST_CASE("pmu spin: average, least and most of each event over the windows that counted it") {
    PmuSpin s; memset(&s, 0, sizeof(s));
    const unsigned cycles[3] = { 3000, 2400, 2700 }, first[3] = { 50, 10, 30 };
    for (int w = 0; w < 3 * PMU_SPIN_PAIRS; w++) {
        const int pair = pmu_spin_begin(&s);
        // pair 0 gets the three values, the others a constant
        if (pair == 0) pmu_spin_end(&s, cycles[w / PMU_SPIN_PAIRS], first[w / PMU_SPIN_PAIRS], 7, 900 + 100u * (unsigned)w);
        else           pmu_spin_end(&s, 2500, 4, 4, 1500);
    }
    CHECK(s.windows == 3u * PMU_SPIN_PAIRS);
    CHECK(s.minCycles == 2400);
    CHECK(s.minLongCycles == 900);
    CHECK(pmu_spin_long_cycles_avg(&s) == (900u + 1100u + 1300u + 1500u * 3u * (PMU_SPIN_PAIRS - 1)) / (3u * PMU_SPIN_PAIRS));
    CHECK(s.count[0] == 3);
    CHECK(pmu_spin_event_avg(&s, 0) == 30);
    CHECK(s.min[0] == 10);
    CHECK(s.max[0] == 50);
    CHECK(pmu_spin_event_avg(&s, 1) == 7);
    CHECK(s.min[1] == 7);
    CHECK(s.max[1] == 7);
    CHECK(pmu_spin_event_avg(&s, 2) == 4);
}

TEST_CASE("pmu spin: a report empties the window and keeps the turns") {
    PmuSpin s; memset(&s, 0, sizeof(s));
    for (int f = 0; f < PMU_SPIN_PERIOD; f++)
        if (pmu_spin_due(&s)) { pmu_spin_begin(&s); pmu_spin_end(&s, 900, 5, 6, 700); }
    CHECK(s.windows == 1);
    pmu_spin_window_reset(&s);
    CHECK(s.windows == 0);
    CHECK(pmu_spin_cycles_avg(&s) == 0);
    CHECK(pmu_spin_long_cycles_avg(&s) == 0);
    CHECK(pmu_spin_event_avg(&s, 0) == 0);
    CHECK(s.frame == (unsigned)PMU_SPIN_PERIOD);
    // the next window is the other pair's, and its least is its own
    for (int f = 0; f < PMU_SPIN_PERIOD; f++)
        if (pmu_spin_due(&s)) { CHECK(pmu_spin_begin(&s) == 1 % PMU_SPIN_PAIRS); pmu_spin_end(&s, 1200, 8, 9, 800); }
    CHECK(s.minCycles == 1200);
    CHECK(s.minLongCycles == 800);
    CHECK(s.min[2 % PMU_SPIN_EVENTS] == 8);
}

TEST_CASE("pmu spin: the loop's own instructions are two an iteration and the return") {
    CHECK(PMU_SPIN_OWN_INSTR == PMU_SPIN_ITERATIONS * 2u + 1u);
    // the long loop: the same instructions, a quarter of the branches
    CHECK(PMU_SPIN_LONG_ITERATIONS * 8u == PMU_SPIN_ITERATIONS * 2u);
}
