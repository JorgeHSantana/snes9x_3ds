#!/usr/bin/env python3
"""Runs a trace of trace.py through a model of the 3DS's instruction cache.

    tools/icache-sim/sim.py TRACE.bin [--symbols SYMS] [--remap NEW_SYMS] [--top N]

The ARM11 MPCore's first-level instruction cache: 16 KB, 4 ways, 32-byte
lines, 128 sets. The console's counter says how many misses the SNES core
has a frame ([perf][pmu] imiss); this says where they are, and what a
change of layout would do to them before anyone measures it.

--remap moves the trace to another build's addresses: each instruction is
turned into function + offset with SYMS and placed where NEW_SYMS puts that
function. It answers "what if the same code were laid out like this" (link
order, alignment, sections); a build whose code changed needs its own trace.

What the model leaves out: the kernel, the interrupts and the other threads
that share the cache on the console, so its count is a floor. The cache
starts empty: a frame has some thirty times more misses than the cache has
lines, the start does not show.

What the console said of the model (probes of 2026-12-27, code whose misses
were known beforehand, docs/journal): the counter counts one a line fetched
and a fetch costs 40 to 45 cycles with no L2; going round six lines of a
set, 68% of the fetches of the later rounds miss, which is what "random"
gives here and not the 100% of a pointer a set ("round-robin", although the
Control Register's RR bit is set), so the list by function uses random. And
the fetch runs three instructions past a taken branch that was not
predicted: when those cross into the next line, that line is fetched too.
On the dam that is 5 to 15% more fetches, not modelled here.

Still open (console log of 1d2417d, docs/journal 2026-12-27): on the dam the
console counts 11.9 thousand misses a drawn frame and this model 4.6 to 5.6
thousand, with the same instruction stream (89 thousand branches a frame on
both). No replacement policy closes it, one victim pointer for both caches
included; half the cache would (128 sets of 2 ways), which the probes rule
out for a quiet window. The suspects are the visits inside the core's
window (interrupts and the threads above the main one), which find the
cache replaced and are being measured one by one.
"""
import argparse, bisect, collections, json, os, random, struct

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))

LINE_SHIFT = 5      # 32-byte lines
SETS = 128
WAYS = 4
SENTINEL = 0xffffffff


class Cache:
    def __init__(self, policy, sets=SETS, ways=WAYS):
        self.policy, self.nsets, self.ways = policy, sets, ways
        self.sets = [[] for _ in range(sets)]     # lru: most recent last
        self.next = [0] * sets                    # rr
        self.rng = random.Random(1)

    def touch(self, line):
        """True on a miss"""
        s = self.sets[line % self.nsets]
        if line in s:
            if self.policy == "lru":
                s.remove(line); s.append(line)
            return False
        if len(s) < self.ways:
            s.append(line)
        elif self.policy == "lru":
            s.pop(0); s.append(line)
        elif self.policy == "random":
            s[self.rng.randrange(self.ways)] = line
        else:
            i = self.next[line % self.nsets]
            s[i] = line
            self.next[line % self.nsets] = (i + 1) % self.ways
        return True


class Symbols:
    def __init__(self, path):
        rows = []
        for l in open(path):
            p = l.split()
            if len(p) == 4 and p[2] in "tTwW":
                rows.append((int(p[0], 16), int(p[1], 16), p[3]))
        rows.sort()
        self.addrs = [r[0] for r in rows]
        self.sizes = [r[1] for r in rows]
        self.names = [r[2] for r in rows]
        self.by_name = {}
        for a, n, name in rows:
            self.by_name.setdefault(name, (a, n))

    def find(self, pc):
        """(name, offset) or (None, 0)"""
        i = bisect.bisect_right(self.addrs, pc) - 1
        if i >= 0 and pc < self.addrs[i] + self.sizes[i]:
            return self.names[i], pc - self.addrs[i]
        return None, 0


def group_of(name):
    if name is None:
        return "?"
    if name.startswith("_ZL") and "Op" in name[:8]:
        return "65816 handlers"
    if "Apu" in name or "APU" in name or "SPC" in name or "Spc" in name:
        return "SPC700 / APU"
    return name


def line_runs(pcs):
    """the trace as the lines it enters: one entry each time the line changes"""
    out, last = [], None
    for pc in pcs:
        line = pc >> LINE_SHIFT
        if line != last:
            out.append(pc)
            last = line
    return out


def misses(entries, policy, kb=16, ways=WAYS):
    c = Cache(policy, sets=(kb * 1024 >> LINE_SHIFT) // ways, ways=ways)
    return sum(1 for pc in entries if c.touch(pc >> LINE_SHIFT))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("trace")
    ap.add_argument("--symbols", help="default: TRACE.bin.syms, the copy trace.py keeps, else output/syms.txt")
    ap.add_argument("--remap", help="symbols of the layout to move the trace to")
    ap.add_argument("--top", type=int, default=30)
    args = ap.parse_args()

    meta = json.load(open(args.trace + ".json")) if os.path.exists(args.trace + ".json") else {"scene": "?"}
    raw = open(args.trace, "rb").read()
    pcs = struct.unpack(f"<{len(raw) // 4}I", raw)
    if not args.symbols:
        args.symbols = args.trace + ".syms" if os.path.exists(args.trace + ".syms") else os.path.join(REPO, "output", "syms.txt")
    syms = Symbols(args.symbols)

    frames, cur = [], []
    for pc in pcs:
        if pc == SENTINEL:
            frames.append((cur, True)); cur = []
        else:
            cur.append(pc)
    if cur:
        frames.append((cur, False))

    if args.remap:
        new = Symbols(args.remap)
        lost = collections.Counter()
        moved = []
        for fr, whole in frames:
            out = []
            for pc in fr:
                name, off = syms.find(pc)
                if name in new.by_name and off < new.by_name[name][1]:
                    out.append(new.by_name[name][0] + off)
                else:
                    lost[name] += 1
                    out.append(pc)
            moved.append((out, whole))
        frames, syms = moved, new
        if lost:
            print(f"--remap: {sum(lost.values())} instructions kept their old address "
                  f"(function missing or shorter there): {lost.most_common(5)}")

    print(f"{meta['scene']}: {len(frames)} frame(s) in the trace")
    for i, (fr, whole) in enumerate(frames):
        ent = line_runs(fr)
        lines = {pc >> LINE_SHIFT for pc in ent}
        print(f"\nframe {i + 1}{'' if whole else ' (cut short)'}: {len(fr)} instructions, {len(ent)} line changes, "
              f"{len(lines)} different lines ({len(lines) * 32 // 1024} KB)")
        print("  misses  16 KB 4-way: lru %d, round-robin %d, random %d" %
              (misses(ent, "lru"), misses(ent, "rr"), misses(ent, "random")))
        print("          16 KB with no sets (512 lines, lru): %d | 32 KB 4-way lru: %d | 64 KB: %d" %
              (misses(ent, "lru", ways=512), misses(ent, "lru", kb=32), misses(ent, "lru", kb=64)))

        c = Cache("random")
        by_func, lines_by_func, instr_by_func = collections.Counter(), collections.defaultdict(set), collections.Counter()
        for pc in fr:
            instr_by_func[syms.find(pc)[0]] += 1
        for pc in ent:
            name = syms.find(pc)[0]
            lines_by_func[name].add(pc >> LINE_SHIFT)
            if c.touch(pc >> LINE_SHIFT):
                by_func[name] += 1
        print(f"  by function, random (misses, lines it touched, instructions):")
        for name, n in by_func.most_common(args.top):
            print(f"  {n:6d}  {len(lines_by_func[name]):4d}  {instr_by_func[name]:7d}  {name}")
        groups, glines, ginstr = collections.Counter(), collections.defaultdict(set), collections.Counter()
        for name in instr_by_func:
            g = group_of(name)
            groups[g] += by_func[name]
            glines[g] |= lines_by_func[name]
            ginstr[g] += instr_by_func[name]
        print("  the same, handlers grouped:")
        for g, n in groups.most_common(14):
            print(f"  {n:6d}  {len(glines[g]):4d}  {ginstr[g]:7d}  {g}")


if __name__ == "__main__":
    main()
