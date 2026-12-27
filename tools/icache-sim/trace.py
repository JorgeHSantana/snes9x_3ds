#!/usr/bin/env python3
"""Records the addresses of every instruction the SNES core executes over
whole frames, from Azahar's gdb stub.

    tools/icache-sim/.venv/bin/python tools/icache-sim/trace.py SCENE OUT.bin [--frames N] [--verify N]

The scene is one of tools/azahar-validate/scenes (it is armed the same way:
autoboot, parked state, 3D profile). After the scene's wait the stub is
interrupted and, N times, a breakpoint on S9xMainLoop is run to and the
core is followed until S9xMainLoop returns: what the console's counters
bracket ([perf][pmu]). OUT.bin gets the addresses as little-endian u32,
each frame closed by 0xffffffff; OUT.bin.json what sim.py needs.

Two ways to follow the core:

  --engine unicorn (the default when the module is there): the thread's
    registers are read at the breakpoint and the frame runs in Unicorn, on
    this side, with each page of memory fetched from the stub the first
    time it is touched. A frame takes seconds. System calls do not happen:
    each is answered with 0 (svcGetSystemTick with a counter) and listed at
    the end, so a frame that leans on one shows. --verify N then steps the
    real thread N times and compares, address by address.
    Setup, once: python3 -m venv tools/icache-sim/.venv &&
                 tools/icache-sim/.venv/bin/pip install unicorn

  --engine step: the real thread is single-stepped. Azahar drops its
    translated code at every step: about 120 steps a second with the speed
    limit off (frame_limit=0 in Azahar's qt-config.ini, put back when the
    trace ends, like the stub's own switch), two hours a frame.

SYMS is the output of `arm-none-eabi-nm -S -n` on the ELF of the 3dsx that
runs (default output/syms.txt). The build is the one in output/: build it
with -DPROBE_FORCE_SLIDER if the scene has a 3D profile.
"""
import argparse, json, os, socket, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, "tools", "azahar-validate"))
import validate  # noqa: E402

PORT = 24689
QT_CONFIG = os.path.expanduser("~/Library/Application Support/Azahar/config/qt-config.ini")


def stub_config(on_port, frame_limit):
    """Azahar's -g takes its port glued to it and a detached one is read as
    the file to boot, so the stub is switched on where it is a setting, and
    so is the speed limit. Edits qt-config.ini and returns the file's bytes,
    to be written back when the trace ends (the emulator is killed, it does
    not rewrite it)."""
    before = open(QT_CONFIG, "rb").read()
    want = {"use_gdbstub": "true", "use_gdbstub\\default": "false", "gdbstub_port": str(on_port)}
    if frame_limit is not None:
        want.update({"frame_limit": str(frame_limit), "frame_limit\\default": "false"})
    out, seen = [], set()
    for line in before.decode().split("\n"):
        key = line.split("=", 1)[0]
        if key in want:
            line = f"{key}={want[key]}"
            seen.add(key)
        out.append(line)
    if seen != set(want):
        raise SystemExit(f"qt-config.ini has no {sorted(set(want) - seen)}")
    open(QT_CONFIG, "w").write("\n".join(out))
    return before


class Gdb:
    def __init__(self, port, timeout_s):
        end = time.time() + timeout_s
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=2)
                break
            except OSError:
                if time.time() > end:
                    raise SystemExit("the gdb stub did not open its port")
                time.sleep(0.5)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.settimeout(120)
        self.buf = b""

    @staticmethod
    def frame(data):
        return b"$" + data + b"#" + (b"%02x" % (sum(data) & 0xff))

    def raw(self, data):
        self.sock.sendall(data)

    def recv(self):
        """the next packet's payload; acks are skipped"""
        while True:
            a = self.buf.find(b"$")
            if a >= 0:
                b = self.buf.find(b"#", a)
                if b >= 0 and len(self.buf) >= b + 3:
                    payload = self.buf[a + 1:b]
                    self.buf = self.buf[b + 3:]
                    return payload
            chunk = self.sock.recv(65536)
            if not chunk:
                raise SystemExit("the gdb stub closed the connection")
            self.buf += chunk

    def cmd(self, data):
        self.raw(b"+" + self.frame(data))
        return self.recv()


def stop_fields(reply):
    """pc, lr and thread of a stop reply (T05 0f:..;0d:..;0e:..;thread:N;)"""
    def reg(tag):
        i = reply.find(tag)
        if i < 0:
            return None
        return int.from_bytes(bytes.fromhex(reply[i + len(tag):i + len(tag) + 8].decode()), "little")
    i = reply.find(b"thread:")
    thread = int(reply[i + 7:reply.find(b";", i)], 16) if i >= 0 else None
    return reg(b"0f:"), reg(b"0e:"), thread


def symbol(syms_path, name):
    for line in open(syms_path):
        parts = line.split()
        if len(parts) >= 3 and parts[-1] == name:
            return int(parts[0], 16)
    raise SystemExit(f"{name} is not in {syms_path}")


SENTINEL = 0xffffffff
TLS_FIRST, TLS_SLOT, TLS_SLOTS = 0x1ff82000, 0x200, 32
THREADVARS_MAGIC = 0x21545624          # libctru's '!TV$', first word of a thread's local storage
SVC_GET_SYSTEM_TICK = 0x28


def read_registers(g):
    """r0-r15, cpsr, d0-d15, fpscr of the stopped thread"""
    raw = bytes.fromhex(g.cmd(b"g").decode())
    r = struct.unpack("<17I", raw[:68])
    d = struct.unpack("<16Q", raw[68:196])
    fpscr = struct.unpack("<I", raw[196:200])[0]
    return list(r[:16]), r[16], list(d), fpscr


def read_memory(g, addr, size):
    """bytes, or None where the program has nothing mapped"""
    reply = g.cmd(b"m%x,%x" % (addr, size))
    if reply[:1] == b"E" and len(reply) == 3:
        return None
    return bytes.fromhex(reply.decode())


def find_tls(g, sp):
    """The stub does not say where a thread's local storage is. libctru
    marks each one with a magic word; the main thread's is the first slot,
    and that is the thread the core runs on."""
    for i in range(TLS_SLOTS):
        addr = TLS_FIRST + i * TLS_SLOT
        data = read_memory(g, addr, 4)
        if data and struct.unpack("<I", data)[0] == THREADVARS_MAGIC:
            return addr
    raise SystemExit("no thread-local storage with libctru's mark")


class Follower:
    """One frame of the core in Unicorn, memory fetched from the stub"""

    def __init__(self, g, tls):
        import unicorn as U
        import unicorn.arm_const as A
        self.U, self.A, self.g, self.tls = U, A, g, tls

    def run(self, ret, max_instr, data=None, when=None):
        U, A, g = self.U, self.A, self.g
        regs, cpsr, d, fpscr = read_registers(g)
        uc = U.Uc(U.UC_ARCH_ARM, U.UC_MODE_ARM)
        uc.ctl_set_cpu_model(A.UC_CPU_ARM_11MPCORE)
        uc.reg_write(A.UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 2, 0xf00000))     # VFP reachable
        uc.reg_write(A.UC_ARM_REG_FPEXC, 0x40000000)
        uc.reg_write(A.UC_ARM_REG_CP_REG, (15, 0, 0, 13, 0, 0, 3, self.tls))    # mrc p15,0,rX,c13,c0,3
        uc.reg_write(A.UC_ARM_REG_CPSR, cpsr)
        for i in range(13):
            uc.reg_write(A.UC_ARM_REG_R0 + i, regs[i])
        uc.reg_write(A.UC_ARM_REG_SP, regs[13])
        uc.reg_write(A.UC_ARM_REG_LR, regs[14])
        for i in range(16):
            uc.reg_write(A.UC_ARM_REG_D0 + i, d[i])
        uc.reg_write(A.UC_ARM_REG_FPSCR, fpscr)

        pcs, pages, svcs, fault = [], set(), [], []

        def on_code(uc, address, size, _):
            pcs.append(address)

        def on_unmapped(uc, access, address, size, value, _):
            for page in sorted({address & ~0xfff, (address + size - 1) & ~0xfff}):
                if page in pages:
                    continue
                data = read_memory(g, page, 0x1000)
                if data is None:
                    fault.append((address, access))
                    return False
                uc.mem_map(page, 0x1000)
                uc.mem_write(page, data)
                pages.add(page)
            return True

        def on_interrupt(uc, intno, _):
            pc = uc.reg_read(A.UC_ARM_REG_PC)
            number = struct.unpack("<I", uc.mem_read(pc - 4, 4))[0] & 0xffffff
            svcs.append((number, pc - 4))
            if number == SVC_GET_SYSTEM_TICK:
                ticks = len(pcs) * 3                  # the console's ~3 cycles an instruction
                uc.reg_write(A.UC_ARM_REG_R0, ticks & 0xffffffff)
                uc.reg_write(A.UC_ARM_REG_R1, ticks >> 32)
            else:
                uc.reg_write(A.UC_ARM_REG_R0, 0)

        def on_data(uc, access, address, size, value, _):
            data.append(address)
            data.append(size | (0x80000000 if access == U.UC_MEM_WRITE else 0))
            when.append(len(pcs) - 1)

        uc.hook_add(U.UC_HOOK_CODE, on_code)
        if data is not None:
            uc.hook_add(U.UC_HOOK_MEM_READ | U.UC_HOOK_MEM_WRITE, on_data)
        uc.hook_add(U.UC_HOOK_MEM_UNMAPPED, on_unmapped)
        uc.hook_add(U.UC_HOOK_INTR, on_interrupt)
        error = None
        try:
            uc.emu_start(regs[15], ret, count=max_instr)
        except U.UcError as e:
            error = f"{e} at {uc.reg_read(A.UC_ARM_REG_PC):#x}" + (f", memory {fault[-1][0]:#x}" if fault else "")
        whole = error is None and uc.reg_read(A.UC_ARM_REG_PC) == ret
        after = [uc.reg_read(A.UC_ARM_REG_R0 + i) for i in range(13)] + [uc.reg_read(A.UC_ARM_REG_SP)]
        return pcs, whole, error, svcs, len(pages), after


def step_frame(g, thread, first_pc, ret, max_steps, on_chunk):
    """single-steps the real thread until it is back at ret; (pcs, whole, steps of other threads)"""
    step = b"+" + g.frame(b"s")
    pcs, others, pc = [first_pc], 0, first_pc
    while len(pcs) < max_steps:
        g.raw(step)
        reply = g.recv()
        pc, _, th = stop_fields(reply)
        if pc is None:
            raise SystemExit(f"a step answered without a pc: {reply[:80]!r}")
        if th is not None and th != thread:
            others += 1
            continue
        if pc == ret:
            return pcs, True, others
        pcs.append(pc)
        if len(pcs) % 50000 == 0:
            on_chunk(len(pcs))
    return pcs, False, others


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("scene")
    ap.add_argument("out")
    ap.add_argument("--frames", type=int, default=2)
    ap.add_argument("--skip", type=int, default=0, help="frames let run between two recorded ones")
    ap.add_argument("--engine", choices=["unicorn", "step"])
    ap.add_argument("--verify", type=int, default=0,
                    help="unicorn: after the first frame, step the real thread this many times and compare")
    ap.add_argument("--data", action="store_true",
                    help="unicorn: also OUT.bin.data, every load and store as two u32 (address; size, "
                         "bit 31 set on a store), each frame closed by two 0xffffffff; and OUT.bin.when, "
                         "for each of them which instruction of the frame made it (u32, from 0), each "
                         "frame closed by 0xffffffff")
    ap.add_argument("--symbols", default=os.path.join(REPO, "output", "syms.txt"))
    ap.add_argument("--dsx", default=os.path.join(REPO, "output", "snes9x_3ds.3dsx"))
    ap.add_argument("--max-steps", type=int, default=6_000_000, help="a frame longer than this is cut")
    ap.add_argument("--wait", type=float, help="seconds before the interrupt (default: the scene's)")
    ap.add_argument("--frame-limit", type=int, help="Azahar's speed limit in percent, 0 = none "
                    "(default: 0 for --engine step, untouched for unicorn)")
    args = ap.parse_args()

    if args.engine is None:
        try:
            import unicorn  # noqa: F401
            args.engine = "unicorn"
        except ImportError:
            args.engine = "step"
            print("no unicorn module here (see the setup line in --help): single-stepping", flush=True)
    if args.frame_limit is None and args.engine == "step":
        args.frame_limit = 0

    entry = symbol(args.symbols, "S9xMainLoop")
    sc = validate.load_scene(args.scene)
    wait = args.wait if args.wait is not None else sc["wait"]
    sd = validate.Sdmc(validate.DEFAULT_SDMC)
    validate.kill_azahar()
    validate.arm_scene(sd, sc)
    caff = subprocess.Popen(["caffeinate", "-d"])
    qt_before = stub_config(PORT, args.frame_limit)
    try:
        # through `open`, as validate.py does: the binary started directly
        # does not boot the file
        subprocess.run(["open", "-a", "Azahar", os.path.abspath(args.dsx)], check=True)
        g = Gdb(PORT, 60)
        g.raw(g.frame(b"?")); g.recv()       # the stub holds the program until told to go
        g.raw(b"+" + g.frame(b"c"))
        print(f"running the scene for {wait}s", flush=True)
        time.sleep(wait)
        g.raw(b"\x03")
        reply = g.recv()
        print("interrupted:", reply[:60], flush=True)

        def to_entry():
            # still where the last frame was caught (Unicorn ran it, not the
            # thread): a breakpoint there stops it again without a step, and
            # every frame recorded would be the same one
            if read_registers(g)[0][15] == entry:
                g.cmd(b"s")
            r = g.cmd(b"Z0,%x,4" % entry)
            if r != b"OK":
                raise SystemExit(f"the stub refused the breakpoint: {r!r}")
            reply = g.cmd(b"c")
            pc, lr, thread = stop_fields(reply)
            if pc != entry:
                raise SystemExit(f"stopped at {pc:#x}, not at S9xMainLoop ({entry:#x}): {reply[:80]!r}")
            g.cmd(b"z0,%x,4" % entry)
            return lr & ~1, thread

        follower = None
        total = others = frames = 0
        svc_count, pages_max, ret = {}, 0, None
        notes = []
        t0 = time.time()
        # the symbols the addresses mean anything with: the next build replaces output/
        with open(args.symbols, "rb") as src, open(args.out + ".syms", "wb") as dst:
            dst.write(src.read())
        fdata = open(args.out + ".data", "wb") if args.data and args.engine == "unicorn" else None
        fwhen = open(args.out + ".when", "wb") if fdata else None
        with open(args.out, "wb") as f:
            while frames < args.frames:
                for _ in range(args.skip if frames else 0):
                    to_entry()
                ret, thread = to_entry()
                tf = time.time()
                if args.engine == "unicorn":
                    if follower is None:
                        regs = read_registers(g)[0]
                        follower = Follower(g, find_tls(g, regs[13]))
                        print(f"thread-local storage at {follower.tls:#x}", flush=True)
                    data, when = ([], []) if fdata else (None, None)
                    pcs, whole, error, svcs, npages, after = follower.run(ret, args.max_steps, data, when)
                    if fdata:
                        fdata.write(struct.pack(f"<{len(data)}I", *data))
                        fwhen.write(struct.pack(f"<{len(when)}I", *when))
                        if whole:
                            fdata.write(struct.pack("<2I", SENTINEL, SENTINEL))
                            fwhen.write(struct.pack("<I", SENTINEL))
                    for number, at in svcs:
                        svc_count[(number, at)] = svc_count.get((number, at), 0) + 1
                    pages_max = max(pages_max, npages)
                    if error:
                        notes.append(f"frame {frames + 1}: {error}")
                        print("  " + notes[-1], flush=True)
                else:
                    pcs, whole, o = step_frame(g, thread, entry, ret, args.max_steps,
                                               lambda n: print(f"  frame {frames + 1}: {n} instructions, "
                                                               f"{time.time() - t0:.0f}s", flush=True))
                    others += o
                f.write(struct.pack(f"<{len(pcs)}I", *pcs))
                if whole:
                    f.write(struct.pack("<I", SENTINEL))
                f.flush()
                total += len(pcs)
                print(f"frame {frames + 1}: {len(pcs)} instructions{'' if whole else ' (cut short)'}, "
                      f"{time.time() - tf:.1f}s", flush=True)
                if not whole:
                    break
                frames += 1
                if args.engine == "unicorn" and args.verify and frames == 1:
                    real, _, _ = step_frame(g, thread, entry, ret, args.verify + 1, lambda n: None)
                    same = 0
                    while same < len(real) and same < len(pcs) and real[same] == pcs[same]:
                        same += 1
                    if same == len(real):
                        notes.append(f"verify: the real thread's first {same} addresses are the followed ones")
                    else:
                        notes.append(f"verify: MISMATCH at instruction {same}: real {real[same]:#x}, "
                                     f"followed {pcs[same]:#x} (after {pcs[same - 1]:#x})")
                    print(notes[-1], flush=True)
        if fdata:
            fdata.close()
            fwhen.close()
        syscalls = sorted(({"svc": n, "at": at, "times": c} for (n, at), c in svc_count.items()),
                          key=lambda x: -x["times"])
        json.dump({"scene": sc["_name"], "engine": args.engine, "entry": entry, "return": ret,
                   "instructions": total, "frames": frames, "other_thread_steps": others,
                   "pages": pages_max, "syscalls": syscalls, "notes": notes},
                  open(args.out + ".json", "w"), indent=1)
        for x in syscalls[:12]:
            print(f"  svc {x['svc']:#x} at {x['at']:#x}: {x['times']} time(s)")
        print(f"{total} instructions, {frames} whole frame(s), {time.time() - t0:.0f}s")
    finally:
        validate.kill_azahar()
        open(QT_CONFIG, "wb").write(qt_before)
        sd.restore()
        for p in (sd.path("update-resume.txt"), sd.path(f"savestates/{validate.rom_base(sc['rom'])}.update.frz")):
            if os.path.exists(p):
                os.remove(p)
        caff.kill()


if __name__ == "__main__":
    sys.exit(main())
