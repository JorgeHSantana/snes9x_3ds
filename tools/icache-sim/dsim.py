#!/usr/bin/env python3
"""Runs the loads and stores of a trace (trace.py --data) through a model of
the 3DS's data cache and of its two MicroTLBs.

    tools/icache-sim/dsim.py TRACE.bin

The console counts these too ([perf][pmu] dread_miss, dwrite_miss,
iutlb_miss, dutlb_miss). They are here to check the trace against the
console on something other than the instruction cache: where the two agree,
the scene and the trace are the console's; where they do not, the model is
missing something the processor does.

Data cache: 16 KB, 4 ways, 32-byte lines (the Cache Type Register read on
the console, 1d152152, says so for both caches). Whether a store that
misses brings its line in is the processor's choice, so both are shown.
"""
import argparse, os, random, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sim  # noqa: E402

SENTINEL = 0xffffffff


class Tlb:
    def __init__(self, entries, policy):
        self.n, self.policy, self.s, self.next, self.rng = entries, policy, [], 0, random.Random(1)

    def touch(self, page):
        s = self.s
        if page in s:
            if self.policy == "lru":
                s.remove(page); s.append(page)
            return False
        if len(s) < self.n:
            s.append(page)
        elif self.policy == "lru":
            s.pop(0); s.append(page)
        elif self.policy == "rr":
            s[self.next] = page; self.next = (self.next + 1) % self.n
        else:
            s[self.rng.randrange(self.n)] = page
        return True


def tlb_misses(pages, entries):
    out = []
    for policy in ("lru", "rr", "random"):
        t = Tlb(entries, policy)
        out.append(sum(1 for p in pages if t.touch(p)))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("trace")
    args = ap.parse_args()

    raw = open(args.trace, "rb").read()
    pcs = struct.unpack(f"<{len(raw) // 4}I", raw)
    iframes, cur = [], []
    for pc in pcs:
        if pc == SENTINEL:
            iframes.append(cur); cur = []
        else:
            cur.append(pc)
    raw = open(args.trace + ".data", "rb").read()
    d = struct.unpack(f"<{len(raw) // 4}I", raw)
    dframes, cur = [], []
    for i in range(0, len(d), 2):
        if d[i] == SENTINEL and d[i + 1] == SENTINEL:
            dframes.append(cur); cur = []
        else:
            cur.append((d[i], d[i + 1]))

    for n, (ins, acc) in enumerate(zip(iframes, dframes)):
        loads = sum(1 for _, f in acc if not f >> 31)
        print(f"frame {n + 1}: {len(ins)} instructions, {loads} loads, {len(acc) - loads} stores")
        for policy in ("lru", "rr", "random"):
            for allocate in (False, True):
                c = sim.Cache(policy)
                rmiss = wmiss = 0
                for addr, f in acc:
                    size, write = f & 0xff, f >> 31
                    first, last = addr >> 5, (addr + max(size, 1) - 1) >> 5
                    for line in range(first, last + 1):
                        if write and not allocate:
                            if line not in c.sets[line % c.nsets]:
                                wmiss += 1
                        elif c.touch(line):
                            if write: wmiss += 1
                            else: rmiss += 1
                print(f"  data cache {policy:6s} stores {'bring the line in' if allocate else 'leave it out    '}: "
                      f"{rmiss} load misses, {wmiss} store misses")
        lines = {a >> 5 for a, _ in acc}
        print(f"  different data lines {len(lines)} ({len(lines) * 32 // 1024} KB), pages {len({a >> 12 for a, _ in acc})}")
        ipages, last = [], None
        for pc in ins:
            if pc >> 12 != last:
                last = pc >> 12; ipages.append(last)
        dpages, last = [], None
        for a, _ in acc:
            if a >> 12 != last:
                last = a >> 12; dpages.append(last)
        for entries in (10, 32):
            print(f"  MicroTLB of {entries}: instruction misses lru/rr/random {tlb_misses(ipages, entries)}, "
                  f"data {tlb_misses(dpages, entries)}")


if __name__ == "__main__":
    main()
