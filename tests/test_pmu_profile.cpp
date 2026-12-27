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
    // the planes go on too, and the next report is the other P3D mode's
    CHECK(p.k[PMU_KIND_DRAWN].cyclesByWakes[PMU_P3D_THREAD].n + p.k[PMU_KIND_SKIPPED].cyclesByWakes[PMU_P3D_THREAD].n == (unsigned)PMU_FIT_FRAMES);
    CHECK(pmu_profile_p3d_mode(&p) == PMU_P3D_CALLBACK);
    // the switch going on again forgets the spin too
    pmu_profile_reset(&p);
    CHECK(p.k[PMU_KIND_SPIN].cyclesByInstr.n == 0);
    CHECK(p.turn[PMU_KIND_DRAWN] == 0);
    CHECK(p.k[PMU_KIND_DRAWN].cyclesByWakes[PMU_P3D_THREAD].n == 0);
    CHECK(pmu_profile_p3d_mode(&p) == PMU_P3D_THREAD);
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
    const int cores[PMU_WAKERS] = { 0, -1, 0 };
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
    CHECK(strcmp(line, "[perf][pmu] fit drawn p3d by thread n=40 instr=606000/600000/612000 cycles=2030000/2000000/2060000 own=2000000 +5.00 per instr r=1.00"
                       " | ndsp (core 0) wakes=1.50/0/3 instr each=4000 r=1.00 | p3d (core -1) wakes=0.00/0/0 instr each=0 r=0.00"
                       " | gsp (core 0) wakes=0.00/0/0 instr each=0 r=0.00") == 0);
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
    const int cores[PMU_WAKERS] = { 2, 0, 1 };
    for (int f = 0; f < PMU_EVENTS * 3; f++) {
        const unsigned wakes[PMU_WAKERS] = { 4000000000u - (unsigned)f, 3999999999u - (unsigned)f * 7, 3999999998u - (unsigned)(f * f) };
        pmu_profile_begin(&p, PMU_KIND_SKIPPED);
        pmu_profile_end(&p, 4294967295u - (unsigned)f, 4294967290u - (unsigned)f * 3, 4294967200u - (unsigned)f * 11, wakes);
    }
    char line[PMU_LINE];
    CHECK(pmu_text_averages(&p, PMU_KIND_SKIPPED, line, sizeof(line)) < PMU_LINE - 1);
    CHECK(pmu_text_fit_head(&p, PMU_KIND_SKIPPED, cores, line, sizeof(line)) < PMU_LINE - 1);
    for (int e = 0; pmu_text_fit_events(&p, PMU_KIND_SKIPPED, &e, line, sizeof(line)); )
        CHECK(strlen(line) < (size_t)PMU_LINE - 1);
    for (int i = 0; pmu_text_wakes(&p, PMU_KIND_SKIPPED, PMU_P3D_THREAD, &i, line, sizeof(line)); )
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
    int i = 0;
    CHECK(pmu_text_wakes(&p, PMU_KIND_SKIPPED, PMU_P3D_THREAD, &i, tiny, 32) == 31);
    CHECK(tiny[32] == 'x');
}

// ---- the planes: an event against each waker's wakes ----------------------

namespace {
// frames whose wakes go through every combination of 0..2, 0..3 and 0..1
void combos(PmuWakeFit *f, double none, double ndsp, double p3d, double gsp, int noise) {
    int n = 0;
    for (unsigned a = 0; a < 3; a++)
        for (unsigned b = 0; b < 4; b++)
            for (unsigned c = 0; c < 2; c++, n++) {
                const unsigned wakes[PMU_WAKERS] = { a, b, c };
                const int wobble = noise ? ((n * 7919) % (2 * noise + 1)) - noise : 0;
                pmu_wake_fit_add(f, wakes, (unsigned)(none + ndsp * a + p3d * b + gsp * c + wobble));
            }
}
}

TEST_CASE("pmu wake fit: finds what each waker's wake adds and what a frame with none counts") {
    PmuWakeFit f = {};
    combos(&f, 5000, 800, 300, 120, 0);
    double none, each[PMU_WAKERS], explained;
    bool used[PMU_WAKERS];
    REQUIRE(pmu_wake_fit_solve(&f, &none, each, used, &explained));
    CHECK(none == doctest::Approx(5000.0));
    CHECK(each[PMU_WAKER_NDSP] == doctest::Approx(800.0));
    CHECK(each[PMU_WAKER_P3D] == doctest::Approx(300.0));
    CHECK(each[PMU_WAKER_GSP] == doctest::Approx(120.0));
    CHECK(used[PMU_WAKER_NDSP]);
    CHECK(used[PMU_WAKER_P3D]);
    CHECK(used[PMU_WAKER_GSP]);
    CHECK(explained == doctest::Approx(1.0));
    CHECK(pmu_wake_fit_mean(&f) == doctest::Approx(5000.0 + 800 * 1.0 + 300 * 1.5 + 120 * 0.5));
}

TEST_CASE("pmu wake fit: scatter leaves the answer near and explains less than all") {
    PmuWakeFit f = {};
    for (int round = 0; round < 20; round++) combos(&f, 9000 + round, 1200, 900, 0, 400);
    double none, each[PMU_WAKERS], explained;
    bool used[PMU_WAKERS];
    REQUIRE(pmu_wake_fit_solve(&f, &none, each, used, &explained));
    CHECK(none == doctest::Approx(9000.0).epsilon(0.03));
    CHECK(each[PMU_WAKER_NDSP] == doctest::Approx(1200.0).epsilon(0.1));
    CHECK(each[PMU_WAKER_P3D] == doctest::Approx(900.0).epsilon(0.1));
    CHECK(each[PMU_WAKER_GSP] == doctest::Approx(0.0).scale(1000).epsilon(0.1));
    CHECK(explained > 0.8);
    CHECK(explained < 1.0);
}

TEST_CASE("pmu wake fit: a waker whose count never changed is left out and stays inside the frame with none") {
    PmuWakeFit f = {};
    for (unsigned a = 0; a < 3; a++)
        for (unsigned b = 0; b < 4; b++) {
            const unsigned wakes[PMU_WAKERS] = { a, b, 3 };       // three gsp wakes in every frame
            pmu_wake_fit_add(&f, wakes, 5000 + 800 * a + 300 * b + 100 * 3);
        }
    double none, each[PMU_WAKERS], explained;
    bool used[PMU_WAKERS];
    REQUIRE(pmu_wake_fit_solve(&f, &none, each, used, &explained));
    CHECK(!used[PMU_WAKER_GSP]);
    CHECK(each[PMU_WAKER_GSP] == 0.0);
    CHECK(none == doctest::Approx(5300.0));
    CHECK(each[PMU_WAKER_NDSP] == doctest::Approx(800.0));
    CHECK(each[PMU_WAKER_P3D] == doctest::Approx(300.0));
}

TEST_CASE("pmu wake fit: too few frames, or two wakers that always came together, give only the average") {
    PmuWakeFit f = {};
    double none, each[PMU_WAKERS], explained;
    bool used[PMU_WAKERS];
    CHECK(!pmu_wake_fit_solve(&f, &none, each, used, &explained));
    CHECK(none == 0.0);
    for (unsigned a = 0; a < PMU_WAKERS + 1; a++) {
        const unsigned wakes[PMU_WAKERS] = { a, 0, 0 };
        pmu_wake_fit_add(&f, wakes, 1000 + 10 * a);
    }
    CHECK(!pmu_wake_fit_solve(&f, &none, each, used, &explained));      // one frame short
    CHECK(none == doctest::Approx(1015.0));
    PmuWakeFit g = {};
    for (unsigned a = 0; a < 12; a++) {
        const unsigned wakes[PMU_WAKERS] = { a % 3, 2 * (a % 3), a % 2 };  // p3d is always twice ndsp
        pmu_wake_fit_add(&g, wakes, 1000 + 100 * (a % 3) + 7 * (a % 2));
    }
    CHECK(!pmu_wake_fit_solve(&g, &none, each, used, &explained));
    CHECK(none == doctest::Approx(pmu_wake_fit_mean(&g)));
    CHECK(each[PMU_WAKER_NDSP] == 0.0);
}

TEST_CASE("pmu wake fit: numbers the size of a frame's keep their digits over a long session") {
    PmuWakeFit f = {};
    for (int round = 0; round < 3000; round++) combos(&f, 2000000, 60000, 25000, 9000, 0);
    double none, each[PMU_WAKERS], explained;
    bool used[PMU_WAKERS];
    REQUIRE(pmu_wake_fit_solve(&f, &none, each, used, &explained));
    CHECK(none == doctest::Approx(2000000.0).epsilon(1e-6));
    CHECK(each[PMU_WAKER_NDSP] == doctest::Approx(60000.0).epsilon(1e-6));
    CHECK(each[PMU_WAKER_P3D] == doctest::Approx(25000.0).epsilon(1e-6));
    CHECK(each[PMU_WAKER_GSP] == doctest::Approx(9000.0).epsilon(1e-6));
}

TEST_CASE("pmu profile: the P3D stamp changes hands at every report of the lines, and each mode keeps its planes") {
    PmuProfile p = fresh();
    CHECK(pmu_profile_p3d_mode(&p) == PMU_P3D_THREAD);
    // with the thread a P3D wake brings 900 misses, with the callback 400
    for (int period = 0; period < 4; period++) {
        const int mode = pmu_profile_p3d_mode(&p);
        CHECK(mode == (period % 2 ? PMU_P3D_CALLBACK : PMU_P3D_THREAD));
        for (int f = 0; f < PMU_EVENTS * 24; f++) {
            const unsigned wakes[PMU_WAKERS] = { (unsigned)(f / PMU_EVENTS) % 3, (unsigned)(f / PMU_EVENTS / 3) % 4, (unsigned)(f / PMU_EVENTS / 12) };
            const unsigned cost = (mode == PMU_P3D_THREAD ? 900u : 400u) * wakes[PMU_WAKER_P3D] + 700u * wakes[PMU_WAKER_NDSP];
            pmu_profile_begin(&p, PMU_KIND_DRAWN);
            pmu_profile_end(&p, 2000000 + 40 * cost, 600000 + 9 * cost, 5000 + cost, wakes);
        }
        pmu_profile_fit_reset(&p);
    }
    double none, each[PMU_WAKERS], explained;
    bool used[PMU_WAKERS];
    const PmuKind *k = &p.k[PMU_KIND_DRAWN];
    for (int e = 0; e < PMU_EVENTS; e++) {
        CHECK(k->eventByWakes[PMU_P3D_THREAD][e].n == 48);       // both of its periods
        REQUIRE(pmu_wake_fit_solve(&k->eventByWakes[PMU_P3D_THREAD][e], &none, each, used, &explained));
        CHECK(none == doctest::Approx(5000.0));
        CHECK(each[PMU_WAKER_P3D] == doctest::Approx(900.0));
        CHECK(each[PMU_WAKER_NDSP] == doctest::Approx(700.0));
        CHECK(each[PMU_WAKER_GSP] == doctest::Approx(0.0).scale(1000));
        REQUIRE(pmu_wake_fit_solve(&k->eventByWakes[PMU_P3D_CALLBACK][e], &none, each, used, &explained));
        CHECK(each[PMU_WAKER_P3D] == doctest::Approx(400.0));
    }
    CHECK(k->cyclesByWakes[PMU_P3D_CALLBACK].n == (unsigned)PMU_EVENTS * 48);
    REQUIRE(pmu_wake_fit_solve(&k->instrByWakes[PMU_P3D_CALLBACK], &none, each, used, &explained));
    CHECK(none == doctest::Approx(600000.0));
    CHECK(each[PMU_WAKER_P3D] == doctest::Approx(3600.0));
    CHECK(p.k[PMU_KIND_SPIN].cyclesByWakes[PMU_P3D_THREAD].n == 0);
}

TEST_CASE("pmu text: a mode's planes give the frame with no wake and what each waker's wake adds") {
    PmuProfile p = fresh();
    char line[PMU_LINE];
    int i = 0;
    CHECK(pmu_text_wakes(&p, PMU_KIND_DRAWN, PMU_P3D_THREAD, &i, line, sizeof(line)) == 0);
    // ndsp 0..2 and p3d 0..3 in every combination; gsp once in every frame
    for (int f = 0; f < PMU_EVENTS * 12; f++) {
        const unsigned wakes[PMU_WAKERS] = { (unsigned)(f / PMU_EVENTS) % 3, (unsigned)(f / PMU_EVENTS / 3), 1 };
        const unsigned cost = 700 * wakes[PMU_WAKER_NDSP] + 900 * wakes[PMU_WAKER_P3D];
        pmu_profile_begin(&p, PMU_KIND_DRAWN);
        pmu_profile_end(&p, 2000000 + 40 * cost, 600000 + 9 * cost, 5000 + cost, wakes);
    }
    i = 0;
    const int n = pmu_text_wakes(&p, PMU_KIND_DRAWN, PMU_P3D_THREAD, &i, line, sizeof(line));
    CHECK(n == (int)strlen(line));
    CHECK(i == 2);
    CHECK(strcmp(line, "[perf][pmu] wakes drawn p3d by thread | cycles n=120 avg=2082000 none=2000000 ndsp +28000 p3d +36000 explains=1.00"
                       " | instr n=120 avg=618450 none=600000 ndsp +6300 p3d +8100 explains=1.00") == 0);
    int lines = 1, items = 2;
    while (pmu_text_wakes(&p, PMU_KIND_DRAWN, PMU_P3D_THREAD, &i, line, sizeof(line))) {
        if (lines == 1)
            CHECK(strstr(line, "[perf][pmu] wakes drawn p3d by thread | imiss[00] n=12 avg=7050 none=5000 ndsp +700 p3d +900 explains=1.00 | ifetch_stall_cyc[01] n=12 ") == line);
        for (const char *at = line; (at = strstr(at, " n=")) != NULL; at++) items++;
        lines++;
    }
    CHECK(items == PMU_EVENTS + 2);
    CHECK(lines == (PMU_EVENTS + 2 + PMU_WAKE_ITEMS_A_LINE - 1) / PMU_WAKE_ITEMS_A_LINE);
    // the other mode has no frame yet
    i = 0;
    CHECK(pmu_text_wakes(&p, PMU_KIND_DRAWN, PMU_P3D_CALLBACK, &i, line, sizeof(line)) == 0);
    // a single frame: the average alone
    PmuProfile q = fresh();
    const unsigned wakes[PMU_WAKERS] = { 1, 4, 2 };
    pmu_profile_begin(&q, PMU_KIND_SKIPPED);
    pmu_profile_end(&q, 1500000, 470000, 9000, wakes);
    i = 0;
    REQUIRE(pmu_text_wakes(&q, PMU_KIND_SKIPPED, PMU_P3D_THREAD, &i, line, sizeof(line)) > 0);
    CHECK(strcmp(line, "[perf][pmu] wakes skipped p3d by thread | cycles n=1 avg=1500000 | instr n=1 avg=470000") == 0);
}
