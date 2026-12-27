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

TEST_CASE("pmu profile: every event has a turn, no number repeats and none is the instructions'") {
    for (int a = 0; a < PMU_EVENTS; a++) {
        CHECK(pmuEvents[a].number != PMU_EVENT_INSTR);
        for (int b = a + 1; b < PMU_EVENTS; b++)
            CHECK(pmuEvents[a].number != pmuEvents[b].number);
    }
}

TEST_CASE("pmu profile: each kind of window goes through the events on its own turn") {
    PmuProfile p = fresh();
    const unsigned wakes[PMU_WAKERS] = {};
    // two drawn frames, then one skipped: a pattern of period 3 would keep
    // events away from the skipped frames on a shared turn
    int seen[PMU_KINDS][PMU_EVENTS] = {};
    for (int f = 0; f < PMU_EVENTS * 3; f++) {
        const int kind = (f % 3) != 2 ? PMU_KIND_DRAWN : PMU_KIND_SKIPPED;
        seen[kind][pmu_profile_begin(&p, kind)]++;
        pmu_profile_end(&p, 1000, 10, 20, wakes);
    }
    for (int i = 0; i < PMU_EVENTS; i++) {
        CHECK(seen[PMU_KIND_DRAWN][i] == 2);
        CHECK(seen[PMU_KIND_SKIPPED][i] == 1);
    }
}

TEST_CASE("pmu profile: the instructions are averaged over every frame, an event over the frames that counted it") {
    PmuProfile p = fresh();
    const unsigned wakes[PMU_WAKERS] = {};
    for (int f = 0; f < PMU_EVENTS * 2; f++) {
        const int e = pmu_profile_begin(&p, PMU_KIND_DRAWN);
        pmu_profile_end(&p, 5000, 700, 100 * (unsigned)(e + 1), wakes);
    }
    CHECK(p.k[PMU_KIND_DRAWN].frames == (unsigned)PMU_EVENTS * 2);
    CHECK(pmu_profile_cycles_avg(&p, PMU_KIND_DRAWN) == 5000);
    CHECK(pmu_profile_instr_avg(&p, PMU_KIND_DRAWN) == 700);
    for (int e = 0; e < PMU_EVENTS; e++) {
        CHECK(p.k[PMU_KIND_DRAWN].eventFrames[e] == 2);
        CHECK(pmu_profile_event_avg(&p, PMU_KIND_DRAWN, e) == 100u * (unsigned)(e + 1));
    }
    // nothing was counted on a skipped frame
    CHECK(pmu_profile_cycles_avg(&p, PMU_KIND_SKIPPED) == 0);
    CHECK(pmu_profile_instr_avg(&p, PMU_KIND_SKIPPED) == 0);
    CHECK(pmu_profile_event_avg(&p, PMU_KIND_SKIPPED, 0) == 0);
}

TEST_CASE("pmu profile: the averages start again after a report, the turns and the lines go on") {
    PmuProfile p = fresh();
    const unsigned wakes[PMU_WAKERS] = {};
    CHECK(pmu_profile_begin(&p, PMU_KIND_DRAWN) == 0);
    pmu_profile_end(&p, 1000, 1, 2, wakes);
    pmu_profile_window_reset(&p);
    CHECK(p.k[PMU_KIND_DRAWN].frames == 0);
    CHECK(pmu_profile_event_avg(&p, PMU_KIND_DRAWN, 0) == 0);
    CHECK(p.k[PMU_KIND_DRAWN].cyclesByInstr.n == 1);
    CHECK(pmu_profile_begin(&p, PMU_KIND_DRAWN) == 1);
}

TEST_CASE("pmu fit: finds the line through points that are on one, and reads it anywhere") {
    PmuFit f = {};
    // y = 6000 + 0.04 (x - 630000): the core's own 6000 misses at its own
    // 630000 instructions, and 40 more for every 1000 of the others'
    for (unsigned extra = 0; extra <= 200000; extra += 12500)
        pmu_fit_add(&f, 630000 + extra, 6000 + extra / 25);
    CHECK(f.n == 17);
    CHECK(f.xmin == 630000);
    CHECK(f.xmax == 830000);
    CHECK(f.ymin == 6000);
    CHECK(f.ymax == 14000);
    CHECK(pmu_fit_slope(&f) == doctest::Approx(0.04));
    CHECK(pmu_fit_at(&f, f.xmin) == doctest::Approx(6000.0));
    CHECK(pmu_fit_mean_y(&f) == doctest::Approx(10000.0));
    CHECK(pmu_fit_r(&f) == doctest::Approx(1.0));
}

TEST_CASE("pmu fit: scattered points give the line of least squares and a smaller r") {
    PmuFit f = {};
    const unsigned x[] = { 1, 2, 3, 4, 5 }, y[] = { 2, 4, 5, 4, 5 };
    for (int i = 0; i < 5; i++) pmu_fit_add(&f, x[i], y[i]);
    CHECK(pmu_fit_slope(&f) == doctest::Approx(0.6));
    CHECK(pmu_fit_at(&f, 0) == doctest::Approx(2.2));
    CHECK(pmu_fit_r(&f) == doctest::Approx(0.7746).epsilon(0.001));
}

TEST_CASE("pmu fit: a falling line has a negative slope and r") {
    PmuFit f = {};
    for (unsigned i = 0; i < 10; i++) pmu_fit_add(&f, 100 + i, 500 - 3 * i);
    CHECK(pmu_fit_slope(&f) == doctest::Approx(-3.0));
    CHECK(pmu_fit_r(&f) == doctest::Approx(-1.0));
}

TEST_CASE("pmu fit: with no points, one point or an x that never changed there is no line, only the average") {
    PmuFit f = {};
    CHECK(pmu_fit_slope(&f) == 0.0);
    CHECK(pmu_fit_mean_y(&f) == 0.0);
    CHECK(pmu_fit_r(&f) == 0.0);
    pmu_fit_add(&f, 350091, 7);
    CHECK(pmu_fit_slope(&f) == 0.0);
    CHECK(pmu_fit_at(&f, 999999) == doctest::Approx(7.0));
    pmu_fit_add(&f, 350091, 9);
    pmu_fit_add(&f, 350091, 11);
    CHECK(pmu_fit_slope(&f) == 0.0);
    CHECK(pmu_fit_r(&f) == 0.0);
    CHECK(pmu_fit_at(&f, 0) == doctest::Approx(9.0));
}

TEST_CASE("pmu fit: numbers the size of a frame's keep their digits over a long session") {
    PmuFit f = {};
    // 20000 frames around 750000 instructions and 2.1 million cycles,
    // 4.5 cycles for each instruction of the others'
    for (unsigned i = 0; i < 20000; i++) {
        const unsigned extra = (i * 7919u) % 120000u;
        pmu_fit_add(&f, 630000 + extra, 1500000 + extra * 9 / 2);
    }
    CHECK(pmu_fit_slope(&f) == doctest::Approx(4.5).epsilon(0.0001));
    CHECK(pmu_fit_at(&f, 630000) == doctest::Approx(1500000.0).epsilon(0.0001));
}

TEST_CASE("pmu profile: a window feeds the three kinds of line") {
    PmuProfile p = fresh();
    // the event grows by 1 for every 50 instructions more; the ndsp thread
    // brings 4000 instructions a wake, the other waker never wakes
    for (int f = 0; f < PMU_EVENTS * 4; f++) {
        const unsigned woke = (unsigned)(f / PMU_EVENTS);      // 0..3, the same for every event
        const unsigned wakes[PMU_WAKERS] = { woke, 0 };
        const unsigned instr = 600000 + 4000 * woke;
        pmu_profile_begin(&p, PMU_KIND_DRAWN);
        pmu_profile_end(&p, 2000000 + 5 * (instr - 600000), instr, 1000 + (instr - 600000) / 50, wakes);
    }
    const PmuKind *k = &p.k[PMU_KIND_DRAWN];
    CHECK(k->cyclesByInstr.n == (unsigned)PMU_EVENTS * 4);
    CHECK(pmu_fit_slope(&k->cyclesByInstr) == doctest::Approx(5.0));
    for (int e = 0; e < PMU_EVENTS; e++) {
        CHECK(k->eventByInstr[e].n == 4);
        CHECK(pmu_fit_slope(&k->eventByInstr[e]) == doctest::Approx(0.02));
        CHECK(pmu_fit_at(&k->eventByInstr[e], k->cyclesByInstr.xmin) == doctest::Approx(1000.0));
    }
    CHECK(pmu_fit_slope(&k->instrByWake[PMU_WAKER_NDSP]) == doctest::Approx(4000.0));
    CHECK(pmu_fit_at(&k->instrByWake[PMU_WAKER_NDSP], 0) == doctest::Approx(600000.0));
    CHECK(pmu_fit_slope(&k->instrByWake[PMU_WAKER_P3D]) == 0.0);
    CHECK(p.k[PMU_KIND_SKIPPED].cyclesByInstr.n == 0);
}

TEST_CASE("pmu profile: the lines are due after their frames, restart for the core and go on for the spin") {
    PmuProfile p = fresh();
    const unsigned wakes[PMU_WAKERS] = {};
    for (int f = 0; f < PMU_FIT_FRAMES; f++) {
        CHECK(!pmu_profile_fit_due(&p));
        if (pmu_spin_due(&p)) {
            pmu_profile_begin(&p, PMU_KIND_SPIN);
            pmu_profile_end(&p, 350000, 350091, 3, wakes);
        }
        pmu_profile_begin(&p, (f % 10) ? PMU_KIND_DRAWN : PMU_KIND_SKIPPED);
        pmu_profile_end(&p, 2000000, 700000, 5, wakes);
    }
    CHECK(pmu_profile_fit_due(&p));
    const unsigned spins = PMU_FIT_FRAMES / PMU_SPIN_PERIOD;
    CHECK(p.k[PMU_KIND_SPIN].cyclesByInstr.n == spins);
    CHECK(p.k[PMU_KIND_DRAWN].cyclesByInstr.n + p.k[PMU_KIND_SKIPPED].cyclesByInstr.n == (unsigned)PMU_FIT_FRAMES);
    pmu_profile_fit_reset(&p);
    CHECK(!pmu_profile_fit_due(&p));
    CHECK(p.k[PMU_KIND_DRAWN].cyclesByInstr.n == 0);
    CHECK(p.k[PMU_KIND_DRAWN].eventByInstr[0].n == 0);
    CHECK(p.k[PMU_KIND_DRAWN].instrByWake[0].n == 0);
    CHECK(p.k[PMU_KIND_SKIPPED].cyclesByInstr.n == 0);
    CHECK(p.k[PMU_KIND_SPIN].cyclesByInstr.n == spins);
    // the switch going on again forgets the spin too
    pmu_profile_reset(&p);
    CHECK(p.k[PMU_KIND_SPIN].cyclesByInstr.n == 0);
    CHECK(p.turn[PMU_KIND_DRAWN] == 0);
}

TEST_CASE("pmu profile: the spin runs once every period, and its own instructions fit a counter") {
    PmuProfile p = fresh();
    int ran = 0;
    for (int f = 0; f < PMU_SPIN_PERIOD * 5; f++) ran += pmu_spin_due(&p) ? 1 : 0;
    CHECK(ran == 5);
    CHECK((unsigned long long)PMU_SPIN_TURNS * 8 + 1 < 0xffffffffull);
}

TEST_CASE("pmu text: the averages' line names the kind, the instructions and each event counted") {
    PmuProfile p = fresh();
    const unsigned wakes[PMU_WAKERS] = {};
    char line[PMU_LINE];
    CHECK(pmu_text_averages(&p, PMU_KIND_DRAWN, line, sizeof(line)) == 0);
    for (int f = 0; f < PMU_EVENTS; f++) {
        const int e = pmu_profile_begin(&p, PMU_KIND_DRAWN);
        pmu_profile_end(&p, 2000000, 750000, 11000 + (unsigned)e, wakes);
    }
    const int n = pmu_text_averages(&p, PMU_KIND_DRAWN, line, sizeof(line));
    CHECK(n == (int)strlen(line));
    CHECK(strstr(line, "[perf][pmu] drawn frames=10 per frame: cycles=2000000 instr[08]=750000 | imiss[00]=11000 ") == line);
    CHECK((strstr(line, " folded[09]=11009") != NULL));
    CHECK(pmu_text_averages(&p, PMU_KIND_SKIPPED, line, sizeof(line)) == 0);
}

TEST_CASE("pmu text: a kind's lines give what is the core's own and what the others add") {
    PmuProfile p = fresh();
    const int cores[PMU_WAKERS] = { 0, -1 };
    char line[PMU_LINE];
    int e = 0;
    CHECK(pmu_text_fit_head(&p, PMU_KIND_DRAWN, cores, line, sizeof(line)) == 0);
    CHECK(pmu_text_fit_events(&p, PMU_KIND_DRAWN, &e, line, sizeof(line)) == 0);
    for (int f = 0; f < PMU_EVENTS * 4; f++) {
        const unsigned woke = (unsigned)(f / PMU_EVENTS);
        const unsigned wakes[PMU_WAKERS] = { woke, 0 };
        const unsigned extra = 4000 * woke;
        pmu_profile_begin(&p, PMU_KIND_DRAWN);
        pmu_profile_end(&p, 2000000 + 5 * extra, 600000 + extra, 1000 + extra / 50, wakes);
    }
    const int head = pmu_text_fit_head(&p, PMU_KIND_DRAWN, cores, line, sizeof(line));
    CHECK(head == (int)strlen(line));
    CHECK(strcmp(line, "[perf][pmu] fit drawn n=40 instr=606000/600000/612000 cycles=2030000/2000000/2060000 own=2000000 +5.00 per instr r=1.00"
                       " | ndsp (core 0) wakes=1.50/0/3 instr each=4000 r=1.00 | p3d (core -1) wakes=0.00/0/0 instr each=0 r=0.00") == 0);
    e = 0;
    int lines = 0, events = 0;
    while (pmu_text_fit_events(&p, PMU_KIND_DRAWN, &e, line, sizeof(line))) {
        if (!lines)
            CHECK(strstr(line, "[perf][pmu] fit drawn | imiss[00] n=4 1120/1000/1240 own=1000 +20.0 per 1000 instr r=1.00 | ifetch_stall_cyc[01] n=4 ") == line);
        for (const char *at = line; (at = strstr(at, " own=")) != NULL; at++) events++;
        CHECK(strlen(line) < (size_t)PMU_LINE - 1);
        lines++;
    }
    CHECK(events == PMU_EVENTS);
    CHECK(lines == (PMU_EVENTS + PMU_FIT_EVENTS_A_LINE - 1) / PMU_FIT_EVENTS_A_LINE);
    CHECK(e == PMU_EVENTS);
}

TEST_CASE("pmu text: the longest numbers a console can give still fit a line, and a short buffer is not overrun") {
    PmuProfile p = fresh();
    const int cores[PMU_WAKERS] = { 2, 0 };
    for (int f = 0; f < PMU_EVENTS * 3; f++) {
        const unsigned wakes[PMU_WAKERS] = { 4000000000u - (unsigned)f, 3999999999u - (unsigned)f * 7 };
        pmu_profile_begin(&p, PMU_KIND_SKIPPED);
        pmu_profile_end(&p, 4294967295u - (unsigned)f, 4294967290u - (unsigned)f * 3, 4294967200u - (unsigned)f * 11, wakes);
    }
    char line[PMU_LINE];
    CHECK(pmu_text_averages(&p, PMU_KIND_SKIPPED, line, sizeof(line)) < PMU_LINE - 1);
    CHECK(pmu_text_fit_head(&p, PMU_KIND_SKIPPED, cores, line, sizeof(line)) < PMU_LINE - 1);
    for (int e = 0; pmu_text_fit_events(&p, PMU_KIND_SKIPPED, &e, line, sizeof(line)); )
        CHECK(strlen(line) < (size_t)PMU_LINE - 1);
    char tiny[40];
    memset(tiny, 'x', sizeof(tiny));
    const int n = pmu_text_fit_head(&p, PMU_KIND_SKIPPED, cores, tiny, 32);
    CHECK(n == 31);
    CHECK(strlen(tiny) == 31);
    CHECK(tiny[32] == 'x');
    int e = 0;
    CHECK(pmu_text_fit_events(&p, PMU_KIND_SKIPPED, &e, tiny, 32) == 31);
    CHECK(tiny[32] == 'x');
    CHECK(pmu_text_averages(&p, PMU_KIND_SKIPPED, tiny, 32) == 31);
    CHECK(tiny[32] == 'x');
}
