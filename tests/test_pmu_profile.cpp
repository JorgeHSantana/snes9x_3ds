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
