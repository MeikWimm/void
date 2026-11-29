#!/usr/bin/env python3
"""vlc — Compiler für VL, die kleine, streng statische Sprache von void.

    tools/vlc.py programs/hallo.vl -o build/programs/hallo.vbc   (Bytecode)
    tools/vlc.py programs/hallo.vl -S                             (Assembler-Text ausgeben)

VL wird in void-Assembler übersetzt (tools/vasm.py) und daraus in Bytecode.
Spezifikation: docs/vl.md. Die wichtigsten Regeln (alle zur Übersetzungszeit):

  - Typen: int, bool, handle, ptr, str. Keine stillen Umwandlungen.
  - Jede Variable hat einen Typ und einen Anfangswert; kein Überdecken (Shadowing).
  - Variablen und Parameter, die nie gelesen werden, sind Fehler (außer Namen mit _).
  - Ergebnisse von Funktionen dürfen nicht stillschweigend verworfen werden: _ = f();
  - Jeder Weg durch eine Funktion mit Ergebnis endet mit return.
  - Code nach return/break/continue ist ein Fehler.
  - Puffer-Zugriffe buf[i] und Text-Zugriffe s[i] werden zur Laufzeit geprüft.
"""
import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vasm  # noqa: E402


class VLError(Exception):
    pass


# ============================================================ Lexer

KEYWORDS = {"fn", "let", "const", "buf", "if", "else", "while", "break", "continue", "return",
            "true", "false", "import", "int", "bool", "handle", "ptr", "str"}
TOKEN_RE = re.compile(r"""
    (?P<ws>[ \t\r]+) | (?P<nl>\n) | (?P<comment>//[^\n]*) |
    (?P<num>0x[0-9a-fA-F]+|[0-9]+) |
    (?P<char>'(?:[^'\\]|\\.)') |
    (?P<str>"(?:[^"\\\n]|\\.)*") |
    (?P<id>[A-Za-z_][A-Za-z0-9_]*) |
    (?P<op>->|==|!=|<=|>=|&&|\|\||<<|>>|[-+*/%&|^<>=!(){}\[\],;:])
""", re.VERBOSE)


class Tok:
    def __init__(self, kind, val, line, file):
        self.kind, self.val, self.line, self.file = kind, val, line, file

    def __repr__(self):
        return "%s(%r)" % (self.kind, self.val)


def lex(src, file):
    toks, line, pos = [], 1, 0
    while pos < len(src):
        m = TOKEN_RE.match(src, pos)
        if not m:
            raise VLError("%s:%d: unerwartetes Zeichen %r" % (file, line, src[pos]))
        kind = m.lastgroup
        val = m.group(kind)
        if kind == "nl":
            line += 1
        elif kind in ("ws", "comment"):
            pass
        elif kind == "id" and val in KEYWORDS:
            toks.append(Tok("kw", val, line, file))
        elif kind == "num":
            toks.append(Tok("num", int(val, 0), line, file))
        elif kind in ("char", "str"):
            try:
                b = vasm.parse_string('"' + val[1:-1] + '"')
                if kind == "char":
                    chars = b.decode("utf-8")
                    if len(chars) != 1:
                        raise vasm.AsmError("genau ein Zeichen zwischen ' ' erwartet")
                    toks.append(Tok("num", ord(chars), line, file))
                else:
                    toks.append(Tok("str", b, line, file))
            except vasm.AsmError as e:
                raise VLError("%s:%d: %s" % (file, line, e))
        else:
            toks.append(Tok(kind, val, line, file))
        pos = m.end()
    toks.append(Tok("eof", None, line, file))
    return toks


# ============================================================ AST

class Node:
    def __init__(self, kind, tok, **kw):
        self.kind, self.tok = kind, tok
        self.__dict__.update(kw)


class Parser:
    def __init__(self, toks):
        self.toks, self.i = toks, 0

    def peek(self, k=0):
        return self.toks[self.i + k]

    def err(self, msg, tok=None):
        tok = tok or self.peek()
        raise VLError("%s:%d: %s" % (tok.file, tok.line, msg))

    def accept(self, val):
        t = self.peek()
        if t.val == val and t.kind in ("op", "kw"):
            self.i += 1
            return t
        return None

    def expect(self, val):
        t = self.accept(val)
        if not t:
            got = self.peek()
            self.err("'%s' erwartet, gefunden %s" % (val, repr(got.val) if got.val is not None else "Dateiende"))
        return t

    def ident(self):
        t = self.peek()
        if t.kind != "id":
            self.err("Name erwartet")
        self.i += 1
        return t

    def type_(self):
        t = self.peek()
        if t.kind == "kw" and t.val in ("int", "bool", "handle", "ptr", "str"):
            self.i += 1
            return t.val
        self.err("Typ erwartet (int, bool, handle, ptr, str)")

    def program(self):
        items = []
        while self.peek().kind != "eof":
            t = self.peek()
            if self.accept("import"):
                s = self.peek()
                if s.kind != "str":
                    self.err("import \"datei.vl\"; erwartet")
                self.i += 1
                self.expect(";")
                items.append(Node("import", t, path=s.val.decode()))
            elif self.accept("const"):
                name = self.ident()
                self.expect(":")
                ty = self.type_()
                self.expect("=")
                e = self.expr()
                self.expect(";")
                items.append(Node("const", t, name=name.val, type=ty, value=e))
            elif self.accept("buf"):
                name = self.ident()
                self.expect("[")
                n = self.peek()
                if n.kind != "num" or n.val <= 0:
                    self.err("Puffergröße muss eine positive Zahl sein")
                self.i += 1
                self.expect("]")
                self.expect(";")
                items.append(Node("buf", t, name=name.val, size=n.val))
            elif self.accept("fn"):
                items.append(self.func(t))
            else:
                self.err("fn, const, buf oder import erwartet")
        return items

    def func(self, t):
        name = self.ident()
        self.expect("(")
        params = []
        if not self.accept(")"):
            while True:
                pn = self.ident()
                self.expect(":")
                params.append((pn.val, self.type_(), pn))
                if self.accept(")"):
                    break
                self.expect(",")
        ret = None
        if self.accept("->"):
            ret = self.type_()
            if ret == "str":
                self.err("Funktionen können keinen str zurückgeben (gib ptr und Länge getrennt zurück)")
        body = self.block()
        return Node("fn", t, name=name.val, params=params, ret=ret, body=body)

    def block(self):
        self.expect("{")
        stmts = []
        while not self.accept("}"):
            stmts.append(self.stmt())
        return stmts

    def stmt(self):
        t = self.peek()
        if self.accept("let"):
            name = self.ident()
            self.expect(":")
            ty = self.type_()
            self.expect("=")
            e = self.expr()
            self.expect(";")
            return Node("let", t, name=name.val, type=ty, value=e)
        if self.accept("if"):
            return self.if_rest(t)
        if self.accept("while"):
            cond = self.expr()
            return Node("while", t, cond=cond, body=self.block())
        if self.accept("break"):
            self.expect(";")
            return Node("break", t)
        if self.accept("continue"):
            self.expect(";")
            return Node("continue", t)
        if self.accept("return"):
            e = None if self.peek().val == ";" else self.expr()
            self.expect(";")
            return Node("return", t, value=e)
        if t.kind == "id" and t.val == "_" and self.peek(1).val == "=":
            self.i += 2
            e = self.expr()
            self.expect(";")
            return Node("discard", t, value=e)
        # Zuweisung oder Aufruf
        e = self.expr()
        if self.accept("="):
            v = self.expr()
            self.expect(";")
            if e.kind == "var":
                return Node("assign", t, name=e.name, value=v)
            if e.kind == "index":
                return Node("store", t, target=e, value=v)
            self.err("links von = muss eine Variable oder ein Pufferelement stehen", t)
        self.expect(";")
        if e.kind != "call":
            self.err("Ausdruck ohne Wirkung (nur Aufrufe dürfen allein stehen)", t)
        return Node("exprstmt", t, value=e)

    def if_rest(self, t):
        cond = self.expr()
        then = self.block()
        els = None
        if self.accept("else"):
            et = self.peek()
            if self.accept("if"):
                els = [self.if_rest(et)]
            else:
                els = self.block()
        return Node("if", t, cond=cond, then=then, els=els)

    # Ausdrücke, Vorrang von schwach nach stark
    BINARY = [["||"], ["&&"], ["==", "!=", "<", ">", "<=", ">="], ["|"], ["^"], ["&"], ["<<", ">>"],
              ["+", "-"], ["*", "/", "%"]]

    def expr(self, level=0):
        if level == len(self.BINARY):
            return self.unary()
        left = self.expr(level + 1)
        while True:
            t = self.peek()
            if t.kind == "op" and t.val in self.BINARY[level]:
                self.i += 1
                right = self.expr(level + 1)
                if level == 2 and self.peek().kind == "op" and self.peek().val in self.BINARY[2]:
                    self.err("Vergleiche lassen sich nicht verketten (a < b < c) — mit && verbinden")
                left = Node("bin", t, op=t.val, l=left, r=right)
            else:
                return left

    def unary(self):
        t = self.peek()
        if self.accept("-"):
            return Node("neg", t, e=self.unary())
        if self.accept("!"):
            return Node("not", t, e=self.unary())
        return self.postfix()

    def postfix(self):
        e = self.primary()
        while True:
            t = self.peek()
            if self.accept("("):
                if e.kind != "var":
                    self.err("nur Namen können aufgerufen werden", t)
                args = []
                if not self.accept(")"):
                    while True:
                        args.append(self.expr())
                        if self.accept(")"):
                            break
                        self.expect(",")
                e = Node("call", e.tok, name=e.name, args=args)
            elif self.accept("["):
                idx = self.expr()
                self.expect("]")
                e = Node("index", t, base=e, idx=idx)
            else:
                return e

    def primary(self):
        t = self.peek()
        if t.kind == "num":
            self.i += 1
            if t.val >= 1 << 63:
                self.err("Zahl zu groß für int (höchstens 2^63 - 1)")
            return Node("num", t, value=t.val)
        if t.kind == "str":
            self.i += 1
            return Node("strlit", t, value=t.val)
        if self.accept("true"):
            return Node("bool", t, value=1)
        if self.accept("false"):
            return Node("bool", t, value=0)
        if t.kind == "id":
            self.i += 1
            return Node("var", t, name=t.val)
        if self.accept("("):
            e = self.expr()
            self.expect(")")
            return e
        self.err("Ausdruck erwartet")


# ============================================================ Typen, Prüfung und Code

# Eingebaute Funktionen: Name -> (Parametertypen, Ergebnistyp)
BUILTINS = {
    "cap":      (["int"], "handle"),            # cap(0): Handle aus Platz 0 (nur feste Zahl)
    "write":    (["handle", "str"], None),
    "write_bytes": (["handle", "ptr", "int"], None),
    "getc":     (["handle"], "int"),
    "now":      (["handle"], "int"),
    "restrict": (["handle", "int"], "handle"),
    "drop":     (["handle"], None),
    "rights":   (["handle"], "int"),
    "kind":     (["handle"], "int"),
    "load8":    (["ptr"], "int"),
    "store8":   (["ptr", "int"], None),
    "load64":   (["ptr"], "int"),
    "store64":  (["ptr", "int"], None),
    "len":      (["str"], "int"),
    "addr":     (["str"], "ptr"),               # Anfangsadresse eines Textes
    "text":     (["ptr", "int"], "str"),
    "size":     (["ptr"], "int"),               # size(puffer): Größe eines Puffers (nur Puffernamen)
    "abort":    ([], None),
    # Etappe 7: Programme und Tasks
    "open":     (["handle", "str"], "handle"),  # Katalog: Programm öffnen (wird dabei geprüft)
    "spawn":    (None, "handle"),               # spawn(programm, h1, h2, ...): neuer Task mit genau diesen Handles
    "wait":     (["handle"], "int"),            # Task: auf Ende warten -> Exit-Code (-1 = abgebrochen)
    "status":   (["handle"], "int"),            # Task: 0 läuft, 1 fertig, 2 abgebrochen, 3 beendet
    "kill":     (["handle"], None),
    "sleep":    (["handle", "int"], None),      # Uhr: so viele Millisekunden schlafen
    "programs": (["handle"], "int"),            # Katalog: Anzahl Programme
    "program_name": (["handle", "int", "ptr", "int"], "int"),
    # Etappe 8: Kanäle
    "channel":  ([], "handle"),                 # neuer Kanal -> Empfangsende
    "sender":   (["handle"], "handle"),         # Sendeende zu einem Empfangsende
    "send":     (None, "int"),                  # send(tx, text, h1, ..., h4) -> 0, -1 = niemand empfängt mehr
    "recv":     (["handle", "ptr", "int"], "int"),  # -> Länge, -1 = keine Sender mehr, -2 = Handle-Tabelle voll
    "take":     (["handle", "int"], "handle"),  # i-tes Handle der zuletzt empfangenen Nachricht
    "pending":  (["handle"], "int"),
    # Etappe 11: Fehler als Rückgabewert
    "none":     ([], "handle"),                 # das leere Handle
    "is_none":  (["handle"], "bool"),           # leer? (open/spawn liefern bei Fehlern ein leeres Handle)
    "last_error": (["ptr", "int"], "int"),      # Grund des letzten Fehlers von open/spawn -> Länge (0 = keiner)
    # Etappe 12: Ereignisse als Nachrichten, Handles über die Platznummer
    "notify":   (["handle", "handle", "int"], None),  # notify(task|unterbrechung, sendeende, marke)
    "cap_at":   (["int"], "handle"),            # eigenes Handle in Platz i (leer, wenn dort keins liegt)
    "slot_of":  (["handle"], "int"),            # Platznummer eines eigenen Handles
    # Etappe 12.5: Taskliste
    "task_list": (["handle", "ptr", "int"], "int"),  # Schnappschuss aller Tasks, 64 Bytes pro Task -> Anzahl
    # Etappe 13: Widerruf
    "revoker":  ([], "handle"),                 # neuer Widerrufer
    "wrap":     (["handle", "handle"], "handle"),   # wrap(h, w): Kopie von h, die an w hängt
    "revoke":   (["handle"], "int"),            # alle Kopien weg, die an w hängen -> 1 (0: war es schon)
    "revoked":  (["handle"], "bool"),           # ist w schon umgelegt?
    # Etappe 14: Platte
    "disk_size":  (["handle"], "int"),          # Sektoren (à 512 Bytes) in diesem Ausschnitt
    "disk_read":  (["handle", "int", "ptr", "int"], "int"),   # (platte, sektor, puffer, n) -> gelesen, -1 außerhalb, -2 Fehler
    "disk_write": (["handle", "int", "ptr", "int"], "int"),   # wie disk_read, braucht Schreibrecht
    "slice":      (["handle", "int", "int"], "handle"),       # (platte, erster, anzahl) -> Ausschnitt
    # Etappe 15: Sicherung der Welt
    "checkpoint": (["handle"], "int"),          # Welt jetzt sichern -> 1 gesichert, 2 wiederhergestellt (nach Neustart), -1 nicht
    "last_checkpoint": (["handle"], "int"),     # Nummer der letzten Sicherung (0 = keine)
    "disk_flush": (["handle"], "int"),          # Schreibcache des Geräts leeren -> 0 (-2 Fehler), braucht Schreibrecht
}
VM_TYPE = {"int": "i", "bool": "i", "ptr": "i", "handle": "h"}
BUILTIN_CONSTS = {"R_READ": 1, "R_WRITE": 2, "R_TRANSFER": 4, "T_NONE": 0, "T_CONSOLE": 1, "T_CLOCK": 2, "T_CATALOG": 3,
                  "T_PROGRAM": 4, "T_TASK": 5, "T_CHANNEL": 6, "T_INTERRUPT": 7, "T_TASKLIST": 8,
                  "T_REVOKER": 9, "T_DISK": 10, "T_CHECKPOINT": 11, "SECTOR": 512}


class Var:
    def __init__(self, name, ty, vm_names, tok):
        self.name, self.ty, self.vm, self.tok = name, ty, vm_names, tok
        self.reads = 0


class Compiler:
    def __init__(self):
        self.consts = {k: ("int", v) for k, v in BUILTIN_CONSTS.items()}
        self.bufs = {}          # Name -> Größe
        self.funcs = {}         # Name -> Node
        self.strings = {}       # Bytes -> Datenname
        self.out = []

    def err(self, tok, msg):
        raise VLError("%s:%d: %s" % (tok.file, tok.line, msg))

    # --- konstante Ausdrücke (für const) -----------------------------------
    def const_eval(self, e):
        if e.kind == "num":
            return e.value
        if e.kind == "var" and e.name in self.consts:
            return self.consts[e.name][1]
        if e.kind == "neg":
            return -self.const_eval(e.e)
        if e.kind == "bin" and e.op in "+-*/%":
            a, b = self.const_eval(e.l), self.const_eval(e.r)
            if e.op in "/%" and b == 0:
                self.err(e.tok, "Division durch 0 in einer Konstanten")
            return {"+": a + b, "-": a - b, "*": a * b, "/": int(a / b), "%": a - int(a / b) * b}[e.op]
        self.err(e.tok, "Konstante muss aus Zahlen und anderen Konstanten berechenbar sein")

    def string(self, b):
        if b not in self.strings:
            self.strings[b] = "s%d" % len(self.strings)
        return self.strings[b]

    # --- Programm ----------------------------------------------------------
    def compile(self, items):
        for it in items:
            if it.kind == "const":
                if it.name in self.consts or it.name in self.bufs:
                    self.err(it.tok, "%s ist schon definiert" % it.name)
                if it.type != "int":
                    self.err(it.tok, "Konstanten sind vom Typ int")
                self.consts[it.name] = ("int", self.const_eval(it.value))
            elif it.kind == "buf":
                if it.name in self.consts or it.name in self.bufs:
                    self.err(it.tok, "%s ist schon definiert" % it.name)
                self.bufs[it.name] = it.size
            elif it.kind == "fn":
                if it.name in self.funcs or it.name in BUILTINS:
                    self.err(it.tok, "Funktion %s ist schon definiert" % it.name)
                self.funcs[it.name] = it
        if "main" not in self.funcs:
            raise VLError("keine Funktion main")
        m = self.funcs["main"]
        if m.params or m.ret != "int":
            self.err(m.tok, "main muss fn main() -> int sein")
        body = []
        for f in self.funcs.values():
            body += self.function(f)
        out = ["; erzeugt von vlc.py"]
        for name, size in self.bufs.items():
            out.append("data b_%s zero %d" % (name, size))
        for b, name in self.strings.items():
            out.append('data %s "%s"' % (name, "".join(
                chr(c) if 0x20 <= c < 0x7F and chr(c) not in '"\\' else "\\x%02x" % c for c in b)))
        return "\n".join(out + body) + "\n"

    def function(self, f):
        self.f = f
        self.scopes = [{}]
        self.locals = []        # (vm-name, vm-typ) — alle Locals der Funktion
        self.code = []
        self.temps = 0
        self.loops = []         # Sprungmarken (break, continue)
        self.labels = 0
        params = []
        for (pn, pty, ptok) in f.params:
            v = self.declare(pn, pty, ptok, param=True)
            params += ["%s: %s" % (n, VM_TYPE.get(t, "i")) for n, t in zip(v.vm, self.vm_types(pty))]
        ends = self.block(f.body)
        if f.ret is not None and not ends:
            self.err(f.tok, "Funktion %s: nicht jeder Weg endet mit return" % f.name)
        self.check_unused(self.scopes.pop())
        head = "func %s (%s)%s" % (f.name, ", ".join(params), " -> " + VM_TYPE[f.ret] if f.ret else "")
        lines = [head] + ["  local %s: %s" % (n, t) for n, t in self.locals] + ["  " + c for c in self.code]
        if f.ret is not None and self.code and self.code[-1] not in ("return", "unreachable") \
                and not self.code[-1].startswith("trap"):
            lines.append("  unreachable")   # Verifier: hier kommt man nie an (alle Wege enden mit return)
        return lines + ["endfunc", ""]

    def vm_types(self, ty):
        return ["int", "int"] if ty == "str" else [ty]

    def declare(self, name, ty, tok, param=False):
        for s in self.scopes:
            if name in s:
                self.err(tok, "%s gibt es hier schon — VL erlaubt kein Überdecken von Namen" % name)
        if name in self.consts or name in self.bufs:
            self.err(tok, "%s ist schon eine Konstante oder ein Puffer" % name)
        idx = sum(len(s) for s in self.scopes) + len(self.locals)
        base = "v%d_%s" % (idx, name)
        vm = [base + ".p", base + ".n"] if ty == "str" else [base]
        vm = [n.replace(".", "_") for n in vm]
        v = Var(name, ty, vm, tok)
        self.scopes[-1][name] = v
        if not param:
            for n, t in zip(vm, self.vm_types(ty)):
                self.locals.append((n, VM_TYPE.get(t, "i")))
        return v

    def check_unused(self, scope):
        for v in scope.values():
            if v.reads == 0 and not v.name.startswith("_"):
                self.err(v.tok, "%s wird nie gelesen (entfernen oder _%s nennen)" % (v.name, v.name))

    def lookup(self, name, tok):
        for s in reversed(self.scopes):
            if name in s:
                return s[name]
        return None

    def temp(self):
        n = "t%d" % self.temps
        self.temps += 1
        self.locals.append((n, "i"))
        return n

    def label(self, base):
        self.labels += 1
        return "@%s%d" % (base, self.labels)

    def emit(self, *lines):
        self.code += lines

    # --- Anweisungen: Rückgabe True = "der Code danach ist unerreichbar" -----
    def block(self, stmts, new_scope=True):
        if new_scope:
            self.scopes.append({})
        ends = False
        for s in stmts:
            if ends:
                self.err(s.tok, "unerreichbarer Code (nach return, break oder continue)")
            ends = self.stmt(s)
        if new_scope:
            self.check_unused(self.scopes.pop())
        return ends

    def stmt(self, s):
        k = s.kind
        if k == "let":
            ty = self.expr(s.value)
            self.want(s.value, ty, s.type)
            v = self.declare(s.name, s.type, s.tok)
            for n in reversed(v.vm):
                self.emit("local.set " + n)
            return False
        if k == "assign":
            v = self.lookup(s.name, s.tok)
            if v is None:
                self.err(s.tok, "unbekannte Variable %s" % s.name)
            ty = self.expr(s.value)
            self.want(s.value, ty, v.ty)
            for n in reversed(v.vm):
                self.emit("local.set " + n)
            return False
        if k == "store":
            base, idx = s.target.base, s.target.idx
            if base.kind != "var" or base.name not in self.bufs:
                self.err(s.tok, "nur Pufferelemente können beschrieben werden (puffer[i] = ...)")
            self.bounds(base.name, idx)        # Adresse liegt auf dem Stapel
            ty = self.expr(s.value)
            self.want(s.value, ty, "int")
            self.emit("store8")
            return False
        if k == "discard":
            ty = self.expr(s.value)
            if ty is None:
                self.err(s.tok, "_ = ... braucht einen Wert")
            for _ in self.vm_types(ty):
                self.emit("drop")
            return False
        if k == "exprstmt":
            ty = self.expr(s.value)
            if ty is not None:
                self.err(s.tok, "Ergebnis von %s wird ignoriert — mit _ = ... ausdrücklich verwerfen" % s.value.name)
            return False
        if k == "if":
            self.cond(s.cond)
            self.emit("if")
            t_end = self.block(s.then)
            e_end = False
            if s.els is not None:
                self.emit("else")
                e_end = self.block(s.els)
            self.emit("end")
            return t_end and e_end
        if k == "while":
            brk, cont = self.label("aus"), self.label("weiter")
            self.emit("block " + brk, "loop " + cont)
            self.cond(s.cond)
            self.emit("eqz", "br_if " + brk)
            self.loops.append((brk, cont))
            ends = self.block(s.body)
            self.loops.pop()
            if not ends:
                self.emit("br " + cont)
            self.emit("end", "end")
            return False
        if k in ("break", "continue"):
            if not self.loops:
                self.err(s.tok, "%s außerhalb einer Schleife" % k)
            self.emit("br " + self.loops[-1][0 if k == "break" else 1])
            return True
        if k == "return":
            if self.f.ret is None:
                if s.value is not None:
                    self.err(s.tok, "%s hat kein Ergebnis — return ohne Wert" % self.f.name)
            else:
                if s.value is None:
                    self.err(s.tok, "%s muss ein %s zurückgeben" % (self.f.name, self.f.ret))
                self.want(s.value, self.expr(s.value), self.f.ret)
            self.emit("return")
            return True
        raise AssertionError(k)

    def want(self, e, got, expected):
        if got != expected:
            self.err(e.tok, "erwartet %s, ist aber %s" % (expected, got or "nichts"))

    def cond(self, e):
        self.want(e, self.expr(e), "bool")

    def bounds(self, bufname, idx):
        """Index prüfen (0 <= i < Größe, sonst Abbruch) und die Adresse auf den Stapel legen."""
        self.want(idx, self.expr(idx), "int")
        t = self.temp()
        self.emit("local.tee " + t, "push %d" % self.bufs[bufname], "lt_u", "eqz",
                  "if", "trap 1", "end",               # i < 0 ist als vorzeichenlose Zahl riesig
                  "push b_" + bufname, "local.get " + t, "add")

    # --- Ausdrücke: Rückgabe = Typ ----------------------------------------
    def expr(self, e):
        k = e.kind
        if k == "num":
            self.emit("push %d" % e.value)
            return "int"
        if k == "bool":
            self.emit("push %d" % e.value)
            return "bool"
        if k == "strlit":
            n = self.string(e.value)
            self.emit("push " + n, "push %d" % len(e.value))
            return "str"
        if k == "var":
            if e.name in self.consts:
                self.emit("push %d" % self.consts[e.name][1])
                return "int"
            if e.name in self.bufs:
                self.emit("push b_" + e.name)
                return "ptr"
            v = self.lookup(e.name, e.tok)
            if v is None:
                self.err(e.tok, "unbekannter Name %s" % e.name)
            v.reads += 1
            for n in v.vm:
                self.emit("local.get " + n)
            return v.ty
        if k == "neg":
            self.emit("push 0")
            self.want(e.e, self.expr(e.e), "int")
            self.emit("sub")
            return "int"
        if k == "not":
            self.want(e.e, self.expr(e.e), "bool")
            self.emit("eqz")
            return "bool"
        if k == "bin":
            return self.binary(e)
        if k == "index":
            if e.base.kind == "var" and e.base.name in self.bufs:
                self.bounds(e.base.name, e.idx)
                self.emit("load8_u")
                return "int"
            # Text: s[i], geprüft gegen len(s)
            if e.base.kind == "var":
                v = self.lookup(e.base.name, e.base.tok)
                if v is not None and v.ty == "str":
                    v.reads += 1
                    self.want(e.idx, self.expr(e.idx), "int")
                    t = self.temp()
                    self.emit("local.tee " + t, "local.get " + v.vm[1], "lt_u", "eqz",
                              "if", "trap 3", "end",
                              "local.get " + v.vm[0], "local.get " + t, "add", "load8_u")
                    return "int"
            self.err(e.tok, "[] nur auf Puffern und str-Variablen")
        if k == "call":
            return self.call(e)
        raise AssertionError(k)

    def binary(self, e):
        op = e.op
        if op in ("&&", "||"):
            self.cond(e.l)
            self.emit("if -> i")
            if op == "&&":
                self.cond(e.r)
                self.emit("else", "push 0", "end")
            else:
                self.emit("push 1", "else")
                self.cond(e.r)
                self.emit("end")
            return "bool"
        lt = self.expr(e.l)
        rt = self.expr(e.r)
        if op in ("==", "!="):
            if lt != rt or lt not in ("int", "bool", "ptr"):
                self.err(e.tok, "%s vergleicht nur gleiche Typen (int, bool, ptr), nicht %s und %s" % (op, lt, rt))
            self.emit("eq" if op == "==" else "ne")
            return "bool"
        if op in ("<", ">", "<=", ">="):
            if lt != rt or lt not in ("int", "ptr"):
                self.err(e.tok, "%s braucht zwei int (oder zwei ptr), nicht %s und %s" % (op, lt, rt))
            if lt == "int":
                self.emit({"<": "lt_s", ">": "gt_s", "<=": "le_s", ">=": "ge_s"}[op])
            else:   # Zeiger: vorzeichenlos; <= und >= gibt es im Bytecode nur als "nicht > / nicht <"
                self.emit(*{"<": ["lt_u"], ">": ["gt_u"], "<=": ["gt_u", "eqz"], ">=": ["lt_u", "eqz"]}[op])
            return "bool"
        if op == "+" and lt == "ptr" and rt == "int":
            self.emit("add")
            return "ptr"
        if op == "-" and lt == "ptr" and rt == "ptr":
            self.emit("sub")
            return "int"
        if op == "-" and lt == "ptr" and rt == "int":
            self.emit("sub")
            return "ptr"
        if lt != "int" or rt != "int":
            self.err(e.tok, "%s braucht zwei int, nicht %s und %s" % (op, lt, rt))
        self.emit({"+": "add", "-": "sub", "*": "mul", "/": "div_s", "%": "rem_s", "&": "and", "|": "or",
                   "^": "xor", "<<": "shl", ">>": "shr_s"}[op])
        return "int"

    def call(self, e):
        name = e.name
        if name == "spawn":
            if not 1 <= len(e.args) <= 9:
                self.err(e.tok, "spawn(programm, h1, ..., h8): ein Programm und höchstens 8 Handles")
            for a in e.args:
                self.want(a, self.expr(a), "handle")
            self.emit("task.spawn %d" % (len(e.args) - 1))
            return "handle"
        if name == "send":
            if not 2 <= len(e.args) <= 6:
                self.err(e.tok, "send(sendeende, text, h1, ..., h4): höchstens 4 Handles")
            self.want(e.args[0], self.expr(e.args[0]), "handle")
            self.want(e.args[1], self.expr(e.args[1]), "str")
            for a in e.args[2:]:
                self.want(a, self.expr(a), "handle")
            self.emit("chan.send %d" % (len(e.args) - 2))
            return "int"
        if name in BUILTINS:
            ptys, ret = BUILTINS[name]
            if len(e.args) != len(ptys):
                self.err(e.tok, "%s erwartet %d Argument(e), nicht %d" % (name, len(ptys), len(e.args)))
            if name == "cap":
                a = e.args[0]
                if a.kind != "num" or not 0 <= a.value < 32:
                    self.err(a.tok, "cap(n): n muss eine feste Zahl 0..31 sein")
                self.emit("cap.get %d" % a.value)
                return "handle"
            if name == "size":
                a = e.args[0]
                if a.kind != "var" or a.name not in self.bufs:
                    self.err(a.tok, "size(...) nimmt einen Puffernamen")
                self.emit("push %d" % self.bufs[a.name])
                return "int"
            for a, pt in zip(e.args, ptys):
                self.want(a, self.expr(a), pt)
            # Builtins, die der Kernel in einen Puffer schreiben lässt (Ziel, max = letztes Argument):
            # die VM prüft nur den ganzen Programmspeicher — ist das Ziel ein Puffername, prüft VL
            # hier, dass max hineinpasst (sonst schriebe der Kernel in den nächsten Puffer).
            target = {"recv": 1, "program_name": 2, "last_error": 0, "task_list": 1,
                      "disk_read": 2, "disk_write": 2}.get(name)
            if target is not None:
                a = e.args[target]
                if a.kind == "var" and a.name in self.bufs:
                    # Platte: das letzte Argument zählt Sektoren — so viele ganze passen in den Puffer
                    room = self.bufs[a.name] // 512 if name in ("disk_read", "disk_write") else self.bufs[a.name]
                    t = self.temp()
                    self.emit("local.tee " + t, "push %d" % room, "gt_u",
                              "if", "trap 1", "end", "local.get " + t)
            code = {
                "write": ["cap.call write 2", "drop"], "write_bytes": ["cap.call write 2", "drop"],
                "getc": ["cap.call getc 0"], "now": ["cap.call now 0"],
                "restrict": ["cap.restrict"], "drop": ["cap.drop"], "rights": ["cap.rights"], "kind": ["cap.type"],
                "load8": ["load8_u"], "store8": ["store8"], "load64": ["load64"], "store64": ["store64"],
                "len": ["swap", "drop"], "addr": ["drop"], "text": [], "abort": ["trap 2"],
                "open": ["cap.callh 0 2"], "wait": ["cap.call 0 0"], "status": ["cap.call 1 0"],
                "kill": ["cap.call 2 0", "drop"], "sleep": ["cap.call 1 1", "drop"],
                "programs": ["cap.call 1 0"], "program_name": ["cap.call 2 3"],
                "channel": ["chan.new"], "sender": ["cap.callh 2 0"], "recv": ["cap.call 1 2"],
                "take": ["cap.callh 1 1"], "pending": ["cap.call 3 0"],
                "none": ["cap.none"], "is_none": ["cap.type", "eqz"], "last_error": ["err.text"],
                "notify": ["ev.bind"], "cap_at": ["cap.at"], "slot_of": ["cap.slot"],
                "task_list": ["cap.call 0 2"],
                "revoker": ["cap.revoker"], "wrap": ["cap.wrap"], "revoke": ["cap.call 0 0"],
                "revoked": ["cap.call 1 0"],
                "disk_size": ["cap.call 0 0"], "disk_read": ["cap.call 1 3"], "disk_write": ["cap.call 2 3"],
                "slice": ["cap.callh 0 2"], "disk_flush": ["cap.call 3 0"],
                "checkpoint": ["cap.call 0 0"], "last_checkpoint": ["cap.call 1 0"],
            }[name]
            self.emit(*code)
            return ret
        f = self.funcs.get(name)
        if f is None:
            self.err(e.tok, "unbekannte Funktion %s" % name)
        if len(e.args) != len(f.params):
            self.err(e.tok, "%s erwartet %d Argument(e), nicht %d" % (name, len(f.params), len(e.args)))
        for a, (_, pt, _) in zip(e.args, f.params):
            self.want(a, self.expr(a), pt)
        self.emit("call " + name)
        return f.ret


def load_items(path, seen):
    path = os.path.abspath(path)
    if path in seen:
        return []
    seen.add(path)
    with open(path, encoding="utf-8") as fh:
        items = Parser(lex(fh.read(), os.path.relpath(path))).program()
    out = []
    for it in items:
        if it.kind == "import":
            target = os.path.join(os.path.dirname(path), it.path)
            if not os.path.exists(target):
                target = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "programs", "lib", it.path)
            if not os.path.exists(target):
                raise VLError("%s:%d: import: %s nicht gefunden" % (it.tok.file, it.tok.line, it.path))
            out += load_items(target, seen)
        else:
            out.append(it)
    return out


def main():
    ap = argparse.ArgumentParser(description="VL-Compiler für void")
    ap.add_argument("source")
    ap.add_argument("-o", "--output")
    ap.add_argument("-S", action="store_true", help="Assembler-Text ausgeben statt Bytecode")
    args = ap.parse_args()
    try:
        asm = Compiler().compile(load_items(args.source, set()))
        if args.S:
            sys.stdout.write(asm)
            return 0
        blob = vasm.assemble(asm)
    except (VLError, vasm.AsmError) as e:
        sys.stderr.write("%s\n" % e)
        return 1
    if not args.output:
        sys.stderr.write("-o DATEI oder -S angeben\n")
        return 1
    with open(args.output, "wb") as fh:
        fh.write(blob)
    return 0


if __name__ == "__main__":
    sys.exit(main())
