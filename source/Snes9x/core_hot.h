#ifndef _CORE_HOT_H_
#define _CORE_HOT_H_

// The code a SNES scanline runs, kept in one block of the executable.
//
// An Old 3DS has 16 KB of instruction cache, no L2, and a small TLB. The
// build gives every function its own section (-ffunction-sections), so the
// linker lays the core out in source order: the handlers a game really runs
// sat among several hundred that never run, over 197 KB (49 pages of 4 KB)
// in the Megaman X3 Zero Project dam, and the per-line path (line event,
// sound processor, HDMA) in three other places. On the console that scene's
// opcode loop cost 4.3 times what its instruction count predicts, against
// 2.7 for the tile building (log of 2026-12-26, docs/perf-backlog.md E2).
//
// A function marked CORE_HOT goes to the input section named ".text". The
// linker script (3dsx.ld) places *(.text) before *(.text.*), and with
// -ffunction-sections nothing else of ours is in ".text": the marked
// functions of every object end up together, at the start of the code.
// Placement only: the functions compile to the same instructions.
// Check with the "[hot]" part of tools/core-hot/hotset.py or the .map.
#define CORE_HOT __attribute__((section(".text")))

#endif
