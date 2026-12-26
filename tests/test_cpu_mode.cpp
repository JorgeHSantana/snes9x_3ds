#include "doctest.h"
#include "cpu_mode.h"
#include <cstring>

TEST_CASE("cpu_mode: Old and New keep the bits they always asked for") {
    CHECK(cpu_mode_ptm_bits(CPU_MODE_OLD) == 0);
    CHECK(cpu_mode_ptm_bits(CPU_MODE_NEW) == 3);
}

TEST_CASE("cpu_mode: each test mode flips one switch") {
    CHECK(cpu_mode_ptm_bits(CPU_MODE_L2_ONLY) == CPU_PTM_L2);
    CHECK(cpu_mode_ptm_bits(CPU_MODE_CLOCK_ONLY) == CPU_PTM_CLOCK);
}

TEST_CASE("cpu_mode: a value outside the range is the default, New") {
    CHECK(cpu_mode_clamp(-1) == CPU_MODE_NEW);
    CHECK(cpu_mode_clamp(CPU_MODES) == CPU_MODE_NEW);
    CHECK(cpu_mode_clamp(CPU_MODE_L2_ONLY) == CPU_MODE_L2_ONLY);
    CHECK(cpu_mode_ptm_bits(99) == 3);
}

TEST_CASE("cpu_mode: without ptm:sysm a mode falls to the one the clock switch gives") {
    CHECK(cpu_mode_fallback(CPU_MODE_OLD) == CPU_MODE_OLD);
    CHECK(cpu_mode_fallback(CPU_MODE_NEW) == CPU_MODE_NEW);
    CHECK(cpu_mode_fallback(CPU_MODE_L2_ONLY) == CPU_MODE_OLD);
    CHECK(cpu_mode_fallback(CPU_MODE_CLOCK_ONLY) == CPU_MODE_NEW);
}

TEST_CASE("cpu_mode: the log header names the four modes apart") {
    CHECK(std::strcmp(cpu_mode_label(CPU_MODE_OLD), "Old mode (268 MHz, no L2)") == 0);
    CHECK(std::strcmp(cpu_mode_label(CPU_MODE_NEW), "New mode (804 MHz + L2)") == 0);
    for (int a = 0; a < CPU_MODES; a++)
        for (int b = a + 1; b < CPU_MODES; b++)
            CHECK(std::strcmp(cpu_mode_label(a), cpu_mode_label(b)) != 0);
}
