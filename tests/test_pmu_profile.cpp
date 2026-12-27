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

TEST_CASE("pmu probes: one frame in PMU_PROBE_PERIOD runs one, and every probe meets every pair equally") {
    PmuProbes s; memset(&s, 0, sizeof(s));
    static int seen[PMU_PROBES][PMU_PROBE_PAIRS];
    memset(seen, 0, sizeof(seen));
    int windows = 0;
    for (int f = 0; f < PMU_PROBE_PERIOD * PMU_PROBES * PMU_PROBE_PAIRS * 2; f++) {
        if (!pmu_probe_due(&s)) continue;
        int probe = -1, pair = -1;
        pmu_probe_begin(&s, &probe, &pair);
        REQUIRE(probe >= 0); REQUIRE(probe < PMU_PROBES);
        REQUIRE(pair >= 0);  REQUIRE(pair < PMU_PROBE_PAIRS);
        seen[probe][pair]++;
        windows++;
        pmu_probe_end(&s, 100, 1, 2);
    }
    CHECK(windows == PMU_PROBES * PMU_PROBE_PAIRS * 2);
    for (int pr = 0; pr < PMU_PROBES; pr++)
        for (int pa = 0; pa < PMU_PROBE_PAIRS; pa++) CHECK(seen[pr][pa] == 2);
}

TEST_CASE("pmu probes: average, least and most per probe and event, over the windows that counted it") {
    PmuProbes s; memset(&s, 0, sizeof(s));
    const unsigned cycles[3] = { 3000, 2400, 2700 }, first[3] = { 50, 10, 30 };
    int round = 0;
    for (int w = 0; w < PMU_PROBES * PMU_PROBE_PAIRS * 3; w++) {
        int probe, pair;
        pmu_probe_begin(&s, &probe, &pair);
        // probe 1 with pair 0 gets the three values, everything else a constant
        if (probe == 1 && pair == 0) { pmu_probe_end(&s, cycles[round], first[round], 7); round++; }
        else                         pmu_probe_end(&s, 2500, 4, 4);
    }
    REQUIRE(round == 3);
    // the cycles are the probe's, whatever the pair
    CHECK(s.cycles[1].count == 3u * PMU_PROBE_PAIRS);
    CHECK(s.cycles[1].min == 2400);
    CHECK(s.cycles[1].max == 3000);
    CHECK(pmu_probe_stat_avg(&s.cycles[1]) == (3000u + 2400u + 2700u + 2500u * 3u * (PMU_PROBE_PAIRS - 1)) / (3u * PMU_PROBE_PAIRS));
    CHECK(s.events[1][0].count == 3);
    CHECK(pmu_probe_stat_avg(&s.events[1][0]) == 30);
    CHECK(s.events[1][0].min == 10);
    CHECK(s.events[1][0].max == 50);
    CHECK(pmu_probe_stat_avg(&s.events[1][1]) == 7);
    CHECK(s.events[1][2].count == 3);
    CHECK(pmu_probe_stat_avg(&s.events[1][2]) == 4);
    // another probe saw none of it
    CHECK(s.cycles[0].min == 2500);
    CHECK(s.events[0][0].max == 4);
    CHECK(pmu_probe_stat_avg(&s.events[2][PMU_PROBE_EVENTS - 1]) == 4);
}

TEST_CASE("pmu probes: the report lines take turns through the probes, and the switch starts over") {
    PmuProbes s; memset(&s, 0, sizeof(s));
    for (int n = 0; n < PMU_PROBES * 2; n++) CHECK(pmu_probe_report_next(&s) == n % PMU_PROBES);
    for (int f = 0; f < PMU_PROBE_PERIOD * 3; f++)
        if (pmu_probe_due(&s)) { int a, b; pmu_probe_begin(&s, &a, &b); pmu_probe_end(&s, 900, 5, 6); }
    CHECK(s.cycles[0].count == 1);
    pmu_probe_reset(&s);
    CHECK(s.frame == 0);
    CHECK(s.turn == 0);
    CHECK(s.cycles[0].count == 0);
    CHECK(pmu_probe_stat_avg(&s.events[0][0]) == 0);
    CHECK(pmu_probe_report_next(&s) == 0);
}

TEST_CASE("pmu probes: what each forces, and that it cannot fit where it must not") {
    // the sleds: more lines to a set than the 16 KB 4-way cache has ways,
    // for every line executed and, in the jump sled, every line jumped over
    const int sets = 16 * 1024 / 4 / 32, ways = 4;
    CHECK(PMU_SLED_LINES % sets == 0);
    CHECK(PMU_SLED_LINES / sets > ways);
    CHECK((PMU_SLED_LINES / 2) / (sets / 2) > ways);
    CHECK(PMU_SLED_BYTES == 24576);   // the constant in the jump sled's last line
    for (int i = 0; i < PMU_PROBES; i++) {
        const PmuProbeDef *d = &pmuProbes[i];
        CHECK(pmu_probe_forced(d) > 2000u);
        switch (d->run) {
            case PMU_RUN_SPIN: CHECK(pmu_probe_forced(d) == d->a * 8u + 1u); break;
            case PMU_RUN_SEQ:
                CHECK(pmu_probe_forced(d) == d->a * 768u);
                CHECK(d->b >= 1u);                       // the wait counts down to zero
                break;
            case PMU_RUN_JUMP:
                CHECK(pmu_probe_forced(d) == d->a * 384u);
                CHECK(d->b <= 6u); CHECK(d->b % 2u == 0u);   // the line has four exits
                break;
            default: {
                CHECK(d->run == PMU_RUN_WALK);
                CHECK(pmu_probe_forced(d) == d->a * d->c);
                // the last load is inside the buffer
                CHECK((d->a - 1u) * d->b + 4u <= (unsigned)PMU_WALK_BYTES);
                if (d->b == (unsigned)PMU_WALK_PAGE_STEP) {
                    // a MicroTLB probe: a page a load, and no two loads in one set
                    CHECK(d->a <= (unsigned)PMU_WALK_MAX_PAGES);
                    CHECK((d->a - 1u) * 32u < 4096u);
                } else {
                    // the data walk: a line a load, six to a set
                    CHECK(d->b == 32u);
                    CHECK(d->a / (unsigned)sets > (unsigned)ways);
                }
            } break;
        }
    }
    // the events of the probes are the MPCore's numbers of the frame's table
    for (int e = 0; e < PMU_PROBE_EVENTS; e++) {
        bool found = false;
        for (int k = 0; k < PMU_EVENTS; k++)
            if (pmuEvents[k].number == pmuProbeEvents[e].number && strcmp(pmuEvents[k].name, pmuProbeEvents[e].name) == 0) found = true;
        CHECK(found);
    }
}
