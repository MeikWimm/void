#!/usr/bin/env python3
"""vasm — Assembler für den void-Bytecode (VBC 1, siehe docs/vbc.md).

    tools/vasm.py programs/hello.vasm -o build/programs/hello.vbc

Syntax (eine Anweisung pro Zeile, ';' leitet einen Kommentar ein):

    memory 4096                     ; Größe des Programmspeichers in Byte
    data gruss "Hallo, void!\\n"     ; Bytes in den Speicher; gruss = Adresse, gruss.len = Länge
    data puffer zero 64             ; 64 Null-Bytes
    const ZEILE 10                  ; benannte Zahl

    func main () -> i               ; Parameter: (name: i, name: h); Ergebnis: -> i, -> h oder nichts
      local n: i                    ; lokale Variablen direkt nach dem Kopf
      cap.get 0                     ; Handle aus Platz 0 (Konsole)
      push gruss                    ; = i64.const
      push gruss.len
      cap.call write 2              ; Operation "write" mit 2 Zahlen
      drop
      push 0
    endfunc

Blöcke: block / loop / if, optional mit Sprungmarke und Ergebnistyp, enden mit end:
    block @fertig -> i  ...  br @fertig  ...  end
Locals und Funktionen werden mit Namen angesprochen (local.get n, call fib).
"""
import argparse
import re
import struct
import sys

T_I, T_H, T_NONE = 0x7E, 0x6F, 0x40
TYPES = {"i": T_I, "h": T_H}

# Name -> (Opcode, Art der Immediates)
OPS = {
    "unreachable": (0x00, ""), "nop": (0x01, ""), "drop": (0x02, ""), "dup": (0x03, ""), "swap": (0x04, ""),
    "trap": (0x05, "u8"),
    "i64.const": (0x10, "i64"), "push": (0x10, "i64"),
    "local.get": (0x20, "local"), "local.set": (0x21, "local"), "local.tee": (0x22, "local"),
    "add": (0x30, ""), "sub": (0x31, ""), "mul": (0x32, ""), "div_s": (0x33, ""), "rem_s": (0x34, ""),
    "div_u": (0x35, ""), "rem_u": (0x36, ""), "and": (0x37, ""), "or": (0x38, ""), "xor": (0x39, ""),
    "shl": (0x3A, ""), "shr_s": (0x3B, ""), "shr_u": (0x3C, ""),
    "eq": (0x40, ""), "ne": (0x41, ""), "lt_s": (0x42, ""), "gt_s": (0x43, ""), "le_s": (0x44, ""),
    "ge_s": (0x45, ""), "lt_u": (0x46, ""), "gt_u": (0x47, ""), "eqz": (0x48, ""),
    "load8_u": (0x50, "off"), "load64": (0x51, "off"), "store8": (0x52, "off"), "store64": (0x53, "off"),
    "mem.size": (0x54, ""),
    "block": (0x60, "block"), "loop": (0x61, "block"), "if": (0x62, "block"),
    "else": (0x63, ""), "end": (0x64, ""),
    "br": (0x65, "depth"), "br_if": (0x66, "depth"), "return": (0x67, ""),
    "call": (0x68, "func"),
    "cap.get": (0x70, "u8"), "cap.call": (0x71, "capcall"),
    "cap.restrict": (0x72, ""), "cap.drop": (0x73, ""), "cap.rights": (0x74, ""), "cap.type": (0x75, ""),
    "cap.callh": (0x76, "capcall"), "task.spawn": (0x77, "u8"),
    "chan.new": (0x78, ""), "chan.send": (0x79, "u8"),
    "cap.none": (0x7A, ""), "err.text": (0x7B, ""),
    "ev.bind": (0x7C, ""), "cap.at": (0x7D, ""), "cap.slot": (0x80, ""),
    "cap.revoker": (0x81, ""), "cap.wrap": (0x82, ""),
    "list.new": (0x83, ""), "list.put": (0x84, ""),
    "mem.grow": (0x85, ""), "task.spawnb": (0x86, "u8"), "chan.trysend": (0x87, "u8"),
    "chan.owns": (0x88, ""),
}
CAP_OPS = {"write": 0, "getc": 1, "now": 0}
CONSTS_BUILTIN = {"R_READ": 1, "R_WRITE": 2, "R_TRANSFER": 4, "T_NONE": 0, "T_CONSOLE": 1, "T_CLOCK": 2}


class AsmError(Exception):
    pass


def parse_string(s):
    """"..." mit \\n \\t \\\\ \\" \\0 \\xNN; Ergebnis: UTF-8-Bytes."""
    if len(s) < 2 or s[0] != '"' or s[-1] != '"':
        raise AsmError("Zeichenkette erwartet: %s" % s)
    out, i, body = bytearray(), 0, s[1:-1]
    while i < len(body):
        c = body[i]
        if c == "\\":
            i += 1
            if i >= len(body):
                raise AsmError("Escape \\ am Ende der Zeichenkette")
            e = body[i]
            if e == "x":
                hx = body[i + 1:i + 3]
                if not re.fullmatch(r"[0-9a-fA-F]{2}", hx):
                    raise AsmError("\\x braucht genau zwei Hex-Ziffern: \\x%s" % hx)
                out.append(int(hx, 16))
                i += 2
            else:
                esc = {"n": b"\n", "t": b"\t", "r": b"\r", "b": b"\b", "\\": b"\\", '"': b'"', "'": b"'", "0": b"\0"}
                if e not in esc:
                    raise AsmError("unbekanntes Escape \\%s" % e)
                out += esc[e]
        else:
            out += c.encode("utf-8")
        i += 1
    return bytes(out)


def split_line(line):
    """Kommentar entfernen (aber nicht innerhalb von "..."), dann in Wörter teilen."""
    out, in_str = "", False
    for c in line:
        if c == '"':
            in_str = not in_str
        if c == ";" and not in_str:
            break
        out += c
    return re.findall(r'"(?:[^"\\]|\\.)*"|\S+', out)


class Func:
    def __init__(self, name, params, result, line):
        self.name, self.params, self.result, self.line = name, params, result, line
        self.locals = []        # (name, typ) — Parameter nicht mitgezählt
        self.body = []          # (zeilennummer, wörter)


def parse_signature(rest, lineno):
    m = re.match(r"(\S+)\s*\((.*?)\)\s*(?:->\s*([ih]))?\s*$", rest)
    if not m:
        raise AsmError("Zeile %d: func NAME (a: i, b: h) -> i erwartet" % lineno)
    params = []
    for p in filter(None, (x.strip() for x in m.group(2).split(","))):
        pn, _, pt = p.partition(":")
        if pt.strip() not in TYPES:
            raise AsmError("Zeile %d: Parametertyp muss i oder h sein: %s" % (lineno, p))
        params.append((pn.strip(), TYPES[pt.strip()]))
    return m.group(1), params, TYPES.get(m.group(3)) if m.group(3) else None


def assemble(src):
    memory, data, consts, funcs = 0, [], dict(CONSTS_BUILTIN), []
    data_pos = 16           # Adresse 0–15 frei lassen: eine 0 ist nie eine gültige Datenadresse
    symbols = {}
    cur = None

    # --- Durchgang 1: Daten, Konstanten, Funktionsköpfe, Rümpfe einsammeln
    for lineno, raw in enumerate(src.splitlines(), 1):
        w = split_line(raw)
        if not w:
            continue
        if cur is not None:
            if w[0] == "endfunc":
                funcs.append(cur)
                cur = None
            elif w[0] == "local" and not cur.body:
                name, _, typ = " ".join(w[1:]).partition(":")
                if typ.strip() not in TYPES:
                    raise AsmError("Zeile %d: local NAME: i|h erwartet" % lineno)
                if any(n == name.strip() for n, _ in cur.params + cur.locals):
                    raise AsmError("Zeile %d: lokale Variable %s gibt es schon" % (lineno, name.strip()))
                cur.locals.append((name.strip(), TYPES[typ.strip()]))
            else:
                cur.body.append((lineno, w))
            continue
        if w[0] == "memory":
            memory = int(w[1], 0)
        elif w[0] == "const":
            consts[w[1]] = int(w[2], 0)
        elif w[0] == "data":
            name = w[1]
            if name in symbols:
                raise AsmError("Zeile %d: Daten %s gibt es schon" % (lineno, name))
            blob = bytes(int(w[3], 0)) if w[2] == "zero" else parse_string(w[2])
            data_pos = (data_pos + 7) & ~7
            data.append((data_pos, blob))
            symbols[name] = data_pos
            symbols[name + ".len"] = len(blob)
            data_pos += len(blob)
        elif w[0] == "func":
            name, params, result = parse_signature(raw.split("func", 1)[1].split(";")[0].strip(), lineno)
            if any(f.name == name for f in funcs):
                raise AsmError("Zeile %d: Funktion %s gibt es schon" % (lineno, name))
            cur = Func(name, params, result, lineno)
        else:
            raise AsmError("Zeile %d: unbekannt außerhalb einer Funktion: %s" % (lineno, w[0]))
    if cur is not None:
        raise AsmError("Funktion %s ohne endfunc" % cur.name)
    if data_pos > memory:
        memory = (data_pos + 4095) & ~4095
    if memory > 1 << 20:
        raise AsmError("memory %d: höchstens 1 MiB (1048576)" % memory)
    findex = {f.name: i for i, f in enumerate(funcs)}
    if "main" not in findex:
        raise AsmError("keine Funktion main")

    def number(tok, lineno):
        if tok in consts:
            return consts[tok]
        if tok in symbols:
            return symbols[tok]
        if len(tok) >= 3 and tok[0] == "'" and tok[-1] == "'":
            return ord(parse_string('"' + tok[1:-1] + '"').decode("utf-8"))
        try:
            return int(tok, 0)
        except ValueError:
            raise AsmError("Zeile %d: Zahl, Konstante oder Datenname erwartet: %s" % (lineno, tok))

    # --- Durchgang 2: Code erzeugen
    def u8(v, what, lineno):
        if not 0 <= v <= 255:
            raise AsmError("Zeile %d: %s muss zwischen 0 und 255 liegen (ist %d)" % (lineno, what, v))
        return v

    def encode(f):
        if len(f.params) > 255 or len(f.locals) > 255:
            raise AsmError("Funktion %s: höchstens 255 Parameter und 255 Locals" % f.name)
        names = {n: i for i, (n, _) in enumerate(f.params + f.locals)}
        code = bytearray()
        labels = []         # Sprungmarken der offenen Blöcke, innerster zuletzt
        for lineno, w in f.body:
            op = w[0]
            if op not in OPS:
                raise AsmError("Zeile %d: unbekannte Anweisung %s" % (lineno, op))
            opcode, kind = OPS[op]
            code.append(opcode)
            args = w[1:]
            if kind == "i64":
                code += struct.pack("<q", number(args[0], lineno))
            elif kind == "local":
                if args[0] not in names:
                    raise AsmError("Zeile %d: unbekannte lokale Variable %s" % (lineno, args[0]))
                code.append(u8(names[args[0]], "Local-Index", lineno))
            elif kind == "off":
                code += struct.pack("<I", number(args[0], lineno) if args else 0)
            elif kind == "block":
                label, btype = None, T_NONE
                rest = list(args)
                if rest and rest[0].startswith("@"):
                    label = rest.pop(0)
                if rest:
                    if rest[0] != "->" or len(rest) != 2 or rest[1] not in TYPES:
                        raise AsmError("Zeile %d: Blocktyp '-> i' oder '-> h' erwartet" % lineno)
                    btype = TYPES[rest[1]]
                code.append(btype)
                labels.append(label)
            elif kind == "depth":
                t = args[0]
                if t.startswith("@"):
                    if t not in labels:
                        raise AsmError("Zeile %d: Sprungmarke %s nicht in einem umgebenden Block" % (lineno, t))
                    depth = len(labels) - 1 - max(i for i, l in enumerate(labels) if l == t)
                else:
                    depth = int(t, 0)
                code.append(u8(depth, "Sprungtiefe", lineno))
            elif kind == "func":
                if args[0] not in findex:
                    raise AsmError("Zeile %d: unbekannte Funktion %s" % (lineno, args[0]))
                code += struct.pack("<H", findex[args[0]])
            elif kind == "u8":
                code.append(u8(number(args[0], lineno), "Handle-Platz", lineno))
            elif kind == "capcall":
                code.append(u8(CAP_OPS[args[0]] if args[0] in CAP_OPS else number(args[0], lineno), "Operation", lineno))
                code.append(u8(number(args[1], lineno), "Argumentzahl", lineno))
            if op == "end":
                if not labels:
                    raise AsmError("Zeile %d: end ohne offenen Block (Funktion endet mit endfunc)" % lineno)
                labels.pop()
        if labels:
            raise AsmError("Funktion %s: %d Block(s) ohne end" % (f.name, len(labels)))
        code.append(0x64)   # end des Funktionsrumpfs
        return bytes(code)

    # Etappe 21: Segmente aus lauter Nullen weglassen — der Programmspeicher beginnt ohnehin mit Nullen.
    # Das macht Dateien mit großen var-Feldern klein (die Ablage: 150 KB -> wenige KB); wichtig, seit
    # Programme übers Netz kommen und in der Ablage liegen.
    data = [(off, blob) for off, blob in data if any(blob)]
    out = bytearray(b"VOID")
    out += struct.pack("<HHIHH", 1, len(funcs), memory, findex["main"], len(data))
    for off, blob in data:
        out += struct.pack("<II", off, len(blob)) + blob
    for f in funcs:
        out.append(len(f.params))
        out += bytes(t for _, t in f.params)
        if f.result is None:
            out.append(0)
        else:
            out += bytes([1, f.result])
        out.append(len(f.locals))
        out += bytes(t for _, t in f.locals)
        code = encode(f)
        out += struct.pack("<I", len(code)) + code
    for f in funcs:
        n = f.name.encode()[:255]
        out += bytes([len(n)]) + n
    return bytes(out)


def main():
    ap = argparse.ArgumentParser(description="void-Assembler (VBC 1)")
    ap.add_argument("source")
    ap.add_argument("-o", "--output", required=True)
    args = ap.parse_args()
    with open(args.source, encoding="utf-8") as f:
        src = f.read()
    try:
        blob = assemble(src)
    except (AsmError, IndexError, KeyError, ValueError) as e:
        sys.stderr.write("%s: %s\n" % (args.source, e))
        return 1
    with open(args.output, "wb") as f:
        f.write(blob)
    return 0


if __name__ == "__main__":
    sys.exit(main())
