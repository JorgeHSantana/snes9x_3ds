#include "doctest.h"
#include "msu_flow.h"

static bool note(MsuFlow& f, int state, unsigned long long now, int* was = nullptr, unsigned long long* held = nullptr)
{
    int w = -1;
    unsigned long long h = 0;
    const bool due = msu_flow_note(&f, state, now, &w, &h);
    if (was != nullptr) { *was = w; }
    if (held != nullptr) { *held = h; }
    return due;
}

TEST_CASE("msu flow: a state is told once it has held, with how long the one before lasted")
{
    MsuFlow f = {};
    int was = -1;
    unsigned long long held = 0;
    CHECK_FALSE(note(f, MSU_FLOW_EMPTY, 1000));
    CHECK_FALSE(note(f, MSU_FLOW_EMPTY, 1499));
    CHECK(note(f, MSU_FLOW_EMPTY, 1500, &was, &held));
    CHECK(was == MSU_FLOW_NONE);
    CHECK(held == 1000);                      // nothing yet, from 0 to the first fill
    CHECK_FALSE(note(f, MSU_FLOW_EMPTY, 9000));   // told once

    // the music starts 12.3 s after the empty fills began
    CHECK_FALSE(note(f, MSU_FLOW_FLOWING, 13300));
    CHECK(note(f, MSU_FLOW_FLOWING, 13800, &was, &held));
    CHECK(was == MSU_FLOW_EMPTY);
    CHECK(held == 12300);
}

TEST_CASE("msu flow: a short visit to another state writes nothing")
{
    MsuFlow f = {};
    CHECK_FALSE(note(f, MSU_FLOW_FLOWING, 0));
    CHECK(note(f, MSU_FLOW_FLOWING, 500));
    // a rewind capture drains the mixer for a few ms twice a second
    for (unsigned long long t = 1000; t < 20000; t += 500) {
        CHECK_FALSE(note(f, MSU_FLOW_DRAIN, t));
        CHECK_FALSE(note(f, MSU_FLOW_DRAIN, t + 9));
        CHECK_FALSE(note(f, MSU_FLOW_FLOWING, t + 10));
        CHECK_FALSE(note(f, MSU_FLOW_FLOWING, t + 499));
    }
    // an underrun flapping faster than the hold
    for (unsigned long long t = 20000; t < 30000; t += 200) {
        CHECK_FALSE(note(f, MSU_FLOW_EMPTY, t));
        CHECK_FALSE(note(f, MSU_FLOW_FLOWING, t + 100));
    }
}

TEST_CASE("msu flow: the time told is the reported state's, short visits included")
{
    MsuFlow f = {};
    int was = -1;
    unsigned long long held = 0;
    CHECK_FALSE(note(f, MSU_FLOW_FROZEN, 100));
    CHECK(note(f, MSU_FLOW_FROZEN, 600, &was, &held));
    CHECK(held == 100);
    // frozen, a blink of empty, a blink of drain, then flowing for good
    CHECK_FALSE(note(f, MSU_FLOW_EMPTY, 30000));
    CHECK_FALSE(note(f, MSU_FLOW_DRAIN, 30100));
    CHECK_FALSE(note(f, MSU_FLOW_FLOWING, 30200));
    CHECK(note(f, MSU_FLOW_FLOWING, 30700, &was, &held));
    CHECK(was == MSU_FLOW_FROZEN);
    CHECK(held == 30100);                     // 100 -> 30200
}

TEST_CASE("msu flow: a clock that does not run tells nothing; every state has a name")
{
    MsuFlow f = {};
    for (int i = 0; i < 100; i++)
        CHECK_FALSE(note(f, (i & 1) ? MSU_FLOW_EMPTY : MSU_FLOW_FLOWING, 0));   // the host's zero clock
    for (int s = 0; s < MSU_FLOW_STATES; s++)
        CHECK(msu_flow_name(s)[0] != '\0');
    CHECK(msu_flow_name(MSU_FLOW_STATES) == msu_flow_name(MSU_FLOW_NONE));
}

TEST_CASE("msu tick late: half a second asleep or inside a tick")
{
    CHECK_FALSE(msu_tick_late(8, 0));
    CHECK_FALSE(msu_tick_late(50, 120));
    CHECK_FALSE(msu_tick_late(499, 499));
    CHECK(msu_tick_late(500, 0));
    CHECK(msu_tick_late(8, 500));
    CHECK(msu_tick_late(21150, 3));
}
