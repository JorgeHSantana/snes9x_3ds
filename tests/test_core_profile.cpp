#include "doctest.h"
#include <string.h>
#include "core_profile.h"

namespace {
CoreProfile fresh() { CoreProfile p; memset(&p, 0, sizeof(p)); return p; }
}

TEST_CASE("core profile: one frame in CORE_PROFILE_EVERY is sampled, drawn or not") {
    CoreProfile p = fresh();
    int sampled = 0;
    for (int f = 0; f < CORE_PROFILE_EVERY * 4; f++) {
        core_profile_begin_frame(&p, (f & 1) == 0);
        CHECK(p.on == (f % CORE_PROFILE_EVERY == 0));
        if (p.on) { sampled++; CHECK(p.kind == ((f & 1) == 0 ? CORE_KIND_DRAWN : CORE_KIND_SKIPPED)); }
        core_profile_end_frame(&p, 10);
        CHECK(!p.on);
    }
    CHECK(sampled == 4);
    CHECK(p.samples[CORE_KIND_DRAWN] + p.samples[CORE_KIND_SKIPPED] == 4);
    CHECK(p.samples[CORE_KIND_DRAWN] == 2);   // frames 0 and 62
}

TEST_CASE("core profile: nothing counts outside a sampled frame") {
    CoreProfile p = fresh();
    core_profile_begin_frame(&p, true);       // sampled
    core_profile_end_frame(&p, 100);
    core_profile_begin_frame(&p, true);       // not sampled
    core_profile_add(&p, CORE_PH_APU, 999);
    core_profile_add_exclusive(&p, CORE_PH_LINE, 999, 0);
    core_profile_end_frame(&p, 999);
    CHECK(p.samples[CORE_KIND_DRAWN] == 1);
    CHECK(p.coreTicks[CORE_KIND_DRAWN] == 100);
    CHECK(p.ticks[CORE_KIND_DRAWN][CORE_PH_APU] == 0);
    CHECK(p.ticks[CORE_KIND_DRAWN][CORE_PH_LINE] == 0);
}

TEST_CASE("core profile: a part is counted without what it called") {
    CoreProfile p = fresh();
    core_profile_begin_frame(&p, true);
    // a line event of 100 ticks that ran the sound processor for 30 and
    // built tiles for 25
    const unsigned long long before = p.curTotal;
    core_profile_add(&p, CORE_PH_APU, 30);
    core_profile_add(&p, CORE_PH_PPU_MAIN, 25);
    core_profile_add_exclusive(&p, CORE_PH_LINE, 100, before);
    CHECK(p.cur[CORE_PH_LINE] == 45);
    CHECK(p.curTotal == 100);
    // the sound processor called from the opcode loop: nothing to take off
    core_profile_add(&p, CORE_PH_APU, 7);
    CHECK(p.cur[CORE_PH_APU] == 37);
    CHECK(p.curCalls[CORE_PH_APU] == 2);
    CHECK(p.curCalls[CORE_PH_LINE] == 1);
}

TEST_CASE("core profile: two levels deep, each level keeps only its own time") {
    CoreProfile p = fresh();
    core_profile_begin_frame(&p, true);
    // line event (200) -> HDMA (120) -> a section's tiles (setup 10, main 60, tail 5)
    const unsigned long long lineBefore = p.curTotal;
    const unsigned long long hdmaBefore = p.curTotal;
    core_profile_add(&p, CORE_PH_PPU_SETUP, 10);
    core_profile_add(&p, CORE_PH_PPU_MAIN, 60);
    core_profile_add(&p, CORE_PH_PPU_TAIL, 5);
    core_profile_add_exclusive(&p, CORE_PH_HDMA, 120, hdmaBefore);
    core_profile_add_exclusive(&p, CORE_PH_LINE, 200, lineBefore);
    CHECK(p.cur[CORE_PH_HDMA] == 45);
    CHECK(p.cur[CORE_PH_LINE] == 80);
    CHECK(p.curTotal == 200);
    core_profile_end_frame(&p, 500);
    CHECK(core_profile_ppu_ticks(&p, CORE_KIND_DRAWN) == 75);
    CHECK(core_profile_cpu_ticks(&p, CORE_KIND_DRAWN) == 300);
}

TEST_CASE("core profile: a part shorter than what it called counts as nothing") {
    CoreProfile p = fresh();
    core_profile_begin_frame(&p, false);
    const unsigned long long before = p.curTotal;
    core_profile_add(&p, CORE_PH_APU, 50);
    core_profile_add_exclusive(&p, CORE_PH_LINE, 40, before);
    CHECK(p.cur[CORE_PH_LINE] == 0);
    CHECK(p.curCalls[CORE_PH_LINE] == 1);
    core_profile_end_frame(&p, 20);           // and a core shorter than its parts
    CHECK(core_profile_cpu_ticks(&p, CORE_KIND_SKIPPED) == 0);
    CHECK(p.samples[CORE_KIND_SKIPPED] == 1);
    CHECK(p.samples[CORE_KIND_DRAWN] == 0);
}

TEST_CASE("core profile: a sampled frame starts clean and the window reset keeps the sampling") {
    CoreProfile p = fresh();
    core_profile_begin_frame(&p, true);
    core_profile_add(&p, CORE_PH_DMA, 12);
    p.curReads += 2;
    core_profile_end_frame(&p, 40);
    CHECK(p.ticks[CORE_KIND_DRAWN][CORE_PH_DMA] == 12);
    CHECK(p.calls[CORE_KIND_DRAWN][CORE_PH_DMA] == 1);
    CHECK(p.reads[CORE_KIND_DRAWN] == 2);
    core_profile_window_reset(&p);
    CHECK(p.samples[CORE_KIND_DRAWN] == 0);
    CHECK(p.ticks[CORE_KIND_DRAWN][CORE_PH_DMA] == 0);
    CHECK(p.reads[CORE_KIND_DRAWN] == 0);
    CHECK(p.frames == 1);
    for (int f = 1; f < CORE_PROFILE_EVERY; f++) { core_profile_begin_frame(&p, true); CHECK(!p.on); core_profile_end_frame(&p, 1); }
    core_profile_begin_frame(&p, true);
    CHECK(p.on);
    CHECK(p.cur[CORE_PH_DMA] == 0);
    CHECK(p.curTotal == 0);
    CHECK(p.curReads == 0);
}
