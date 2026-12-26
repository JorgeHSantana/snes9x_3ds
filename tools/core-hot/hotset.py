#!/usr/bin/env python3
"""Hot-code inventory of the SNES core (docs/perf-backlog.md E0/E2).

Crosses the opcode histogram of a -DPROBE_CORE_HIST build (the
"[perf][hist] cpu" and "apu" lines of the session log, cumulative) with the
handler sizes in the ELF: how many handlers run 50/80/90/95/99% of a scene's
instructions and how many bytes of code they are, against the 16 KB
instruction cache of an Old 3DS.

    tools/core-hot/hotset.py ELF SESSION_LOG            report
    tools/core-hot/hotset.py ELF SESSION_LOG --emit 99  the list for
                                                        source/Snes9x/cpuexec-hot.h

The ELF may be of any build of the same sources (sizes are read from it; a
HIST build's own handlers are a little larger than a release build's).
"""
import os, re, struct, sys
elf_path, log_path = sys.argv[1], sys.argv[2]
emit = float(sys.argv[sys.argv.index('--emit') + 1]) if '--emit' in sys.argv else None
d = open(elf_path, 'rb').read()
assert d[:4] == b'\x7fELF' and d[4] == 1
(e_shoff,) = struct.unpack_from('<I', d, 0x20)
e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHH', d, 0x2E)
secs = []
for i in range(e_shnum):
    name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from('<10I', d, e_shoff + i * e_shentsize)
    secs.append(dict(name=name, type=typ, addr=addr, off=off, size=size, link=link, entsize=entsize))
def cstr(tab, o):
    e = d.index(b'\0', tab['off'] + o); return d[tab['off'] + o:e].decode()
syms = {}; funcs = []
for s in secs:
    if s['type'] == 2:  # SYMTAB
        strtab = secs[s['link']]
        for k in range(s['size'] // 16):
            n, val, size, info, other, shndx = struct.unpack_from('<IIIBBH', d, s['off'] + k * 16)
            nm = cstr(strtab, n)
            if not nm or nm.startswith('$'): continue
            syms[nm] = (val, size)
            if (info & 0xF) == 2: funcs.append((val & ~1, size, nm))
funcs.sort()
def read_words(addr, n):
    for s in secs:
        if s['type'] == 1 and s['addr'] <= addr < s['addr'] + s['size']:
            return struct.unpack_from('<%dI' % n, d, s['off'] + addr - s['addr'])
    raise SystemExit('address %x not in a PROGBITS section' % addr)
by_addr = {a: (sz, nm) for a, sz, nm in funcs}
tables = ['S9xOpcodesM1X1', 'S9xOpcodesE1', 'S9xOpcodesM1X0', 'S9xOpcodesM0X0', 'S9xOpcodesM0X1']
handlers = {}
for t, tn in enumerate(tables):
    k = tn if tn in syms else next((x for x in syms if tn in x), None)
    if not k: raise SystemExit('no symbol for ' + tn)
    w = read_words(syms[k][0], 256)
    for op in range(256): handlers[t * 256 + op] = w[op] & ~1
k = next((x for x in syms if 'S9xApuOpcodes' in x), None)
apu_handlers = [a & ~1 for a in read_words(syms[k][0], 256)]
cpu = {}; apu = {}; ops = aops = None
for l in open(log_path, errors='replace'):
    m = re.search(r'\[perf\]\[hist\] (cpu|apu)((?: [0-9a-f]+=\d+)+)', l)
    if m:
        tgt = cpu if m.group(1) == 'cpu' else apu
        for idx, c in re.findall(r' ([0-9a-f]+)=(\d+)', m.group(2)): tgt[int(idx, 16)] = int(c)   # cumulative: last wins
    m = re.search(r'\[perf\]\[hist\] per frame ops=(\d+) aops=(\d+)', l)
    if m: ops, aops = int(m.group(1)), int(m.group(2))
def report(title, hist, addr_of):
    tot = sum(hist.values())
    print('== %s: %d entries logged, %d executions' % (title, len(hist), tot))
    acc = 0; seen = {}; rows = []
    for idx, c in sorted(hist.items(), key=lambda x: -x[1]):
        a = addr_of(idx); sz, nm = by_addr.get(a, (0, '?%x' % a))
        acc += c
        if a not in seen: seen[a] = sz
        rows.append((idx, c, 100.0 * acc / tot, nm, sz, a, sum(seen.values()), len(seen)))
    for cut in (50, 80, 90, 95, 99, 100):
        r = next(r for r in rows if r[2] >= cut - 1e-9)
        addrs = sorted(a for a in seen if a in [x[5] for x in rows[:rows.index(r) + 1]])
        span = (addrs[-1] - addrs[0]) if addrs else 0
        print('  %3d%% of executions: %3d handlers, %6d bytes of handlers, spread over %d bytes of .text' % (cut, r[7], r[6], span))
    print('  top 24:')
    for r in rows[:int(os.environ.get("TOPN", "24"))]: print('    %03x %-28s %5d B  x%-9d cum %5.1f%%  @%08x' % (r[0], r[3], r[4], r[1], r[2], r[5]))
    return rows
if emit is not None:
    tot = sum(cpu.values()); acc = 0; names = {}
    for idx, c in sorted(cpu.items(), key=lambda x: -x[1]):
        nm = by_addr.get(handlers[idx], (0, ''))[1]
        m = re.fullmatch(r'_ZL\d+(Op\w+?)v', nm)
        if m: names[m.group(1)] = True
        acc += c
        if 100.0 * acc / tot >= emit: break
    for n in sorted(names): print('static void %s (void) CORE_HOT;' % n)
    sys.exit(0)
report('65816', cpu, lambda i: handlers[i])
report('SPC700', apu, lambda i: apu_handlers[i])
print('per frame ops=%s aops=%s' % (ops, aops))
print('== fixed path functions')
want = ['S9xMainLoop', 'S9xDoHBlankProcessing', 'S9xUpdateAPUTimer', 'S9xDoHDMA', 'S9xSetPPU', 'S9xGetPPU', 'S9xSetCPU', 'S9xGetCPU', 'S9xGetByteFromRegister', 'S9xSetByteToRegister',
        'S9xIncrementAPUTimers', 'RenderLine', 'S9xStartHDMA', 'S9xSetAPUDSP', 'S9xGetAPUDSP', 'S9xSetAPUControl', 'S9xAPUSetByte', 'S9xAPUGetByte', 'apuSleepVisit', 'S9xGetByte', 'S9xSetByte', 'S9xGetWord', 'S9xSetWord', 'S9xUpdateHTimer', 'S9xDoHBlankProcessingWithRegisters', 'S9xFixCycles', 'S9xOpcode_IRQ', 'S9xOpcode_NMI']
for a, sz, nm in funcs:
    if any(w in nm for w in want): print('  %-60s %6d B @%08x' % (nm[:60], sz, a))
