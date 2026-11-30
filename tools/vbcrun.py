#!/usr/bin/env python3
"""vbcrun — void-Bytecode auf dem Entwicklungsrechner ausführen (nur zum Testen des Compilers).

    tools/vbcrun.py build/programs/strukturen.vbc

Ein kleiner Nachbau des Interpreters aus kernel/src/vm.c — ohne Verifier und ohne Kernel:
es gibt nur die Konsole (Platz 0, cap.call write) und die Uhr (Platz 1, now = 0). Alles
andere (Tasks, Kanäle, Platte ...) bricht mit "nicht nachgebaut" ab. Laufzeitfehler (trap,
Speicher außerhalb, Division durch 0) enden wie im Kernel mit "abgebrochen: <Grund>"
und Exit-Code 101. tools/vl_tests/run.py prüft damit, dass VL-Programme das Richtige tun.
"""
import struct
import sys

MASK = (1 << 64) - 1
NONE = MASK
IMM = {0x10: 8, 0x20: 1, 0x21: 1, 0x22: 1, 0x50: 4, 0x51: 4, 0x52: 4, 0x53: 4, 0x60: 1, 0x61: 1, 0x62: 1,
       0x65: 1, 0x66: 1, 0x68: 2, 0x70: 1, 0x05: 1, 0x71: 2, 0x76: 2, 0x77: 1, 0x79: 1, 0x86: 1, 0x87: 1}
TRAPS = {1: "Index außerhalb des Puffers", 2: "abort() aufgerufen", 3: "Index außerhalb des Textes",
         4: "Index außerhalb des Feldes", 5: "Bereich ungültig (a..b)",
         6: "Handle ist von der falschen Art für diese Operation"}


class Trap(Exception):
    pass


def signed(v):
    return v - (1 << 64) if v & (1 << 63) else v


def tdiv(a, b):
    """Division wie in C: Richtung 0 gerundet"""
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


class Func:
    pass


def load(blob):
    if blob[:4] != b"VOID":
        raise SystemExit("keine VBC-Datei")
    _ver, nfunc, memsize, main, nseg = struct.unpack_from("<HHIHH", blob, 4)
    pos = 16
    mem = bytearray(memsize)
    for _ in range(nseg):
        off, ln = struct.unpack_from("<II", blob, pos)
        pos += 8
        mem[off:off + ln] = blob[pos:pos + ln]
        pos += ln
    funcs = []
    for _ in range(nfunc):
        f = Func()
        n = blob[pos]
        f.params = list(blob[pos + 1:pos + 1 + n])
        pos += 1 + n
        n = blob[pos]
        f.results = n
        pos += 1 + n
        n = blob[pos]
        f.locals = list(blob[pos + 1:pos + 1 + n])
        pos += 1 + n
        ln = struct.unpack_from("<I", blob, pos)[0]
        pos += 4
        f.code = blob[pos:pos + ln]
        pos += ln
        f.ends, f.elses = {}, {}
        stack, i = [], 0
        while i < len(f.code):              # Blockgrenzen vorab bestimmen (wie der Verifier)
            op = f.code[i]
            if op in (0x60, 0x61, 0x62):
                stack.append(i)
            elif op == 0x63:
                f.elses[stack[-1]] = i
            elif op == 0x64 and stack:
                f.ends[stack.pop()] = i
            i += 1 + IMM.get(op, 0)
        funcs.append(f)
    return mem, funcs, main


class VM:
    def __init__(self, blob, out):
        self.mem, self.funcs, self.main = load(blob)
        self.out = out
        self.budget = 50_000_000

    def rd(self, adr, n, off):
        a = (adr + off) & MASK
        if a + n > len(self.mem):
            raise Trap("Speicherzugriff außerhalb des Programmspeichers")
        return int.from_bytes(self.mem[a:a + n], "little"), a

    def call(self, fi, args, depth=0):
        if depth > 200:
            raise Trap("Aufrufe zu tief")
        f = self.funcs[fi]
        loc = list(args) + [NONE if t == 0x6F else 0 for t in f.locals]
        st = []
        ctrl = []                       # (Art, Anfang, Ende, Stapelhöhe, Ergebnis?)
        code, pc = f.code, 0
        while True:
            self.budget -= 1
            if self.budget < 0:
                raise Trap("Zeitbudget aufgebraucht")
            if pc >= len(code):
                return st[-1] if f.results else None
            op = code[pc]
            im = code[pc + 1:pc + 1 + IMM.get(op, 0)]
            nxt = pc + 1 + IMM.get(op, 0)
            if op == 0x00:
                raise Trap("unreachable erreicht")
            elif op == 0x01:
                pass
            elif op == 0x02:
                st.pop()
            elif op == 0x03:
                st.append(st[-1])
            elif op == 0x04:
                st[-1], st[-2] = st[-2], st[-1]
            elif op == 0x05:
                raise Trap(TRAPS.get(im[0], "trap"))
            elif op == 0x10:
                st.append(struct.unpack("<q", im)[0] & MASK)
            elif op == 0x20:
                st.append(loc[im[0]])
            elif op == 0x21:
                loc[im[0]] = st.pop()
            elif op == 0x22:
                loc[im[0]] = st[-1]
            elif 0x30 <= op <= 0x3C:
                b, a = st.pop(), st.pop()
                if op in (0x33, 0x34, 0x35, 0x36):
                    if b == 0:
                        raise Trap("Division durch 0")
                    if op in (0x33, 0x34) and a == 1 << 63 and b == MASK:
                        raise Trap("Überlauf bei der Division")
                sa, sb = signed(a), signed(b)
                r = {0x30: lambda: a + b, 0x31: lambda: a - b, 0x32: lambda: a * b,
                     0x33: lambda: tdiv(sa, sb), 0x34: lambda: sa - sb * tdiv(sa, sb),
                     0x35: lambda: a // b, 0x36: lambda: a % b, 0x37: lambda: a & b, 0x38: lambda: a | b,
                     0x39: lambda: a ^ b, 0x3A: lambda: a << (b & 63), 0x3B: lambda: sa >> (b & 63),
                     0x3C: lambda: a >> (b & 63)}[op]()
                st.append(r & MASK)
            elif 0x40 <= op <= 0x47:
                b, a = st.pop(), st.pop()
                sa, sb = signed(a), signed(b)
                st.append(int({0x40: a == b, 0x41: a != b, 0x42: sa < sb, 0x43: sa > sb, 0x44: sa <= sb,
                               0x45: sa >= sb, 0x46: a < b, 0x47: a > b}[op]))
            elif op == 0x48:
                st.append(int(st.pop() == 0))
            elif op in (0x50, 0x51):
                off = struct.unpack("<I", im)[0]
                v, _ = self.rd(st.pop(), 1 if op == 0x50 else 8, off)
                st.append(v)
            elif op in (0x52, 0x53):
                off = struct.unpack("<I", im)[0]
                v, adr = st.pop(), st.pop()
                n = 1 if op == 0x52 else 8
                _, a = self.rd(adr, n, off)
                self.mem[a:a + n] = (v & ((1 << (8 * n)) - 1)).to_bytes(n, "little")
            elif op == 0x54:
                st.append(len(self.mem))
            elif op in (0x60, 0x61, 0x62):
                has = im[0] != 0x40
                if op == 0x62:
                    c = st.pop()
                    ctrl.append(("if", pc, f.ends[pc], len(st), has))
                    if not c:
                        if pc in f.elses:
                            nxt = f.elses[pc] + 1
                        else:
                            ctrl.pop()
                            nxt = f.ends[pc] + 1
                else:
                    ctrl.append(("loop" if op == 0x61 else "block", nxt, f.ends[pc], len(st), has))
            elif op == 0x63:                # else: Ende des then-Zweigs erreicht
                k = ctrl.pop()
                nxt = k[2] + 1
            elif op == 0x64:
                if ctrl:
                    ctrl.pop()
                else:
                    return st[-1] if f.results else None
            elif op in (0x65, 0x66):
                if op == 0x66 and not st.pop():
                    pc = nxt
                    continue
                d = im[0]
                if d >= len(ctrl):          # Funktionsrumpf: wie return
                    return st[-1] if f.results else None
                k = ctrl[-1 - d]
                if k[0] == "loop":
                    del ctrl[len(ctrl) - d:]
                    del st[k[3]:]
                    nxt = k[1]
                else:
                    keep = [st[-1]] if k[4] else []
                    del ctrl[len(ctrl) - 1 - d:]
                    del st[k[3]:]
                    st += keep
                    nxt = k[2] + 1
            elif op == 0x67:
                return st[-1] if f.results else None
            elif op == 0x68:
                fi2 = struct.unpack("<H", im)[0]
                g = self.funcs[fi2]
                n = len(g.params)
                args = st[len(st) - n:] if n else []
                del st[len(st) - n:]
                r = self.call(fi2, args, depth + 1)
                if g.results:
                    st.append(r)
            elif op == 0x70:
                if im[0] > 1:
                    raise Trap("Handle ist leer")
                st.append(im[0])
            elif op == 0x71:
                n = im[1]
                args = st[len(st) - n:] if n else []
                del st[len(st) - n:]
                h = st.pop()
                if h == 0 and im[0] == 0 and n == 2:
                    a, ln = args
                    if a + ln > len(self.mem):
                        raise Trap("write: Text liegt außerhalb des Programmspeichers")
                    self.out.write(bytes(self.mem[a:a + ln]))
                    st.append(ln)
                elif h == 1 and im[0] == 0 and n == 0:
                    st.append(0)
                else:
                    raise Trap("nicht nachgebaut: cap.call %d %d" % (im[0], im[1]))
            elif op == 0x85:                # mem.grow: höchstens 16 MiB (wie im Kernel; hier ohne Bank)
                pages = st.pop()
                old = len(self.mem)
                if pages > (16 << 20) // 4096 or old + pages * 4096 > (16 << 20):
                    st.append(MASK)
                else:
                    self.mem += bytes(pages * 4096)
                    st.append(old // 4096)
            elif op == 0x7A:
                st.append(NONE)
            elif op == 0x75:
                h = st.pop()
                st.append({0: 1, 1: 2}.get(h, 0))
            elif op == 0x73:
                st.pop()
            else:
                raise Trap("nicht nachgebaut: Opcode 0x%02x" % op)
            pc = nxt


def main():
    if len(sys.argv) != 2:
        raise SystemExit("tools/vbcrun.py DATEI.vbc")
    with open(sys.argv[1], "rb") as fh:
        vm = VM(fh.read(), sys.stdout.buffer)
    try:
        code = vm.call(vm.main, [])
    except Trap as e:
        sys.stdout.buffer.flush()
        sys.stdout.write("abgebrochen: %s\n" % e)
        return 101
    sys.stdout.buffer.flush()
    return signed(code) & 0xFF


if __name__ == "__main__":
    sys.exit(main())
