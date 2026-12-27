#!/usr/bin/env python3
"""Runs the probes of the test switch (source/pmu_profile.h, 3dspmu.cpp)
in Unicorn and through the models of sim.py and dsim.py.

    tools/icache-sim/.venv/bin/python tools/icache-sim/probes.py output/snes9x_3ds.elf

Two uses. Before a build goes to the console, it shows that every probe
returns and forces what its table says (the probes only run on a console
with Luma3DS, so nothing else executes them first). After the console
answers, its line is what the model says of the same probe: the difference
between the two is what the model is missing.
"""
import argparse, os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sim   # noqa: E402
import dsim  # noqa: E402

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ  # noqa: E402
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,  # noqa: E402
                               UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC)

STACK, RETURN, BUFFER = 0x08000000, 0x09000000, 0x30000000


def load_segments(path):
    raw = open(path, "rb").read()
    phoff, = struct.unpack_from("<I", raw, 28)
    phentsize, phnum = struct.unpack_from("<HH", raw, 42)
    out = []
    for i in range(phnum):
        p_type, offset, vaddr, _, filesz, memsz = struct.unpack_from("<6I", raw, phoff + i * phentsize)
        if p_type == 1:
            out.append((vaddr, raw[offset:offset + filesz], memsz))
    return out


def symbols(elf):
    """name -> address, from the symbol table"""
    raw = open(elf, "rb").read()
    shoff, = struct.unpack_from("<I", raw, 32)
    shentsize, shnum = struct.unpack_from("<HH", raw, 46)
    sections = [struct.unpack_from("<10I", raw, shoff + i * shentsize) for i in range(shnum)]
    out = {}
    for s in sections:
        if s[1] != 2:      # SHT_SYMTAB
            continue
        strtab = sections[s[6]]
        for at in range(s[4], s[4] + s[5], 16):
            name, value, _, info = struct.unpack_from("<IIIB", raw, at)
            if info & 0xf == 2:    # STT_FUNC
                end = raw.index(b"\0", strtab[4] + name)
                out[raw[strtab[4] + name:end].decode()] = value & ~1
    return out


def probe_table(header):
    text = open(header).read()
    consts = {}
    for body in re.findall(r"enum\s*\{([^}]*)\}", text):
        for name, value in re.findall(r"(\w+)\s*=\s*([^,]+)", body):
            try:
                consts[name] = int(eval(value, {}, consts))
            except Exception:
                pass
    table = text[text.index("pmuProbes[] = {"):]
    table = table[:table.index("};")]
    out = []
    for name, run, a, b, c in re.findall(r'\{\s*"(\w+)",\s*(\w+),\s*([^,]+),\s*([^,]+),\s*([^}]+?)\s*\}', table):
        out.append((name, run, *[int(eval(x, {}, consts)) for x in (a, b, c)]))
    return out, consts


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf")
    ap.add_argument("--header", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "source", "pmu_profile.h"))
    args = ap.parse_args()

    probes, consts = probe_table(args.header)
    syms = symbols(args.elf)

    def address(part):
        hits = [a for n, a in syms.items() if part in n]
        if len(hits) != 1:
            sys.exit(f"{part}: {len(hits)} symbols")
        return hits[0]
    entry = {"PMU_RUN_SPIN": address("pmuSpin8"), "PMU_RUN_SEQ": address("pmuSledSeq"),
             "PMU_RUN_JUMP": address("pmuSledJump"), "PMU_RUN_WALK": address("pmuWalk")}
    walk_bytes = consts["PMU_WALK_BYTES"]

    print(f"{'probe':<11} {'forced':>7} {'instr':>7} {'lines':>6} {'imiss':>6} {'loads':>6} {'dmiss':>6} {'dtlb32':>6} {'dtlb10':>6}")
    for name, run, a, b, c in probes:
        uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        for vaddr, data, memsz in load_segments(args.elf):
            base = vaddr & ~0xfff
            uc.mem_map(base, (vaddr + memsz - base + 0xfff) & ~0xfff)
            uc.mem_write(vaddr, data)
        uc.mem_map(STACK, 0x10000)
        uc.mem_map(RETURN, 0x1000)
        uc.mem_map(BUFFER, (walk_bytes + 0xfff) & ~0xfff)
        uc.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
        uc.reg_write(UC_ARM_REG_LR, RETURN)
        if run == "PMU_RUN_WALK":
            regs, forced = (BUFFER, a, b, c), a * c
        elif run == "PMU_RUN_SPIN":
            regs, forced = (a, 0, 0, 0), a * 8 + 1
        elif run == "PMU_RUN_SEQ":
            regs, forced = (a, b, 0, 0), a * consts["PMU_SLED_LINES"]
        else:
            regs, forced = (a, b, 0, 0), a * consts["PMU_SLED_LINES"] // 2
        for r, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), regs):
            uc.reg_write(r, v)

        icache, dcache = sim.Cache("rr"), sim.Cache("rr")
        tlb32, tlb10 = dsim.Tlb(32, "rr"), dsim.Tlb(10, "rr")
        n = {"instr": 0, "imiss": 0, "loads": 0, "dmiss": 0, "t32": 0, "t10": 0, "outside": 0}
        lines = set()

        def code(_uc, pc, _size, _user):
            n["instr"] += 1
            line = pc >> 5
            lines.add(line)
            if icache.touch(line):
                n["imiss"] += 1

        def load(_uc, _access, addr, _size, _value, _user):
            if not BUFFER <= addr < BUFFER + walk_bytes:
                n["outside"] += 1      # the stack, on the way in and out
                return
            n["loads"] += 1
            if dcache.touch(addr >> 5):
                n["dmiss"] += 1
            if tlb32.touch(addr >> 12):
                n["t32"] += 1
            if tlb10.touch(addr >> 12):
                n["t10"] += 1

        uc.hook_add(UC_HOOK_CODE, code)
        uc.hook_add(UC_HOOK_MEM_READ, load)
        uc.emu_start(entry[run], RETURN, count=20_000_000)
        ok = uc.reg_read(UC_ARM_REG_PC) == RETURN
        print(f"{name:<11} {forced:>7} {n['instr']:>7} {len(lines):>6} {n['imiss']:>6} {n['loads']:>6} {n['dmiss']:>6} {n['t32']:>6} {n['t10']:>6}"
              + ("" if ok else "   DID NOT RETURN"))


if __name__ == "__main__":
    main()
